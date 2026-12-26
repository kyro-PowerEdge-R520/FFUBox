#include "ffubox/prep/fs_extract.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_set>

namespace ffubox::prep {

namespace {

constexpr uint32_t kAttrAttributeList   = 0x20u;
constexpr uint32_t kAttrData            = 0x80u;
constexpr uint32_t kAttrIndexRoot       = 0x90u;
constexpr uint32_t kAttrIndexAllocation = 0xA0u;
constexpr uint32_t kAttrEnd             = 0xFFFFFFFFu;

constexpr uint64_t kMftRootDir = 5ULL;

inline uint16_t ReadU16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}
inline uint32_t ReadU32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}
inline uint64_t ReadU64(const uint8_t* p) {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string Utf16LeToUtf8(const uint8_t* data, size_t code_units) {
    std::string out;
    out.reserve(code_units);
    for (size_t i = 0; i < code_units; ++i) {
        uint32_t cp = ReadU16(data + i * 2);
        if (cp == 0) break;
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < code_units) {
            const uint32_t lo = ReadU16(data + (i + 1) * 2);
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                ++i;
            }
        }
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

std::vector<std::string> SplitPath(const std::string& path) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : path) {
        if (c == '/' || c == '\\') {
            if (!cur.empty()) {
                parts.push_back(std::move(cur));
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) {
        parts.push_back(std::move(cur));
    }
    return parts;
}

} // namespace

// ===========================================================================
// NtfsVolume
// ===========================================================================

bool NtfsVolume::ReadPartitionBytes(uint64_t rel_offset, uint8_t* dst, size_t size) const {
    if (!disk_ || rel_offset + size > part_size_) {
        return false;
    }
    return disk_->ReadDisk(part_offset_ + rel_offset, dst, size);
}

bool NtfsVolume::ReadClusters(int64_t lcn, uint64_t count, uint8_t* dst) const {
    const uint64_t bytes = count * bytes_per_cluster_;
    if (lcn < 0) {
        std::memset(dst, 0, static_cast<size_t>(bytes));
        return true;
    }
    return ReadPartitionBytes(static_cast<uint64_t>(lcn) * bytes_per_cluster_, dst, static_cast<size_t>(bytes));
}

bool NtfsVolume::ApplyUsaFixup(uint8_t* record, size_t record_size) const {
    if (record_size < 8) return false;
    const uint16_t usa_off = ReadU16(record + 4);
    const uint16_t usa_cnt = ReadU16(record + 6);
    if (usa_cnt < 1 || usa_off + static_cast<size_t>(usa_cnt) * 2 > record_size) {
        return false;
    }
    const uint16_t usn = ReadU16(record + usa_off);
    const size_t sectors = static_cast<size_t>(usa_cnt - 1);
    for (size_t i = 0; i < sectors; ++i) {
        const size_t end_off = (i + 1) * bytes_per_sector_;
        if (end_off > record_size) break;
        const uint16_t tail = ReadU16(record + end_off - 2);
        if (tail != usn) {
            return false;
        }
        std::memcpy(record + end_off - 2, record + usa_off + 2 + i * 2, 2);
    }
    return true;
}

std::vector<NtfsVolume::DataRun> NtfsVolume::ParseDataRuns(const uint8_t* buf, size_t max_len) {
    std::vector<DataRun> runs;
    size_t pos = 0;
    int64_t current_lcn = 0;
    while (pos < max_len) {
        const uint8_t header = buf[pos++];
        if (header == 0) break;
        const uint8_t len_sz = header & 0x0Fu;
        const uint8_t off_sz = (header >> 4) & 0x0Fu;
        if (len_sz == 0 || pos + len_sz + off_sz > max_len) break;

        uint64_t count = 0;
        for (uint8_t i = 0; i < len_sz; ++i) {
            count |= static_cast<uint64_t>(buf[pos + i]) << (i * 8);
        }
        pos += len_sz;

        if (off_sz == 0) {
            runs.push_back(DataRun{-1, count});
        } else {
            int64_t delta = 0;
            for (uint8_t i = 0; i < off_sz; ++i) {
                delta |= static_cast<int64_t>(buf[pos + i]) << (i * 8);
            }
            if (off_sz < 8 && (buf[pos + off_sz - 1] & 0x80u) != 0) {
                delta |= -(int64_t{1} << (off_sz * 8));
            }
            pos += off_sz;
            current_lcn += delta;
            runs.push_back(DataRun{current_lcn, count});
        }
    }
    return runs;
}

