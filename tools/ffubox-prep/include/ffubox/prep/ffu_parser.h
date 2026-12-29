#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ffubox::prep {

#pragma pack(push, 1)

struct FfuSecurityHeader {
    uint32_t Size;
    char     Signature[12]; // "SignedImage "
    uint32_t ChunkSizeInKb;
    uint32_t AlgId;
    uint32_t CatalogSize;
    uint32_t HashTableSize;
};

struct FfuImageHeader {
    uint32_t Size;
    char     Signature[12]; // "ImageFlash  "
    uint32_t ManifestLength;
    uint32_t ChunkSize;
};

struct FfuStoreHeaderV1 {
    uint32_t UpdateType;
    uint16_t MajorVersion; // 1
    uint16_t MinorVersion;
    uint16_t FullFlashMajorVersion;
    uint16_t FullFlashMinorVersion;
    char     PlatformId[192];
    uint32_t BlockSizeInBytes;
    uint32_t WriteDescriptorCount;
    uint32_t WriteDescriptorLength;
    uint32_t ValidateDescriptorCount;
    uint32_t ValidateDescriptorLength;
    uint32_t InitialTableIndex;
    uint32_t InitialTableCount;
    uint32_t FlashOnlyTableIndex;
    uint32_t FlashOnlyTableCount;
    uint32_t FinalTableIndex;
    uint32_t FinalTableCount;
};

struct FfuStoreHeaderV2Extension {
    uint16_t NumberOfStores;
    uint16_t StoreIndex;
    uint64_t StorePayloadSize;
    uint16_t DevicePathLength;
};

struct GptHeader {
    char     Signature[8]; // "EFI PART"
    uint32_t Revision;
    uint32_t HeaderSize;
    uint32_t HeaderCRC32;
    uint32_t Reserved;
    uint64_t CurrentLBA;
    uint64_t BackupLBA;
    uint64_t FirstUsableLBA;
    uint64_t LastUsableLBA;
    uint8_t  DiskGUID[16];
    uint64_t PartitionEntryLBA;
    uint32_t NumPartitionEntries;
    uint32_t SizeOfPartitionEntry;
    uint32_t PartitionEntryArrayCRC32;
};

struct GptPartitionEntry {
    uint8_t  TypeGUID[16];
    uint8_t  UniqueGUID[16];
    uint64_t FirstLBA;
    uint64_t LastLBA;
    uint64_t Attributes;
    uint16_t NameUtf16[36];
};

#pragma pack(pop)

struct GptPartitionInfo {
    std::string name;
    uint64_t first_lba = 0;
    uint64_t last_lba = 0;
    uint64_t size_bytes = 0;
    std::string detected_fs; // "NTFS", "FAT32", "FAT16", "FAT12", "RAW"
};

struct FfuImageInfo {
    uint16_t store_major_version = 0;
    uint16_t store_minor_version = 0;
    uint16_t full_flash_major_version = 0;
    uint16_t full_flash_minor_version = 0;
    uint32_t chunk_size_bytes = 0;
    uint32_t block_size_bytes = 0;
    uint32_t write_descriptor_count = 0;
    uint64_t min_sector_count = 0;
    uint64_t total_disk_blocks = 0;
    std::string platform_id;
    std::string manifest_os_version;
    std::string manifest_text;
    std::vector<GptPartitionInfo> partitions;
    // Maps logical block index (block_size_bytes) -> file/buffer payload offset
    std::unordered_map<uint64_t, uint64_t> block_to_payload_offset;
    uint64_t payload_base_offset = 0;
    uint64_t mapped_block_count = 0;
};

// Random-access virtual disk backed by either an FFU file (via pread) or an in-memory buffer.
// Avoids ever writing a multi-GB raw .img to disk or loading the payload into RAM.
class FfuDisk {
public:
    FfuDisk() = default;
    ~FfuDisk();

    FfuDisk(const FfuDisk&) = delete;
    FfuDisk& operator=(const FfuDisk&) = delete;
    FfuDisk(FfuDisk&& other) noexcept;
    FfuDisk& operator=(FfuDisk&& other) noexcept;

    bool OpenFile(const std::string& path, std::string* error_out = nullptr);
    bool OpenFd(int fd, std::string* error_out = nullptr);
    bool OpenBuffer(const uint8_t* data, size_t size, std::string* error_out = nullptr);
    void Close();

    bool IsOpen() const { return fd_ >= 0 || mem_buf_ != nullptr; }
    const FfuImageInfo& Info() const { return info_; }

    // Random-access read from the reconstructed virtual disk (sparse/unmapped blocks return zeroes).
    bool ReadDisk(uint64_t disk_offset, uint8_t* dst, size_t size) const;

    // Case-insensitive lookup for GPT partitions (MainOS, Data, EFIESP, PLAT, DPP, MMOS, etc.)
    const GptPartitionInfo* FindPartition(const std::string& name) const;

private:
    bool ReadRaw(uint64_t file_offset, uint8_t* dst, size_t size) const;
    bool ParseHeadersAndGpt(std::string* error_out);
    std::string DetectFilesystem(uint64_t first_lba) const;

    int fd_ = -1;
    const uint8_t* mem_buf_ = nullptr;
    uint64_t source_size_ = 0;
    FfuImageInfo info_{};
};

class FfuParser {
public:
    static bool ParseBuffer(const uint8_t* data,
                            size_t size,
                            FfuImageInfo& out_info,
                            std::string* error_out = nullptr);

    static bool ParseFile(const std::string& path,
                          FfuImageInfo& out_info,
                          std::string* error_out = nullptr);

    static bool ParseFd(int fd,
                        FfuImageInfo& out_info,
                        std::string* error_out = nullptr);

    // Phase 0 stubs for secondary firmware formats
    static bool ImportLooseWimDump(const std::string& dump_dir,
                                   const std::string& out_profile_dir,
                                   std::string* error_out = nullptr);

    static bool ImportWp7RomImage(const std::string& rom_path,
                                  const std::string& out_profile_dir,
                                  std::string* error_out = nullptr);
};

} // namespace ffubox::prep
