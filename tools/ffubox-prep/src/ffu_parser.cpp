#include "ffubox/prep/ffu_parser.h"
#include "ffubox/logger.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace ffubox::prep {

namespace {

constexpr uint64_t kSectorSize = 512ULL;

inline uint64_t AlignUp64(uint64_t value, uint64_t align) {
    if (align == 0) return value;
    return (value + align - 1ULL) & ~(align - 1ULL);
}

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string Trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::string DecodeUtf16Ascii(const uint16_t* chars, size_t max_chars) {
    std::string out;
    for (size_t i = 0; i < max_chars && chars[i] != 0; ++i) {
        const uint16_t ch = chars[i];
        out.push_back(ch < 128 ? static_cast<char>(ch) : '?');
    }
    return out;
}

std::string FindManifestValue(const std::string& manifest, const std::string& key) {
    std::istringstream iss(manifest);
    std::string line;
    const std::string key_lc = ToLower(key);
    while (std::getline(iss, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = ToLower(Trim(line.substr(0, eq)));
        if (k == key_lc) {
            return Trim(line.substr(eq + 1));
        }
    }
    return {};
}

} // namespace

FfuDisk::~FfuDisk() {
    Close();
}

FfuDisk::FfuDisk(FfuDisk&& other) noexcept
    : fd_(other.fd_),
      mem_buf_(other.mem_buf_),
      source_size_(other.source_size_),
      info_(std::move(other.info_)) {
    other.fd_ = -1;
    other.mem_buf_ = nullptr;
    other.source_size_ = 0;
}

FfuDisk& FfuDisk::operator=(FfuDisk&& other) noexcept {
    if (this != &other) {
        Close();
        fd_ = other.fd_;
        mem_buf_ = other.mem_buf_;
        source_size_ = other.source_size_;
        info_ = std::move(other.info_);
        other.fd_ = -1;
        other.mem_buf_ = nullptr;
        other.source_size_ = 0;
    }
    return *this;
}

void FfuDisk::Close() {
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
    mem_buf_ = nullptr;
    source_size_ = 0;
    info_ = FfuImageInfo{};
}

bool FfuDisk::ReadRaw(uint64_t file_offset, uint8_t* dst, size_t size) const {
    if (file_offset > source_size_ || size > source_size_ - file_offset) {
        return false;
    }
    if (mem_buf_ != nullptr) {
        std::memcpy(dst, mem_buf_ + file_offset, size);
        return true;
    }
    if (fd_ < 0) {
        return false;
    }
    size_t done = 0;
    while (done < size) {
        const uint64_t off = file_offset + done;
#if defined(__ANDROID__) || defined(__linux__)
        const ssize_t n = pread64(fd_, dst + done, size - done, static_cast<off64_t>(off));
#else
        const ssize_t n = pread(fd_, dst + done, size - done, static_cast<off_t>(off));
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) {
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

bool FfuDisk::OpenFile(const std::string& path, std::string* error_out) {
    Close();
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        if (error_out) *error_out = "Failed to open FFU file: " + path + " (errno=" + std::to_string(errno) + ")";
        return false;
    }
    const bool ok = OpenFd(fd, error_out);
    close(fd);
    return ok;
}

bool FfuDisk::OpenFd(int fd, std::string* error_out) {
    Close();
    if (fd < 0) {
        if (error_out) *error_out = "Invalid FFU file descriptor";
        return false;
    }
    const int dup_fd = dup(fd);
    if (dup_fd < 0) {
        if (error_out) *error_out = "Failed to dup FFU fd (errno=" + std::to_string(errno) + ")";
        return false;
    }
    uint64_t file_size = 0;
#if defined(__ANDROID__) || defined(__linux__)
    struct stat64 st{};
    if (fstat64(dup_fd, &st) == 0 && st.st_size > 0) {
        file_size = static_cast<uint64_t>(st.st_size);
    } else {
        const off64_t end = lseek64(dup_fd, 0, SEEK_END);
        if (end > 0) {
            file_size = static_cast<uint64_t>(end);
        }
    }
#else
    struct stat st{};
    if (fstat(dup_fd, &st) == 0 && st.st_size > 0) {
        file_size = static_cast<uint64_t>(st.st_size);
    } else {
        const off_t end = lseek(dup_fd, 0, SEEK_END);
        if (end > 0) {
            file_size = static_cast<uint64_t>(end);
        }
    }
#endif
    if (file_size == 0) {
        close(dup_fd);
        if (error_out) *error_out = "Failed to determine FFU size or file is empty (errno=" + std::to_string(errno) + ")";
        return false;
    }
    fd_ = dup_fd;
    source_size_ = file_size;
    if (!ParseHeadersAndGpt(error_out)) {
        Close();
        return false;
    }
    return true;
}

bool FfuDisk::OpenBuffer(const uint8_t* data, size_t size, std::string* error_out) {
    Close();
    if (!data || size == 0) {
        if (error_out) *error_out = "Empty FFU buffer";
        return false;
    }
    mem_buf_ = data;
    source_size_ = static_cast<uint64_t>(size);
    if (!ParseHeadersAndGpt(error_out)) {
        Close();
        return false;
    }
    return true;
}

bool FfuDisk::ReadDisk(uint64_t disk_offset, uint8_t* dst, size_t size) const {
    if (info_.block_size_bytes == 0) {
        return false;
    }
    const uint64_t bs = static_cast<uint64_t>(info_.block_size_bytes);
    size_t done = 0;
    while (done < size) {
        const uint64_t cur = disk_offset + done;
        const uint64_t block_idx = cur / bs;
        const uint64_t in_block  = cur % bs;
        const size_t chunk = std::min<size_t>(size - done, static_cast<size_t>(bs - in_block));

        auto it = info_.block_to_payload_offset.find(block_idx);
        if (it == info_.block_to_payload_offset.end()) {
            // Sparse / unmapped block reads as zeroes
            std::memset(dst + done, 0, chunk);
        } else {
            if (!ReadRaw(it->second + in_block, dst + done, chunk)) {
                return false;
            }
        }
        done += chunk;
    }
    return true;
}

std::string FfuDisk::DetectFilesystem(uint64_t first_lba) const {
    uint8_t boot[512]{};
    if (!ReadDisk(first_lba * kSectorSize, boot, sizeof(boot))) {
        return "RAW";
    }
    if (std::memcmp(boot + 3, "NTFS    ", 8) == 0) {
        return "NTFS";
    }
    if (std::memcmp(boot + 82, "FAT32   ", 8) == 0) {
        return "FAT32";
    }
    if (std::memcmp(boot + 54, "FAT16   ", 8) == 0) {
        return "FAT16";
    }
    if (std::memcmp(boot + 54, "FAT12   ", 8) == 0) {
        return "FAT12";
    }
    return "RAW";
}

const GptPartitionInfo* FfuDisk::FindPartition(const std::string& name) const {
    const std::string needle = ToLower(name);
    for (const auto& p : info_.partitions) {
        if (ToLower(p.name) == needle) {
            return &p;
        }
    }
    return nullptr;
}

bool FfuDisk::ParseHeadersAndGpt(std::string* error_out) {
    info_ = FfuImageInfo{};
    if (source_size_ < sizeof(FfuSecurityHeader)) {
        if (error_out) *error_out = "FFU too small for Security Header";
        return false;
    }

    // 1. Security Header
    uint64_t pos = 0;
    FfuSecurityHeader sec{};
    if (!ReadRaw(pos, reinterpret_cast<uint8_t*>(&sec), sizeof(sec))) {
        if (error_out) *error_out = "Failed to read FFU Security Header";
        return false;
    }
    if (std::memcmp(sec.Signature, "SignedImage ", 12) != 0) {
        if (error_out) *error_out = "Invalid FFU Security Header signature (expected 'SignedImage ')";
        return false;
    }
    const uint64_t chunk_bytes = static_cast<uint64_t>(sec.ChunkSizeInKb) * 1024ULL;
    if (chunk_bytes == 0) {
        if (error_out) *error_out = "Invalid FFU ChunkSizeInKb == 0";
        return false;
    }
    info_.chunk_size_bytes = static_cast<uint32_t>(chunk_bytes);

    pos += static_cast<uint64_t>(sec.Size) + sec.CatalogSize + sec.HashTableSize;
    pos = AlignUp64(pos, chunk_bytes);

    // 2. Image Header + Manifest
    FfuImageHeader img{};
    if (!ReadRaw(pos, reinterpret_cast<uint8_t*>(&img), sizeof(img))) {
        if (error_out) *error_out = "FFU truncated before Image Header";
        return false;
    }
    if (std::memcmp(img.Signature, "ImageFlash  ", 12) != 0) {
        if (error_out) *error_out = "Invalid FFU Image Header signature (expected 'ImageFlash  ')";
        return false;
    }
    pos += img.Size;

    info_.manifest_text.resize(img.ManifestLength);
    if (img.ManifestLength > 0 &&
        !ReadRaw(pos, reinterpret_cast<uint8_t*>(info_.manifest_text.data()), img.ManifestLength)) {
        if (error_out) *error_out = "FFU truncated inside Manifest";
        return false;
    }
    pos += img.ManifestLength;
    pos = AlignUp64(pos, chunk_bytes);

    info_.manifest_os_version = FindManifestValue(info_.manifest_text, "OSVersion");
    const std::string min_sectors_str = FindManifestValue(info_.manifest_text, "MinSectorCount");
    if (!min_sectors_str.empty()) {
        try {
            info_.min_sector_count = std::stoull(min_sectors_str);
        } catch (...) {
            info_.min_sector_count = 0;
        }
    }

    // 3. Store Header (v1 & v2)
    FfuStoreHeaderV1 store{};
    if (!ReadRaw(pos, reinterpret_cast<uint8_t*>(&store), sizeof(store))) {
        if (error_out) *error_out = "FFU truncated before Store Header";
        return false;
    }
    pos += sizeof(store);

    info_.store_major_version = store.MajorVersion;
    info_.store_minor_version = store.MinorVersion;
    info_.full_flash_major_version = store.FullFlashMajorVersion;
    info_.full_flash_minor_version = store.FullFlashMinorVersion;
    info_.block_size_bytes = store.BlockSizeInBytes;
    info_.write_descriptor_count = store.WriteDescriptorCount;
    info_.platform_id = std::string(store.PlatformId,
                                    strnlen(store.PlatformId, sizeof(store.PlatformId)));

    if (store.BlockSizeInBytes == 0) {
        if (error_out) *error_out = "Invalid FFU BlockSizeInBytes == 0";
        return false;
    }
    if (info_.min_sector_count > 0) {
        info_.total_disk_blocks = (info_.min_sector_count * kSectorSize) / store.BlockSizeInBytes;
    }

    if (store.MajorVersion == 2) {
        FfuStoreHeaderV2Extension ext{};
        if (!ReadRaw(pos, reinterpret_cast<uint8_t*>(&ext), sizeof(ext))) {
            if (error_out) *error_out = "FFU v2 truncated inside Store Header extension";
            return false;
        }
        pos += sizeof(ext) + ext.DevicePathLength;
    }

    // Skip validation descriptors
    pos += store.ValidateDescriptorLength;

    // 4. Write Descriptors (read into compact buffer, typically ~360KB for a 2.8GB FFU)
    const uint64_t write_desc_start = pos;
    const uint64_t write_desc_end = write_desc_start + store.WriteDescriptorLength;
    if (write_desc_end > source_size_) {
        if (error_out) *error_out = "FFU truncated inside Write Descriptors";
        return false;
    }

    std::vector<uint8_t> write_descs(store.WriteDescriptorLength);
    if (store.WriteDescriptorLength > 0 &&
        !ReadRaw(write_desc_start, write_descs.data(), store.WriteDescriptorLength)) {
        if (error_out) *error_out = "Failed to read FFU Write Descriptors";
        return false;
    }

    info_.payload_base_offset = AlignUp64(write_desc_end, chunk_bytes);

    struct PendingEndRel {
        uint32_t offset_from_end_blocks = 0;
        uint32_t block_count = 0;
        uint64_t payload_offset = 0;
    };
    std::vector<PendingEndRel> end_rel_entries;

    uint64_t next_payload_offset = info_.payload_base_offset;
    size_t dpos = 0;
    const size_t dlen = write_descs.size();
    info_.block_to_payload_offset.reserve(static_cast<size_t>(store.WriteDescriptorCount) + 1024);

    for (uint32_t i = 0; i < store.WriteDescriptorCount && dpos + 8 <= dlen; ++i) {
        uint32_t loc_count = 0;
        uint32_t block_count = 0;
        std::memcpy(&loc_count, write_descs.data() + dpos, 4);
        std::memcpy(&block_count, write_descs.data() + dpos + 4, 4);
        dpos += 8;

        for (uint32_t j = 0; j < loc_count && dpos + 8 <= dlen; ++j) {
            uint32_t access_method = 0; // 0 = DiskBegin, 2 = DiskEnd
            uint32_t block_index = 0;
            std::memcpy(&access_method, write_descs.data() + dpos, 4);
            std::memcpy(&block_index, write_descs.data() + dpos + 4, 4);
            dpos += 8;

            if (access_method == 0) {
                for (uint32_t b = 0; b < block_count; ++b) {
                    info_.block_to_payload_offset[static_cast<uint64_t>(block_index) + b] =
                        next_payload_offset + static_cast<uint64_t>(b) * store.BlockSizeInBytes;
                }
            } else if (access_method == 2) {
                end_rel_entries.push_back(PendingEndRel{block_index, block_count, next_payload_offset});
            }
        }
        next_payload_offset += static_cast<uint64_t>(block_count) * store.BlockSizeInBytes;
    }

    // Resolve DiskEnd-relative blocks (e.g., backup GPT) if total_disk_blocks is known
    if (info_.total_disk_blocks > 0) {
        for (const auto& er : end_rel_entries) {
            if (er.offset_from_end_blocks + 1 <= info_.total_disk_blocks) {
                const uint64_t start_block = info_.total_disk_blocks - er.offset_from_end_blocks - er.block_count;
                for (uint32_t b = 0; b < er.block_count; ++b) {
                    info_.block_to_payload_offset[start_block + b] =
                        er.payload_offset + static_cast<uint64_t>(b) * store.BlockSizeInBytes;
                }
            }
        }
    }
    info_.mapped_block_count = info_.block_to_payload_offset.size();

    // 5. Parse GPT Header at LBA 1 (support both 512 B and 4096 B sector sizes)
    GptHeader gpt{};
    uint64_t sector_size = kSectorSize;
    bool gpt_read_ok = ReadDisk(kSectorSize, reinterpret_cast<uint8_t*>(&gpt), sizeof(gpt));
    if (!gpt_read_ok || std::memcmp(gpt.Signature, "EFI PART", 8) != 0) {
        GptHeader gpt4k{};
        if (ReadDisk(4096ULL, reinterpret_cast<uint8_t*>(&gpt4k), sizeof(gpt4k)) &&
            std::memcmp(gpt4k.Signature, "EFI PART", 8) == 0) {
            gpt = gpt4k;
            sector_size = 4096ULL;
            gpt_read_ok = true;
        }
    }
    if (!gpt_read_ok) {
        if (error_out) {
            std::ostringstream eoss;
            auto it0 = info_.block_to_payload_offset.find(0);
            eoss << "Unable to read LBA 1 GPT Header from virtual FFU disk"
                 << " (source_size=" << source_size_
                 << ", block_size=" << info_.block_size_bytes
                 << ", payload_base=" << info_.payload_base_offset
                 << ", mapped_blocks=" << info_.mapped_block_count;
            if (it0 != info_.block_to_payload_offset.end()) {
                eoss << ", blk0_offset=" << it0->second;
            } else {
                eoss << ", blk0=unmapped";
            }
            eoss << ", errno=" << errno << ")";
            *error_out = eoss.str();
        }
        return false;
    }
    if (std::memcmp(gpt.Signature, "EFI PART", 8) != 0) {
        if (error_out) *error_out = "Invalid GPT signature (expected 'EFI PART')";
        return false;
    }

    const uint32_t entry_size = gpt.SizeOfPartitionEntry;
    if (entry_size < sizeof(GptPartitionEntry) || entry_size > 1024) {
        if (error_out) *error_out = "Invalid GPT partition entry size";
        return false;
    }

    std::vector<uint8_t> entry_buf(entry_size);
    const uint64_t table_offset = gpt.PartitionEntryLBA * sector_size;
    for (uint32_t i = 0; i < gpt.NumPartitionEntries; ++i) {
        if (!ReadDisk(table_offset + static_cast<uint64_t>(i) * entry_size,
                      entry_buf.data(), entry_size)) {
            break;
        }
        GptPartitionEntry pe{};
        std::memcpy(&pe, entry_buf.data(), sizeof(pe));

        bool empty_type = true;
        for (uint8_t b : pe.TypeGUID) {
            if (b != 0) { empty_type = false; break; }
        }
        if (empty_type) {
            continue;
        }

        GptPartitionInfo pi;
        pi.name = DecodeUtf16Ascii(pe.NameUtf16, 36);
        pi.first_lba = pe.FirstLBA;
        pi.last_lba = pe.LastLBA;
        pi.size_bytes = (pe.LastLBA >= pe.FirstLBA) ? (pe.LastLBA - pe.FirstLBA + 1) * sector_size : 0;
        pi.detected_fs = DetectFilesystem(pe.FirstLBA * (sector_size / kSectorSize));
        info_.partitions.push_back(std::move(pi));
    }

    std::ostringstream oss;
    oss << "Parsed FFU v" << info_.store_major_version << "." << info_.store_minor_version
        << " (FF v" << info_.full_flash_major_version << "." << info_.full_flash_minor_version << ")"
        << " platform=\"" << info_.platform_id << "\""
        << " block_size=" << info_.block_size_bytes
        << " mapped_blocks=" << info_.mapped_block_count
        << " partitions=" << info_.partitions.size();
    Logger::Instance().Log(LogTag::PREP, oss.str());
    return true;
}

bool FfuParser::ParseBuffer(const uint8_t* data,
                            size_t size,
                            FfuImageInfo& out_info,
                            std::string* error_out) {
    FfuDisk disk;
    if (!disk.OpenBuffer(data, size, error_out)) {
        return false;
    }
    out_info = disk.Info();
    return true;
}

bool FfuParser::ParseFile(const std::string& path,
                          FfuImageInfo& out_info,
                          std::string* error_out) {
    FfuDisk disk;
    if (!disk.OpenFile(path, error_out)) {
        return false;
    }
    out_info = disk.Info();
    return true;
}

bool FfuParser::ParseFd(int fd,
                        FfuImageInfo& out_info,
                        std::string* error_out) {
    FfuDisk disk;
    if (!disk.OpenFd(fd, error_out)) {
        return false;
    }
    out_info = disk.Info();
    return true;
}

bool FfuParser::ImportLooseWimDump(const std::string& dump_dir,
                                   const std::string& /*out_profile_dir*/,
                                   std::string* error_out) {
    Logger::Instance().Log(LogTag::PREP, "ImportLooseWimDump stub called for: " + dump_dir);
    if (error_out) {
        *error_out = "Loose WIM/ZIP prototype dump importer is scheduled for next milestone";
    }
    return false;
}

bool FfuParser::ImportWp7RomImage(const std::string& rom_path,
                                  const std::string& /*out_profile_dir*/,
                                  std::string* error_out) {
    Logger::Instance().Log(LogTag::PREP, "ImportWp7RomImage stub called for: " + rom_path);
    if (error_out) {
        *error_out = "WP7 B000FF/XIP/IMGFS ROM importer is scheduled for Phase 4";
    }
    return false;
}

} // namespace ffubox::prep