bool NtfsVolume::Open(const FfuDisk& disk, const GptPartitionInfo& part, std::string* error_out) {
    disk_ = &disk;
    part_offset_ = part.first_lba * 512ULL;
    part_size_ = part.size_bytes;

    uint8_t bpb[512]{};
    if (!ReadPartitionBytes(0, bpb, sizeof(bpb))) {
        disk_ = nullptr;
        if (error_out) *error_out = "Failed to read NTFS boot sector";
        return false;
    }
    if (std::memcmp(bpb + 3, "NTFS    ", 8) != 0) {
        disk_ = nullptr;
        if (error_out) *error_out = "Partition is not NTFS";
        return false;
    }

    bytes_per_sector_ = ReadU16(bpb + 0x0B);
    sectors_per_cluster_ = bpb[0x0D];
    if (bytes_per_sector_ == 0 || sectors_per_cluster_ == 0) {
        disk_ = nullptr;
        if (error_out) *error_out = "Invalid NTFS BPB geometry";
        return false;
    }
    bytes_per_cluster_ = bytes_per_sector_ * sectors_per_cluster_;
    mft_start_lcn_ = ReadU64(bpb + 0x30);

    const int8_t raw_mft_sz = static_cast<int8_t>(bpb[0x40]);
    mft_record_size_ = (raw_mft_sz > 0)
                           ? static_cast<uint32_t>(raw_mft_sz) * bytes_per_cluster_
                           : (1u << static_cast<uint32_t>(-raw_mft_sz));

    const int8_t raw_idx_sz = static_cast<int8_t>(bpb[0x44]);
    index_block_size_ = (raw_idx_sz > 0)
                            ? static_cast<uint32_t>(raw_idx_sz) * bytes_per_cluster_
                            : (1u << static_cast<uint32_t>(-raw_idx_sz));

    // Read MFT record 0 directly from mft_start_lcn_ to obtain $MFT's own data runs
    std::vector<uint8_t> mft0(mft_record_size_, 0);
    if (!ReadPartitionBytes(mft_start_lcn_ * bytes_per_cluster_, mft0.data(), mft_record_size_)) {
        disk_ = nullptr;
        if (error_out) *error_out = "Failed to read $MFT record 0";
        return false;
    }
    if (std::memcmp(mft0.data(), "FILE", 4) != 0 || !ApplyUsaFixup(mft0.data(), mft0.size())) {
        disk_ = nullptr;
        if (error_out) *error_out = "Invalid $MFT record 0 signature or USA fixup";
        return false;
    }

    std::vector<AttrInfo> attrs;
    std::vector<uint64_t> ext_recs;
    ParseRecordAttributes(mft0.data(), mft0.size(), attrs, ext_recs);
    mft_runs_.clear();
    for (const auto& a : attrs) {
        if (a.type == kAttrData && a.name.empty() && a.non_resident) {
            mft_runs_.insert(mft_runs_.end(), a.runs.begin(), a.runs.end());
        }
    }
    if (mft_runs_.empty()) {
        disk_ = nullptr;
        if (error_out) *error_out = "$MFT missing non-resident $DATA runs";
        return false;
    }
    return true;
}

bool NtfsVolume::ReadNonResidentBytes(const std::vector<DataRun>& runs,
                                      uint64_t offset,
                                      uint64_t length,
                                      uint8_t* dst) const {
    if (length == 0) return true;
    std::memset(dst, 0, static_cast<size_t>(length));

    uint64_t run_byte_start = 0;
    const uint64_t end = offset + length;
    for (const auto& run : runs) {
        const uint64_t run_bytes = run.cluster_count * bytes_per_cluster_;
        const uint64_t run_byte_end = run_byte_start + run_bytes;

        if (run_byte_end > offset && run_byte_start < end) {
            const uint64_t copy_start = std::max(offset, run_byte_start);
            const uint64_t copy_end = std::min(end, run_byte_end);
            const uint64_t copy_len = copy_end - copy_start;
            const uint64_t dst_off = copy_start - offset;
            if (run.lcn >= 0) {
                const uint64_t src_off = static_cast<uint64_t>(run.lcn) * bytes_per_cluster_ +
                                         (copy_start - run_byte_start);
                if (!ReadPartitionBytes(src_off, dst + dst_off, static_cast<size_t>(copy_len))) {
                    return false;
                }
            }
        }
        run_byte_start = run_byte_end;
        if (run_byte_start >= end) {
            break;
        }
    }
    return true;
}

bool NtfsVolume::ReadMftRecordRaw(uint64_t mft_index, std::vector<uint8_t>& out_rec) const {
    out_rec.assign(mft_record_size_, 0);
    const uint64_t byte_off = mft_index * mft_record_size_;
    if (!ReadNonResidentBytes(mft_runs_, byte_off, mft_record_size_, out_rec.data())) {
        return false;
    }
    if (std::memcmp(out_rec.data(), "FILE", 4) != 0) {
        return false;
    }
    return ApplyUsaFixup(out_rec.data(), out_rec.size());
}

