#pragma once

#include "ffubox/prep/ffu_parser.h"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ffubox::prep {

struct DirEntry {
    std::string name;
    bool is_directory = false;
    uint64_t size = 0;
    uint64_t id = 0; // MFT index (NTFS) or starting cluster (FAT32)
};

struct ExtractStats {
    uint64_t files_extracted = 0;
    uint64_t dirs_created = 0;
    uint64_t bytes_written = 0;
    uint64_t files_skipped = 0;
    uint64_t files_failed = 0;
};

// Filter callback receives normalized forward-slash relative path (e.g. "Windows/System32/ntdll.dll")
// and returns true if the file should be extracted.
using ExtractFilter = std::function<bool(const std::string& rel_path)>;

// Self-contained read-only NTFS parser operating directly on an FfuDisk partition.
class NtfsVolume {
public:
    NtfsVolume() = default;

    bool Open(const FfuDisk& disk, const GptPartitionInfo& part, std::string* error_out = nullptr);
    bool IsOpen() const { return disk_ != nullptr; }

    bool ListDirectory(const std::string& path,
                       std::vector<DirEntry>& out_entries,
                       std::string* error_out = nullptr) const;

    bool ReadFileByPath(const std::string& path,
                        std::vector<uint8_t>& out_data,
                        std::string* error_out = nullptr) const;

    bool ExtractTree(const std::string& out_root_dir,
                     const ExtractFilter& filter,
                     std::vector<std::pair<std::string, std::string>>& casefold_entries,
                     ExtractStats& stats,
                     std::string* error_out = nullptr) const;

private:
    struct DataRun {
        int64_t lcn = -1; // -1 = sparse (all zeros)
        uint64_t cluster_count = 0;
    };

    struct AttrInfo {
        uint32_t type = 0;
        std::string name;
        bool non_resident = false;
        uint16_t flags = 0; // 0x0001 = compressed
        uint16_t compression_unit = 0;
        uint64_t real_size = 0;
        uint64_t init_size = 0;
        std::vector<uint8_t> resident_data;
        std::vector<DataRun> runs;
        uint64_t start_vcn = 0;
        uint64_t end_vcn = 0;
    };

    bool ReadPartitionBytes(uint64_t rel_offset, uint8_t* dst, size_t size) const;
    bool ReadClusters(int64_t lcn, uint64_t count, uint8_t* dst) const;
    bool ApplyUsaFixup(uint8_t* record, size_t record_size) const;
    bool ReadMftRecordRaw(uint64_t mft_index, std::vector<uint8_t>& out_rec) const;
    bool CollectAttributes(uint64_t mft_index,
                           std::vector<AttrInfo>& out_attrs,
                           int depth = 0) const;
    bool ParseRecordAttributes(const uint8_t* rec,
                               size_t rec_size,
                               std::vector<AttrInfo>& out_attrs,
                               std::vector<uint64_t>& out_ext_records) const;
    static std::vector<DataRun> ParseDataRuns(const uint8_t* buf, size_t max_len);
    bool ReadNonResidentBytes(const std::vector<DataRun>& runs,
                              uint64_t offset,
                              uint64_t length,
                              uint8_t* dst) const;
    bool ReadAttributeData(const std::vector<AttrInfo>& attrs,
                           uint32_t type,
                           const std::string& attr_name,
                           std::vector<uint8_t>& out_data,
                           uint64_t max_bytes = 0) const;
    static bool DecompressLznt1(const uint8_t* src, size_t src_len,
                                uint8_t* dst, size_t dst_cap, size_t& out_len);
    bool ListDirectoryByMft(uint64_t mft_index, std::vector<DirEntry>& out_entries) const;
    bool ResolvePathToMft(const std::string& path, uint64_t& out_mft, bool& out_is_dir) const;
    bool ReadFileByMft(uint64_t mft_index, std::vector<uint8_t>& out_data) const;
    void ExtractDirRecursive(uint64_t mft_index,
                             const std::string& rel_prefix,
                             const std::string& out_root_dir,
                             const ExtractFilter& filter,
                             std::vector<std::pair<std::string, std::string>>& casefold_entries,
                             ExtractStats& stats,
                             std::unordered_map<uint64_t, bool>& visited) const;

    const FfuDisk* disk_ = nullptr;
    uint64_t part_offset_ = 0;
    uint64_t part_size_ = 0;
    uint32_t bytes_per_sector_ = 512;
    uint32_t sectors_per_cluster_ = 8;
    uint32_t bytes_per_cluster_ = 4096;
    uint32_t mft_record_size_ = 1024;
    uint32_t index_block_size_ = 4096;
    uint64_t mft_start_lcn_ = 0;
    std::vector<DataRun> mft_runs_;
};

// Minimal read-only FAT32 parser operating directly on an FfuDisk partition (EFIESP/PLAT/DPP).
class Fat32Volume {
public:
    Fat32Volume() = default;

    bool Open(const FfuDisk& disk, const GptPartitionInfo& part, std::string* error_out = nullptr);
    bool IsOpen() const { return disk_ != nullptr; }

    bool ListDirectory(const std::string& path,
                       std::vector<DirEntry>& out_entries,
                       std::string* error_out = nullptr) const;

    bool ReadFileByPath(const std::string& path,
                        std::vector<uint8_t>& out_data,
                        std::string* error_out = nullptr) const;

    bool ExtractTree(const std::string& out_root_dir,
                     const ExtractFilter& filter,
                     std::vector<std::pair<std::string, std::string>>& casefold_entries,
                     ExtractStats& stats,
                     std::string* error_out = nullptr) const;

private:
    bool ReadPartitionBytes(uint64_t rel_offset, uint8_t* dst, size_t size) const;
    uint32_t ReadFatEntry(uint32_t cluster) const;
    bool ReadClusterChain(uint32_t start_cluster, std::vector<uint8_t>& out_data, uint64_t max_bytes = 0) const;
    bool ListDirectoryByCluster(uint32_t cluster, std::vector<DirEntry>& out_entries) const;
    void ExtractDirRecursive(uint32_t cluster,
                             const std::string& rel_prefix,
                             const std::string& out_root_dir,
                             const ExtractFilter& filter,
                             std::vector<std::pair<std::string, std::string>>& casefold_entries,
                             ExtractStats& stats,
                             std::unordered_map<uint32_t, bool>& visited) const;

    const FfuDisk* disk_ = nullptr;
    uint64_t part_offset_ = 0;
    uint64_t part_size_ = 0;
    uint32_t bytes_per_sector_ = 512;
    uint32_t sectors_per_cluster_ = 8;
    uint32_t bytes_per_cluster_ = 4096;
    uint32_t reserved_sectors_ = 0;
    uint32_t num_fats_ = 2;
    uint32_t sectors_per_fat_ = 0;
    uint32_t root_cluster_ = 2;
    uint64_t fat_offset_ = 0;
    uint64_t data_offset_ = 0;
};

} // namespace ffubox::prep
