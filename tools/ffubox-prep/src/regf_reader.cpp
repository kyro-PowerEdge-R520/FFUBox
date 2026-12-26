#include "ffubox/prep/regf_reader.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>

namespace ffubox::prep {

namespace {

constexpr uint32_t kHiveDataBase = 0x1000u;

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
inline int32_t ReadI32(const uint8_t* p) {
    int32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string DecodeUtf16LeAscii(const uint8_t* data, size_t byte_len) {
    std::string out;
    out.reserve(byte_len / 2);
    for (size_t i = 0; i + 1 < byte_len; i += 2) {
        const uint16_t cp = ReadU16(data + i);
        if (cp == 0) break;
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

std::vector<std::string> SplitRegPath(const std::string& path) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : path) {
        if (c == '\\' || c == '/') {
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

std::string RegValueEntry::AsString() const {
    if (data.empty()) return {};
    if (type == 1 || type == 2) { // REG_SZ / REG_EXPAND_SZ
        return DecodeUtf16LeAscii(data.data(), data.size());
    }
    if (type == 7) { // REG_MULTI_SZ
        std::string out;
        size_t pos = 0;
        while (pos + 1 < data.size()) {
            const uint16_t ch = ReadU16(data.data() + pos);
            if (ch == 0) {
                if (pos + 3 < data.size() && ReadU16(data.data() + pos + 2) == 0) break;
                if (!out.empty()) out.push_back(';');
                pos += 2;
                continue;
            }
            out.push_back(ch < 128 ? static_cast<char>(ch) : '?');
            pos += 2;
        }
        return out;
    }
    return {};
}

std::optional<uint32_t> RegValueEntry::AsDword() const {
    if (type == 4 && data.size() >= 4) {
        return ReadU32(data.data());
    }
    return std::nullopt;
}

bool RegfHive::OpenBuffer(const uint8_t* data, size_t size, std::string* error_out) {
    buf_.clear();
    root_cell_rel_ = 0;
    if (!data || size < kHiveDataBase) {
        if (error_out) *error_out = "Hive buffer too small (< 4KB)";
        return false;
    }
    if (std::memcmp(data, "regf", 4) != 0) {
        if (error_out) *error_out = "Invalid regf signature";
        return false;
    }
    buf_.assign(data, data + size);
    root_cell_rel_ = ReadU32(buf_.data() + 0x24);
    if (kHiveDataBase + root_cell_rel_ + 4 > buf_.size()) {
        buf_.clear();
        if (error_out) *error_out = "Invalid root cell offset in regf header";
        return false;
    }
    return true;
}

bool RegfHive::OpenFile(const std::string& path, std::string* error_out) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        if (error_out) *error_out = "Failed to open hive file: " + path;
        return false;
    }
    const auto sz = file.tellg();
    if (sz <= 0) {
        if (error_out) *error_out = "Empty hive file: " + path;
        return false;
    }
    std::vector<uint8_t> tmp(static_cast<size_t>(sz));
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(tmp.data()), sz);
    return OpenBuffer(tmp.data(), tmp.size(), error_out);
}

bool RegfHive::GetCellPayload(uint32_t rel_off, const uint8_t*& out_ptr, uint32_t& out_len) const {
    if (rel_off == 0xFFFFFFFFu) return false;
    const uint64_t abs_off = static_cast<uint64_t>(kHiveDataBase) + rel_off;
    if (abs_off + 4 > buf_.size()) return false;
    const int32_t raw_size = ReadI32(buf_.data() + abs_off);
    const uint32_t cell_size = static_cast<uint32_t>(raw_size < 0 ? -raw_size : raw_size);
    if (cell_size < 4 || abs_off + cell_size > buf_.size()) return false;
    out_ptr = buf_.data() + abs_off + 4;
    out_len = cell_size - 4;
    return true;
}

bool RegfHive::ReadNkName(uint32_t nk_off, std::string& out_name) const {
    const uint8_t* p = nullptr;
    uint32_t len = 0;
    if (!GetCellPayload(nk_off, p, len) || len < 76) return false;
    if (std::memcmp(p, "nk", 2) != 0) return false;
    const uint16_t flags = ReadU16(p + 2);
    const uint16_t name_len = ReadU16(p + 72);
    if (76u + name_len > len) return false;
    if ((flags & 0x0020u) != 0) {
        // KEY_COMP_NAME (ASCII/Latin-1)
        out_name.assign(reinterpret_cast<const char*>(p + 76), name_len);
    } else {
        out_name = DecodeUtf16LeAscii(p + 76, name_len);
    }
    return true;
}

void RegfHive::CollectSubkeysFromList(uint32_t list_rel_off,
                                      std::vector<std::pair<std::string, uint32_t>>& out,
                                      int depth) const {
    if (depth > 8 || list_rel_off == 0xFFFFFFFFu) return;
    const uint8_t* p = nullptr;
    uint32_t len = 0;
    if (!GetCellPayload(list_rel_off, p, len) || len < 4) return;
    const uint16_t count = ReadU16(p + 2);

    if (std::memcmp(p, "lf", 2) == 0 || std::memcmp(p, "lh", 2) == 0) {
        for (uint16_t i = 0; i < count && 4u + (i + 1) * 8u <= len; ++i) {
            const uint32_t child_off = ReadU32(p + 4u + i * 8u);
            std::string name;
            if (ReadNkName(child_off, name)) {
                out.emplace_back(std::move(name), child_off);
            }
        }
    } else if (std::memcmp(p, "li", 2) == 0) {
        for (uint16_t i = 0; i < count && 4u + (i + 1) * 4u <= len; ++i) {
            const uint32_t child_off = ReadU32(p + 4u + i * 4u);
            std::string name;
            if (ReadNkName(child_off, name)) {
                out.emplace_back(std::move(name), child_off);
            }
        }
    } else if (std::memcmp(p, "ri", 2) == 0) {
        for (uint16_t i = 0; i < count && 4u + (i + 1) * 4u <= len; ++i) {
            const uint32_t sub_list_off = ReadU32(p + 4u + i * 4u);
            CollectSubkeysFromList(sub_list_off, out, depth + 1);
        }
    }
}

bool RegfHive::FindSubkey(uint32_t nk_off, const std::string& name, uint32_t& out_child_off) const {
    const uint8_t* p = nullptr;
    uint32_t len = 0;
    if (!GetCellPayload(nk_off, p, len) || len < 76 || std::memcmp(p, "nk", 2) != 0) {
        return false;
    }
    const uint32_t subkey_count = ReadU32(p + 20);
    const uint32_t subkey_list_off = ReadU32(p + 28);
    if (subkey_count == 0 || subkey_list_off == 0xFFFFFFFFu) {
        return false;
    }
    std::vector<std::pair<std::string, uint32_t>> children;
    CollectSubkeysFromList(subkey_list_off, children);
    const std::string needle = ToLower(name);
    for (const auto& kv : children) {
        if (ToLower(kv.first) == needle) {
            out_child_off = kv.second;
            return true;
        }
    }
    return false;
}

bool RegfHive::ResolveKey(const std::string& key_path, uint32_t& out_nk_off) const {
    if (!IsOpen()) return false;
    uint32_t cur = root_cell_rel_;
    for (const auto& part : SplitRegPath(key_path)) {
        uint32_t next = 0;
        if (!FindSubkey(cur, part, next)) {
            return false;
        }
        cur = next;
    }
    out_nk_off = cur;
    return true;
}

bool RegfHive::ReadVkEntry(uint32_t vk_rel_off, RegValueEntry& out_entry) const {
    const uint8_t* p = nullptr;
    uint32_t len = 0;
    if (!GetCellPayload(vk_rel_off, p, len) || len < 20 || std::memcmp(p, "vk", 2) != 0) {
        return false;
    }
    const uint16_t name_len = ReadU16(p + 2);
    const uint32_t data_len_raw = ReadU32(p + 4);
    const uint32_t data_off_or_val = ReadU32(p + 8);
    const uint32_t data_type = ReadU32(p + 12);
    const uint16_t flags = ReadU16(p + 16);

    if (20u + name_len > len) return false;
    out_entry.type = data_type;
    if (name_len == 0) {
        out_entry.name.clear();
    } else if ((flags & 0x0001u) != 0) {
        out_entry.name.assign(reinterpret_cast<const char*>(p + 20), name_len);
    } else {
        out_entry.name = DecodeUtf16LeAscii(p + 20, name_len);
    }

    const bool inline_data = (data_len_raw & 0x80000000u) != 0;
    const uint32_t actual_len = data_len_raw & 0x7FFFFFFFu;
    out_entry.data.clear();
    if (inline_data) {
        const size_t copy_len = std::min<size_t>(actual_len, 4);
        out_entry.data.resize(copy_len);
        std::memcpy(out_entry.data.data(), p + 8, copy_len);
    } else if (actual_len > 0) {
        const uint8_t* dptr = nullptr;
        uint32_t dcell_len = 0;
        if (GetCellPayload(data_off_or_val, dptr, dcell_len)) {
            const size_t copy_len = std::min<size_t>(actual_len, dcell_len);
            out_entry.data.assign(dptr, dptr + copy_len);
        }
    }
    return true;
}

bool RegfHive::EnumValues(const std::string& key_path, std::vector<RegValueEntry>& out_values) const {
    out_values.clear();
    uint32_t nk_off = 0;
    if (!ResolveKey(key_path, nk_off)) return false;

    const uint8_t* p = nullptr;
    uint32_t len = 0;
    if (!GetCellPayload(nk_off, p, len) || len < 76) return false;
    const uint32_t val_count = ReadU32(p + 36);
    const uint32_t val_list_off = ReadU32(p + 40);
    if (val_count == 0 || val_list_off == 0xFFFFFFFFu) return true;

    const uint8_t* vlist = nullptr;
    uint32_t vlist_len = 0;
    if (!GetCellPayload(val_list_off, vlist, vlist_len)) return false;

    for (uint32_t i = 0; i < val_count && (i + 1) * 4u <= vlist_len; ++i) {
        const uint32_t vk_off = ReadU32(vlist + i * 4u);
        RegValueEntry entry;
        if (ReadVkEntry(vk_off, entry)) {
            out_values.push_back(std::move(entry));
        }
    }
    return true;
}

bool RegfHive::EnumSubkeys(const std::string& key_path, std::vector<std::string>& out_subkeys) const {
    out_subkeys.clear();
    uint32_t nk_off = 0;
    if (!ResolveKey(key_path, nk_off)) return false;
    const uint8_t* p = nullptr;
    uint32_t len = 0;
    if (!GetCellPayload(nk_off, p, len) || len < 76) return false;
    const uint32_t subkey_list_off = ReadU32(p + 28);
    if (subkey_list_off == 0xFFFFFFFFu) return true;
    std::vector<std::pair<std::string, uint32_t>> children;
    CollectSubkeysFromList(subkey_list_off, children);
    out_subkeys.reserve(children.size());
    for (auto& kv : children) out_subkeys.push_back(std::move(kv.first));
    return true;
}

std::optional<std::string> RegfHive::GetStringValue(const std::string& key_path,
                                                    const std::string& value_name) const {
    std::vector<RegValueEntry> vals;
    if (!EnumValues(key_path, vals)) return std::nullopt;
    const std::string needle = ToLower(value_name);
    for (const auto& v : vals) {
        if (ToLower(v.name) == needle) {
            return v.AsString();
        }
    }
    return std::nullopt;
}

std::optional<uint32_t> RegfHive::GetDwordValue(const std::string& key_path,
                                                const std::string& value_name) const {
    std::vector<RegValueEntry> vals;
    if (!EnumValues(key_path, vals)) return std::nullopt;
    const std::string needle = ToLower(value_name);
    for (const auto& v : vals) {
        if (ToLower(v.name) == needle) {
            return v.AsDword();
        }
    }
    return std::nullopt;
}

DeviceTargetingInfo RegfHive::ReadDeviceTargetingInfo(const RegfHive& system_hive) {
    DeviceTargetingInfo info;
    // Try both direct Platform\DeviceTargetingInfo and ControlSet001\...
    const std::vector<std::string> paths = {
        "Platform\\DeviceTargetingInfo",
        "ControlSet001\\Platform\\DeviceTargetingInfo",
    };
    for (const auto& base : paths) {
        if (auto v = system_hive.GetStringValue(base, "PhoneManufacturer")) {
            info.phone_manufacturer = *v;
            info.phone_model_name = system_hive.GetStringValue(base, "PhoneModelName").value_or("");
            info.phone_hardware_variant = system_hive.GetStringValue(base, "PhoneHardwareVariant").value_or("");
            info.phone_manufacturer_model_name = system_hive.GetStringValue(base, "PhoneManufacturerModelName").value_or("");
            info.phone_soc_version = system_hive.GetStringValue(base, "PhoneSOCVersion").value_or("");
            info.phone_mobile_operator_name = system_hive.GetStringValue(base, "PhoneMobileOperatorName").value_or("");
            break;
        }
    }
    return info;
}

OsCurrentVersionInfo RegfHive::ReadCurrentVersion(const RegfHive& software_hive) {
    OsCurrentVersionInfo info;
    const std::string base = "Microsoft\\Windows NT\\CurrentVersion";
    info.product_name = software_hive.GetStringValue(base, "ProductName").value_or("");
    info.current_build = software_hive.GetStringValue(base, "CurrentBuild").value_or("");
    info.current_build_number = software_hive.GetStringValue(base, "CurrentBuildNumber").value_or("");
    info.build_lab_ex = software_hive.GetStringValue(base, "BuildLabEx").value_or("");
    info.edition_id = software_hive.GetStringValue(base, "EditionID").value_or("");
    return info;
}

} // namespace ffubox::prep