bool NtfsVolume::ParseRecordAttributes(const uint8_t* rec,
                                       size_t rec_size,
                                       std::vector<AttrInfo>& out_attrs,
                                       std::vector<uint64_t>& out_ext_records) const {
    if (rec_size < 48) return false;
    const uint16_t flags = ReadU16(rec + 22);
    if ((flags & 0x0001u) == 0) {
        return false; // Not in use
    }
    size_t off = ReadU16(rec + 20);
    const uint32_t used = ReadU32(rec + 24);
    const size_t limit = std::min<size_t>(used > 0 ? used : rec_size, rec_size);

    while (off + 8 <= limit) {
        const uint32_t type = ReadU32(rec + off);
        if (type == kAttrEnd) break;
        const uint32_t attr_len = ReadU32(rec + off + 4);
        if (attr_len < 16 || off + attr_len > limit) break;

        AttrInfo info;
        info.type = type;
        info.non_resident = rec[off + 8] != 0;
        const uint8_t name_len = rec[off + 9];
        const uint16_t name_off = ReadU16(rec + off + 10);
        info.flags = ReadU16(rec + off + 12);
        if (name_len > 0 && off + name_off + static_cast<size_t>(name_len) * 2 <= off + attr_len) {
            info.name = Utf16LeToUtf8(rec + off + name_off, name_len);
        }

        if (!info.non_resident) {
            if (off + 24 <= off + attr_len) {
                const uint32_t val_len = ReadU32(rec + off + 16);
                const uint16_t val_off = ReadU16(rec + off + 20);
                if (off + val_off + val_len <= off + attr_len) {
                    info.resident_data.assign(rec + off + val_off, rec + off + val_off + val_len);
                    info.real_size = val_len;
                    info.init_size = val_len;
                }
            }
        } else {
            if (off + 64 <= off + attr_len) {
                info.start_vcn = ReadU64(rec + off + 16);
                info.end_vcn = ReadU64(rec + off + 24);
                const uint16_t run_off = ReadU16(rec + off + 32);
                info.compression_unit = ReadU16(rec + off + 34);
                info.real_size = ReadU64(rec + off + 48);
                info.init_size = ReadU64(rec + off + 56);
                if (off + run_off < off + attr_len) {
                    info.runs = ParseDataRuns(rec + off + run_off, attr_len - run_off);
                }
            }
        }

        if (info.type == kAttrAttributeList) {
            std::vector<uint8_t> al_bytes;
            if (!info.non_resident) {
                al_bytes = info.resident_data;
            } else {
                al_bytes.resize(static_cast<size_t>(info.real_size));
                ReadNonResidentBytes(info.runs, 0, info.real_size, al_bytes.data());
            }
            size_t apos = 0;
            while (apos + 26 <= al_bytes.size()) {
                const uint16_t entry_len = ReadU16(al_bytes.data() + apos + 4);
                if (entry_len < 26 || apos + entry_len > al_bytes.size()) break;
                const uint64_t ref_mft = ReadU64(al_bytes.data() + apos + 16) & 0x0000FFFFFFFFFFFFULL;
                out_ext_records.push_back(ref_mft);
                apos += entry_len;
            }
        } else {
            out_attrs.push_back(std::move(info));
        }

        off += attr_len;
    }
    return true;
}

bool NtfsVolume::CollectAttributes(uint64_t mft_index,
                                   std::vector<AttrInfo>& out_attrs,
                                   int depth) const {
    if (depth > 4) return false;
    std::vector<uint8_t> rec;
    if (!ReadMftRecordRaw(mft_index, rec)) {
        return false;
    }
    std::vector<uint64_t> ext_recs;
    if (!ParseRecordAttributes(rec.data(), rec.size(), out_attrs, ext_recs)) {
        return false;
    }

    std::unordered_set<uint64_t> seen;
    seen.insert(mft_index);
    for (uint64_t ext : ext_recs) {
        if (!seen.insert(ext).second) continue;
        std::vector<uint8_t> ext_buf;
        if (!ReadMftRecordRaw(ext, ext_buf)) continue;
        std::vector<uint64_t> ignored;
        ParseRecordAttributes(ext_buf.data(), ext_buf.size(), out_attrs, ignored);
    }
    return true;
}

