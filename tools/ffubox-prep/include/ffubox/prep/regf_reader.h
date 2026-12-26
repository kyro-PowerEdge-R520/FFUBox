#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ffubox::prep {

struct RegValueEntry {
    std::string name;
    uint32_t type = 0; // 1=REG_SZ, 2=REG_EXPAND_SZ, 3=REG_BINARY, 4=REG_DWORD, 7=REG_MULTI_SZ
    std::vector<uint8_t> data;
    std::string AsString() const;
    std::optional<uint32_t> AsDword() const;
};

struct DeviceTargetingInfo {
    std::string phone_manufacturer;
    std::string phone_model_name;
    std::string phone_hardware_variant;
    std::string phone_manufacturer_model_name;
    std::string phone_soc_version;
    std::string phone_mobile_operator_name;
};

struct OsCurrentVersionInfo {
    std::string product_name;
    std::string current_build;
    std::string current_build_number;
    std::string build_lab_ex;
    std::string edition_id;
};

// Offline Windows Registry hive (regf/hbin) reader with zero external dependencies.
class RegfHive {
public:
    RegfHive() = default;

    bool OpenBuffer(const uint8_t* data, size_t size, std::string* error_out = nullptr);
    bool OpenFile(const std::string& path, std::string* error_out = nullptr);
    bool IsOpen() const { return !buf_.empty(); }

    std::optional<std::string> GetStringValue(const std::string& key_path, const std::string& value_name) const;
    std::optional<uint32_t> GetDwordValue(const std::string& key_path, const std::string& value_name) const;
    bool EnumValues(const std::string& key_path, std::vector<RegValueEntry>& out_values) const;
    bool EnumSubkeys(const std::string& key_path, std::vector<std::string>& out_subkeys) const;

    static DeviceTargetingInfo ReadDeviceTargetingInfo(const RegfHive& system_hive);
    static OsCurrentVersionInfo ReadCurrentVersion(const RegfHive& software_hive);

private:
    bool ResolveKey(const std::string& key_path, uint32_t& out_nk_off) const;
    bool GetCellPayload(uint32_t rel_off, const uint8_t*& out_ptr, uint32_t& out_len) const;
    bool FindSubkey(uint32_t nk_off, const std::string& name, uint32_t& out_child_off) const;
    void CollectSubkeysFromList(uint32_t list_rel_off,
                                std::vector<std::pair<std::string, uint32_t>>& out,
                                int depth = 0) const;
    bool ReadNkName(uint32_t nk_off, std::string& out_name) const;
    bool ReadVkEntry(uint32_t vk_rel_off, RegValueEntry& out_entry) const;

    std::vector<uint8_t> buf_;
    uint32_t root_cell_rel_ = 0;
};

} // namespace ffubox::prep