bool NtfsVolume::DecompressLznt1(const uint8_t* src, size_t src_len,
                                 uint8_t* dst, size_t dst_cap, size_t& out_len) {
    size_t spos = 0;
    size_t dpos = 0;
    while (spos + 2 <= src_len && dpos < dst_cap) {
        const uint16_t hdr = ReadU16(src + spos);
        spos += 2;
        if (hdr == 0) break;
        const size_t chunk_len = (hdr & 0x0FFFu) + 1u;
        const bool compressed = (hdr & 0x8000u) != 0;
        const size_t chunk_end = std::min(spos + chunk_len, src_len);

        if (!compressed) {
            const size_t copy = std::min(chunk_end - spos, dst_cap - dpos);
            std::memcpy(dst + dpos, src + spos, copy);
            spos = chunk_end;
            dpos += copy;
            continue;
        }

        const size_t chunk_dst_start = dpos;
        while (spos < chunk_end && dpos < dst_cap) {
            const uint8_t tags = src[spos++];
            for (int bit = 0; bit < 8 && spos < chunk_end && dpos < dst_cap; ++bit) {
                if (((tags >> bit) & 1u) == 0) {
                    dst[dpos++] = src[spos++];
                } else {
                    if (spos + 2 > chunk_end) { spos = chunk_end; break; }
                    const uint16_t token = ReadU16(src + spos);
                    spos += 2;
                    const size_t rel = dpos - chunk_dst_start;
                    uint32_t l_mask = 0x0FFFu;
                    uint32_t o_shift = 12u;
                    for (size_t i = rel > 0 ? rel - 1 : 0; i >= 0x10; i >>= 1) {
                        l_mask >>= 1;
                        --o_shift;
                    }
                    const size_t length = (token & l_mask) + 3u;
                    const size_t disp = (token >> o_shift) + 1u;
                    if (disp > dpos - chunk_dst_start) {
                        return false;
                    }
                    for (size_t k = 0; k < length && dpos < dst_cap; ++k) {
                        dst[dpos] = dst[dpos - disp];
                        ++dpos;
                    }
                }
            }
        }
        spos = chunk_end;
    }
    out_len = dpos;
    return true;
}

bool NtfsVolume::ReadAttributeData(const std::vector<AttrInfo>& attrs,
                                   uint32_t type,
                                   const std::string& attr_name,
                                   std::vector<uint8_t>& out_data,
                                   uint64_t max_bytes) const {
    out_data.clear();
    std::vector<const AttrInfo*> matching;
    for (const auto& a : attrs) {
        if (a.type == type && a.name == attr_name) {
            matching.push_back(&a);
        }
    }
    if (matching.empty()) return false;

    // Resident fast-path
    if (!matching[0]->non_resident) {
        out_data = matching[0]->resident_data;
        if (max_bytes > 0 && out_data.size() > max_bytes) {
            out_data.resize(static_cast<size_t>(max_bytes));
        }
        return true;
    }

    // Sort non-resident fragments by start_vcn and concatenate data runs
    std::sort(matching.begin(), matching.end(),
              [](const AttrInfo* a, const AttrInfo* b) { return a->start_vcn < b->start_vcn; });

    uint64_t total_size = 0;
    uint64_t init_size = 0;
    bool compressed = false;
    uint16_t comp_unit_shift = 0;
    std::vector<DataRun> all_runs;
    for (const AttrInfo* a : matching) {
        if (a->start_vcn == 0) {
            total_size = a->real_size;
            init_size = a->init_size;
            compressed = (a->flags & 0x0001u) != 0;
            comp_unit_shift = a->compression_unit;
        }
        all_runs.insert(all_runs.end(), a->runs.begin(), a->runs.end());
    }
    if (max_bytes > 0 && total_size > max_bytes) {
        total_size = max_bytes;
    }
    if (total_size == 0) {
        return true;
    }

    if (!compressed) {
        out_data.resize(static_cast<size_t>(total_size), 0);
        const uint64_t read_len = std::min(total_size, init_size > 0 ? init_size : total_size);
        return ReadNonResidentBytes(all_runs, 0, read_len, out_data.data());
    }

    // NTFS LZNT1 compressed attribute handling
    const uint64_t cu_clusters = 1ULL << (comp_unit_shift > 0 ? comp_unit_shift : 4);
    const uint64_t cu_bytes = cu_clusters * bytes_per_cluster_;
    out_data.assign(static_cast<size_t>(total_size), 0);

    size_t run_idx = 0;
    uint64_t run_consumed = 0;
    uint64_t out_off = 0;
    std::vector<uint8_t> comp_buf;
    std::vector<uint8_t> decomp_buf(static_cast<size_t>(cu_bytes));

    while (out_off < total_size && run_idx < all_runs.size()) {
        uint64_t cu_filled = 0;
        uint64_t real_clusters = 0;
        bool has_sparse = false;
        comp_buf.clear();

        while (cu_filled < cu_clusters && run_idx < all_runs.size()) {
            const auto& r = all_runs[run_idx];
            const uint64_t avail = r.cluster_count - run_consumed;
            const uint64_t take = std::min(avail, cu_clusters - cu_filled);
            if (r.lcn < 0) {
                has_sparse = true;
            } else {
                const size_t prev = comp_buf.size();
                comp_buf.resize(prev + static_cast<size_t>(take * bytes_per_cluster_));
                ReadClusters(r.lcn + static_cast<int64_t>(run_consumed), take, comp_buf.data() + prev);
                real_clusters += take;
            }
            cu_filled += take;
            run_consumed += take;
            if (run_consumed == r.cluster_count) {
                ++run_idx;
                run_consumed = 0;
            }
        }

        const size_t copy_len = static_cast<size_t>(std::min(cu_bytes, total_size - out_off));
        if (real_clusters == 0) {
            // Entire compression unit is zero
            std::memset(out_data.data() + out_off, 0, copy_len);
        } else if (!has_sparse && real_clusters == cu_clusters) {
            // Stored uncompressed
            std::memcpy(out_data.data() + out_off, comp_buf.data(), copy_len);
        } else {
            size_t out_len = 0;
            std::fill(decomp_buf.begin(), decomp_buf.end(), 0);
            if (!DecompressLznt1(comp_buf.data(), comp_buf.size(), decomp_buf.data(), decomp_buf.size(), out_len)) {
                return false;
            }
            std::memcpy(out_data.data() + out_off, decomp_buf.data(), copy_len);
        }
        out_off += copy_len;
    }
    return true;
}

bool NtfsVolume::ListDirectoryByMft(uint64_t mft_index, std::vector<DirEntry>& out_entries) const {
    out_entries.clear();
    std::vector<AttrInfo> attrs;
    if (!CollectAttributes(mft_index, attrs)) {
        return false;
    }

    struct Picked {
        DirEntry entry;
        int ns_priority = -1; // POSIX=3, Win32=2, Win32+DOS=2, DOS=0
    };
    std::unordered_map<uint64_t, Picked> by_mft;

    auto parse_index_entries = [&](const uint8_t* entries, size_t max_len) {
        size_t pos = 0;
        while (pos + 16 <= max_len) {
            const uint64_t file_ref = ReadU64(entries + pos) & 0x0000FFFFFFFFFFFFULL;
            const uint16_t entry_len = ReadU16(entries + pos + 8);
            const uint16_t key_len = ReadU16(entries + pos + 10);
            const uint32_t entry_flags = ReadU32(entries + pos + 12);
            if (entry_len < 16 || pos + entry_len > max_len) break;
            if ((entry_flags & 0x02u) != 0) break; // Last entry marker

            if (key_len >= 66 && pos + 16 + 66 <= pos + entry_len) {
                const uint8_t* fn = entries + pos + 16;
                const uint64_t data_size = ReadU64(fn + 48);
                const uint32_t file_attrs = ReadU32(fn + 56);
                const uint8_t name_len = fn[64];
                const uint8_t ns = fn[65];
                if (16 + 66 + static_cast<size_t>(name_len) * 2 <= entry_len) {
                    std::string name = Utf16LeToUtf8(fn + 66, name_len);
                    if (name != "." && !name.empty()) {
                        int prio = 1;
                        if (ns == 2) prio = 0;      // DOS 8.3
                        else if (ns == 0) prio = 3; // POSIX
                        else prio = 2;              // Win32 / Win32+DOS

                        auto it = by_mft.find(file_ref);
                        if (it == by_mft.end() || prio > it->second.ns_priority) {
                            Picked p;
                            p.entry.name = std::move(name);
                            p.entry.is_directory = (file_attrs & 0x10000000u) != 0;
                            p.entry.size = data_size;
                            p.entry.id = file_ref;
                            p.ns_priority = prio;
                            by_mft[file_ref] = std::move(p);
                        }
                    }
                }
            }
            pos += entry_len;
        }
    };

    // 1. $INDEX_ROOT "$I30"
    std::vector<uint8_t> ir;
    if (ReadAttributeData(attrs, kAttrIndexRoot, "$I30", ir) && ir.size() >= 32) {
        const uint32_t entries_off = 16u + ReadU32(ir.data() + 16);
        if (entries_off < ir.size()) {
            parse_index_entries(ir.data() + entries_off, ir.size() - entries_off);
        }
    }

    // 2. $INDEX_ALLOCATION "$I30" (INDX blocks)
    std::vector<uint8_t> ia;
    if (ReadAttributeData(attrs, kAttrIndexAllocation, "$I30", ia)) {
        for (size_t off = 0; off + index_block_size_ <= ia.size(); off += index_block_size_) {
            uint8_t* blk = ia.data() + off;
            if (std::memcmp(blk, "INDX", 4) != 0) continue;
            if (!ApplyUsaFixup(blk, index_block_size_)) continue;
            const uint32_t entries_off = 24u + ReadU32(blk + 24);
            if (entries_off < index_block_size_) {
                parse_index_entries(blk + entries_off, index_block_size_ - entries_off);
            }
        }
    }

    out_entries.reserve(by_mft.size());
    for (auto& kv : by_mft) {
        out_entries.push_back(std::move(kv.second.entry));
    }
    std::sort(out_entries.begin(), out_entries.end(),
              [](const DirEntry& a, const DirEntry& b) { return ToLower(a.name) < ToLower(b.name); });
    return true;
}

bool NtfsVolume::ResolvePathToMft(const std::string& path, uint64_t& out_mft, bool& out_is_dir) const {
    const auto parts = SplitPath(path);
    uint64_t cur = kMftRootDir;
    bool is_dir = true;
    for (const auto& part : parts) {
        if (!is_dir) return false;
        std::vector<DirEntry> entries;
        if (!ListDirectoryByMft(cur, entries)) return false;
        const std::string needle = ToLower(part);
        bool found = false;
        for (const auto& e : entries) {
            if (ToLower(e.name) == needle) {
                cur = e.id;
                is_dir = e.is_directory;
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    out_mft = cur;
    out_is_dir = is_dir;
    return true;
}

bool NtfsVolume::ListDirectory(const std::string& path,
                               std::vector<DirEntry>& out_entries,
                               std::string* error_out) const {
    uint64_t mft = 0;
    bool is_dir = false;
    if (!ResolvePathToMft(path, mft, is_dir) || !is_dir) {
        if (error_out) *error_out = "NTFS directory not found: " + path;
        return false;
    }
    return ListDirectoryByMft(mft, out_entries);
}

bool NtfsVolume::ReadFileByMft(uint64_t mft_index, std::vector<uint8_t>& out_data) const {
    std::vector<AttrInfo> attrs;
    if (!CollectAttributes(mft_index, attrs)) {
        return false;
    }
    return ReadAttributeData(attrs, kAttrData, "", out_data);
}

bool NtfsVolume::ReadFileByPath(const std::string& path,
                                std::vector<uint8_t>& out_data,
                                std::string* error_out) const {
    uint64_t mft = 0;
    bool is_dir = false;
    if (!ResolvePathToMft(path, mft, is_dir) || is_dir) {
        if (error_out) *error_out = "NTFS file not found: " + path;
        return false;
    }
    if (!ReadFileByMft(mft, out_data)) {
        if (error_out) *error_out = "Failed to read NTFS $DATA for: " + path;
        return false;
    }
    return true;
}

void NtfsVolume::ExtractDirRecursive(uint64_t mft_index,
                                     const std::string& rel_prefix,
                                     const std::string& out_root_dir,
                                     const ExtractFilter& filter,
                                     std::vector<std::pair<std::string, std::string>>& casefold_entries,
                                     ExtractStats& stats,
                                     std::unordered_map<uint64_t, bool>& visited) const {
    if (!visited.emplace(mft_index, true).second) return;
    std::vector<DirEntry> entries;
    if (!ListDirectoryByMft(mft_index, entries)) return;

    for (const auto& e : entries) {
        if (e.name.empty() || e.name[0] == '$') continue; // skip NTFS metadata files
        const std::string rel = rel_prefix.empty() ? e.name : (rel_prefix + "/" + e.name);
        if (e.is_directory) {
            ExtractDirRecursive(e.id, rel, out_root_dir, filter, casefold_entries, stats, visited);
            continue;
        }
        if (filter && !filter(rel)) {
            ++stats.files_skipped;
            continue;
        }
        std::vector<uint8_t> data;
        if (!ReadFileByMft(e.id, data)) {
            ++stats.files_failed;
            continue;
        }
        const std::filesystem::path dst = std::filesystem::path(out_root_dir) / rel;
        std::error_code ec;
        std::filesystem::create_directories(dst.parent_path(), ec);
        std::ofstream out(dst, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            ++stats.files_failed;
            continue;
        }
        if (!data.empty()) {
            out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
        casefold_entries.emplace_back(ToLower(rel), rel);
        ++stats.files_extracted;
        stats.bytes_written += data.size();
    }
}

bool NtfsVolume::ExtractTree(const std::string& out_root_dir,
                             const ExtractFilter& filter,
                             std::vector<std::pair<std::string, std::string>>& casefold_entries,
                             ExtractStats& stats,
                             std::string* error_out) const {
    if (!IsOpen()) {
        if (error_out) *error_out = "NTFS volume not open";
        return false;
    }
    std::unordered_map<uint64_t, bool> visited;
    ExtractDirRecursive(kMftRootDir, "", out_root_dir, filter, casefold_entries, stats, visited);
    return true;
}

// ===========================================================================
// Fat32Volume
// ===========================================================================

bool Fat32Volume::ReadPartitionBytes(uint64_t rel_offset, uint8_t* dst, size_t size) const {
    if (!disk_ || rel_offset + size > part_size_) {
        return false;
    }
    return disk_->ReadDisk(part_offset_ + rel_offset, dst, size);
}

bool Fat32Volume::Open(const FfuDisk& disk, const GptPartitionInfo& part, std::string* error_out) {
    disk_ = &disk;
    part_offset_ = part.first_lba * 512ULL;
    part_size_ = part.size_bytes;

    uint8_t bpb[512]{};
    if (!ReadPartitionBytes(0, bpb, sizeof(bpb))) {
        disk_ = nullptr;
        if (error_out) *error_out = "Failed to read FAT32 boot sector";
        return false;
    }
    if (std::memcmp(bpb + 82, "FAT32   ", 8) != 0) {
        disk_ = nullptr;
        if (error_out) *error_out = "Partition is not FAT32";
        return false;
    }
    bytes_per_sector_ = ReadU16(bpb + 0x0B);
    sectors_per_cluster_ = bpb[0x0D];
    reserved_sectors_ = ReadU16(bpb + 0x0E);
    num_fats_ = bpb[0x10];
    sectors_per_fat_ = ReadU32(bpb + 0x24);
    root_cluster_ = ReadU32(bpb + 0x2C);
    if (bytes_per_sector_ == 0 || sectors_per_cluster_ == 0 || sectors_per_fat_ == 0) {
        disk_ = nullptr;
        if (error_out) *error_out = "Invalid FAT32 BPB geometry";
        return false;
    }
    bytes_per_cluster_ = bytes_per_sector_ * sectors_per_cluster_;
    fat_offset_ = static_cast<uint64_t>(reserved_sectors_) * bytes_per_sector_;
    data_offset_ = fat_offset_ + static_cast<uint64_t>(num_fats_) * sectors_per_fat_ * bytes_per_sector_;
    return true;
}

uint32_t Fat32Volume::ReadFatEntry(uint32_t cluster) const {
    uint8_t buf[4]{};
    if (!ReadPartitionBytes(fat_offset_ + static_cast<uint64_t>(cluster) * 4u, buf, 4)) {
        return 0x0FFFFFFFu;
    }
    return ReadU32(buf) & 0x0FFFFFFFu;
}

bool Fat32Volume::ReadClusterChain(uint32_t start_cluster, std::vector<uint8_t>& out_data, uint64_t max_bytes) const {
    out_data.clear();
    if (start_cluster < 2) return true;
    std::unordered_set<uint32_t> seen;
    uint32_t cur = start_cluster;
    while (cur >= 2 && cur < 0x0FFFFFF8u) {
        if (!seen.insert(cur).second) break;
        const size_t prev = out_data.size();
        out_data.resize(prev + bytes_per_cluster_);
        const uint64_t off = data_offset_ + static_cast<uint64_t>(cur - 2) * bytes_per_cluster_;
        if (!ReadPartitionBytes(off, out_data.data() + prev, bytes_per_cluster_)) {
            return false;
        }
        if (max_bytes > 0 && out_data.size() >= max_bytes) {
            out_data.resize(static_cast<size_t>(max_bytes));
            break;
        }
        cur = ReadFatEntry(cur);
    }
    return true;
}

bool Fat32Volume::ListDirectoryByCluster(uint32_t cluster, std::vector<DirEntry>& out_entries) const {
    out_entries.clear();
    std::vector<uint8_t> raw;
    if (!ReadClusterChain(cluster, raw)) return false;

    std::string lfn_parts[20];
    bool has_lfn = false;

    for (size_t off = 0; off + 32 <= raw.size(); off += 32) {
        const uint8_t* ent = raw.data() + off;
        if (ent[0] == 0x00) break; // End of directory
        if (ent[0] == 0xE5) { has_lfn = false; continue; } // Deleted
        const uint8_t attr = ent[11];
        if (attr == 0x0Fu) {
            // LFN entry
            const uint8_t seq = ent[0] & 0x1Fu;
            if (seq >= 1 && seq <= 20) {
                uint8_t u16[26]{};
                std::memcpy(u16, ent + 1, 10);
                std::memcpy(u16 + 10, ent + 14, 12);
                std::memcpy(u16 + 22, ent + 28, 4);
                std::string chunk;
                for (int i = 0; i < 13; ++i) {
                    const uint16_t ch = ReadU16(u16 + i * 2);
                    if (ch == 0x0000 || ch == 0xFFFF) break;
                    chunk.push_back(ch < 128 ? static_cast<char>(ch) : '?');
                }
                lfn_parts[seq - 1] = std::move(chunk);
                has_lfn = true;
            }
            continue;
        }
        if ((attr & 0x08u) != 0) { has_lfn = false; continue; } // Volume label

        std::string name;
        if (has_lfn) {
            for (const auto& p : lfn_parts) name += p;
            for (auto& p : lfn_parts) p.clear();
            has_lfn = false;
        } else {
            std::string base(reinterpret_cast<const char*>(ent), 8);
            std::string ext(reinterpret_cast<const char*>(ent + 8), 3);
            while (!base.empty() && base.back() == ' ') base.pop_back();
            while (!ext.empty() && ext.back() == ' ') ext.pop_back();
            name = ext.empty() ? base : (base + "." + ext);
        }
        if (name == "." || name == ".." || name.empty()) continue;

        const uint32_t hi = ReadU16(ent + 20);
        const uint32_t lo = ReadU16(ent + 26);
        DirEntry de;
        de.name = std::move(name);
        de.is_directory = (attr & 0x10u) != 0;
        de.size = ReadU32(ent + 28);
        de.id = (hi << 16) | lo;
        out_entries.push_back(std::move(de));
    }
    return true;
}

bool Fat32Volume::ListDirectory(const std::string& path,
                                std::vector<DirEntry>& out_entries,
                                std::string* error_out) const {
    uint32_t cur = root_cluster_;
    bool is_dir = true;
    for (const auto& part : SplitPath(path)) {
        if (!is_dir) {
            if (error_out) *error_out = "FAT32 path not found: " + path;
            return false;
        }
        std::vector<DirEntry> entries;
        if (!ListDirectoryByCluster(cur, entries)) return false;
        const std::string needle = ToLower(part);
        bool found = false;
        for (const auto& e : entries) {
            if (ToLower(e.name) == needle) {
                cur = static_cast<uint32_t>(e.id);
                is_dir = e.is_directory;
                found = true;
                break;
            }
        }
        if (!found) {
            if (error_out) *error_out = "FAT32 path not found: " + path;
            return false;
        }
    }
    return is_dir && ListDirectoryByCluster(cur, out_entries);
}

bool Fat32Volume::ReadFileByPath(const std::string& path,
                                 std::vector<uint8_t>& out_data,
                                 std::string* error_out) const {
    const auto parts = SplitPath(path);
    if (parts.empty()) return false;
    uint32_t cur = root_cluster_;
    uint64_t fsize = 0;
    bool is_dir = true;
    for (const auto& part : parts) {
        if (!is_dir) return false;
        std::vector<DirEntry> entries;
        if (!ListDirectoryByCluster(cur, entries)) return false;
        const std::string needle = ToLower(part);
        bool found = false;
        for (const auto& e : entries) {
            if (ToLower(e.name) == needle) {
                cur = static_cast<uint32_t>(e.id);
                is_dir = e.is_directory;
                fsize = e.size;
                found = true;
                break;
            }
        }
        if (!found) {
            if (error_out) *error_out = "FAT32 file not found: " + path;
            return false;
        }
    }
    if (is_dir) return false;
    return ReadClusterChain(cur, out_data, fsize);
}

void Fat32Volume::ExtractDirRecursive(uint32_t cluster,
                                      const std::string& rel_prefix,
                                      const std::string& out_root_dir,
                                      const ExtractFilter& filter,
                                      std::vector<std::pair<std::string, std::string>>& casefold_entries,
                                      ExtractStats& stats,
                                      std::unordered_map<uint32_t, bool>& visited) const {
    if (!visited.emplace(cluster, true).second) return;
    std::vector<DirEntry> entries;
    if (!ListDirectoryByCluster(cluster, entries)) return;

    for (const auto& e : entries) {
        const std::string rel = rel_prefix.empty() ? e.name : (rel_prefix + "/" + e.name);
        if (e.is_directory) {
            ExtractDirRecursive(static_cast<uint32_t>(e.id), rel, out_root_dir, filter, casefold_entries, stats, visited);
            continue;
        }
        if (filter && !filter(rel)) {
            ++stats.files_skipped;
            continue;
        }
        std::vector<uint8_t> data;
        if (!ReadClusterChain(static_cast<uint32_t>(e.id), data, e.size)) {
            ++stats.files_failed;
            continue;
        }
        const std::filesystem::path dst = std::filesystem::path(out_root_dir) / rel;
        std::error_code ec;
        std::filesystem::create_directories(dst.parent_path(), ec);
        std::ofstream out(dst, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            ++stats.files_failed;
            continue;
        }
        if (!data.empty()) {
            out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
        casefold_entries.emplace_back(ToLower(rel), rel);
        ++stats.files_extracted;
        stats.bytes_written += data.size();
    }
}

bool Fat32Volume::ExtractTree(const std::string& out_root_dir,
                              const ExtractFilter& filter,
                              std::vector<std::pair<std::string, std::string>>& casefold_entries,
                              ExtractStats& stats,
                              std::string* error_out) const {
    if (!IsOpen()) {
        if (error_out) *error_out = "FAT32 volume not open";
        return false;
    }
    std::unordered_map<uint32_t, bool> visited;
    ExtractDirRecursive(root_cluster_, "", out_root_dir, filter, casefold_entries, stats, visited);
    return true;
}

} // namespace ffubox::prep
