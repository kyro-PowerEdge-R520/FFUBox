#include "ffubox/nt32/apiset.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/pe_armnt.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>

namespace ffubox::nt32 {

namespace {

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

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string StripDllSuffix(std::string name) {
    name = ToLower(std::move(name));
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".dll") == 0) {
        name.resize(name.size() - 4);
    }
    return name;
}

std::string Utf16ToAscii(const uint8_t* data, size_t byte_len) {
    std::string out;
    out.reserve(byte_len / 2);
    for (size_t i = 0; i + 1 < byte_len; i += 2) {
        const uint16_t ch = ReadU16(data + i);
        if (ch == 0) break;
        out.push_back(ch < 128 ? static_cast<char>(ch) : '?');
    }
    return out;
}

} // namespace

bool ApiSetResolver::IsApiSetName(const std::string& dll_name) {
    const std::string lc = ToLower(dll_name);
    return lc.rfind("api-ms-", 0) == 0 || lc.rfind("ext-ms-", 0) == 0;
}

bool ApiSetResolver::ParseV2(const uint8_t* base, size_t size, std::string* error_out) {
    if (size < 8) {
        if (error_out) *error_out = "ApiSet v2 header truncated";
        return false;
    }
    const uint32_t count = ReadU32(base + 4);
    for (uint32_t i = 0; i < count && 8u + (i + 1) * 12u <= size; ++i) {
        const uint8_t* ent = base + 8u + i * 12u;
        const uint32_t name_off = ReadU32(ent + 0);
        const uint32_t name_len = ReadU32(ent + 4);
        const uint32_t val_off  = ReadU32(ent + 8);
        if (name_off + name_len > size || val_off + 4 > size) continue;
        std::string key = "api-" + StripDllSuffix(Utf16ToAscii(base + name_off, name_len));
        const uint32_t val_count = ReadU32(base + val_off);
        std::vector<ApiSetHostEntry> hosts;
        for (uint32_t j = 0; j < val_count && val_off + 4u + (j + 1) * 16u <= size; ++j) {
            const uint8_t* ve = base + val_off + 4u + j * 16u;
            const uint32_t alias_off = ReadU32(ve + 0);
            const uint32_t alias_len = ReadU32(ve + 4);
            const uint32_t host_off  = ReadU32(ve + 8);
            const uint32_t host_len  = ReadU32(ve + 12);
            if (host_off + host_len > size) continue;
            ApiSetHostEntry he;
            if (alias_len > 0 && alias_off + alias_len <= size) {
                he.alias_module = ToLower(Utf16ToAscii(base + alias_off, alias_len));
            }
            he.host_dll = Utf16ToAscii(base + host_off, host_len);
            hosts.push_back(std::move(he));
        }
        if (!hosts.empty()) {
            const auto dash = key.rfind('-');
            if (dash != std::string::npos) {
                const std::string base_prefix = key.substr(0, dash);
                if (entries_.find(base_prefix) == entries_.end()) {
                    entries_[base_prefix] = hosts;
                }
            }
            entries_[std::move(key)] = std::move(hosts);
        }
    }
    return true;
}

bool ApiSetResolver::ParseV4(const uint8_t* base, size_t size, std::string* error_out) {
    if (size < 16) {
        if (error_out) *error_out = "ApiSet v4 header truncated";
        return false;
    }
    const uint32_t count = ReadU32(base + 12);
    for (uint32_t i = 0; i < count && 16u + (i + 1) * 16u <= size; ++i) {
        const uint8_t* ent = base + 16u + i * 16u;
        const uint32_t name_off = ReadU32(ent + 4);
        const uint32_t name_len = ReadU32(ent + 8);
        const uint32_t val_off  = ReadU32(ent + 12);
        if (name_off + name_len > size || val_off + 8 > size) continue;
        std::string key = "api-" + StripDllSuffix(Utf16ToAscii(base + name_off, name_len));
        const uint32_t val_count = ReadU32(base + val_off + 4);
        std::vector<ApiSetHostEntry> hosts;
        for (uint32_t j = 0; j < val_count && val_off + 8u + (j + 1) * 20u <= size; ++j) {
            const uint8_t* ve = base + val_off + 8u + j * 20u;
            const uint32_t alias_off = ReadU32(ve + 4);
            const uint32_t alias_len = ReadU32(ve + 8);
            const uint32_t host_off  = ReadU32(ve + 12);
            const uint32_t host_len  = ReadU32(ve + 16);
            if (host_off + host_len > size) continue;
            ApiSetHostEntry he;
            if (alias_len > 0 && alias_off + alias_len <= size) {
                he.alias_module = ToLower(Utf16ToAscii(base + alias_off, alias_len));
            }
            he.host_dll = Utf16ToAscii(base + host_off, host_len);
            hosts.push_back(std::move(he));
        }
        if (!hosts.empty()) {
            const auto dash = key.rfind('-');
            if (dash != std::string::npos) {
                const std::string base_prefix = key.substr(0, dash);
                if (entries_.find(base_prefix) == entries_.end()) {
                    entries_[base_prefix] = hosts;
                }
            }
            entries_[std::move(key)] = std::move(hosts);
        }
    }
    return true;
}

bool ApiSetResolver::ParseV6(const uint8_t* base, size_t size, std::string* error_out) {
    if (size < 28) {
        if (error_out) *error_out = "ApiSet v6 header truncated";
        return false;
    }
    const uint32_t count = ReadU32(base + 12);
    const uint32_t entry_off = ReadU32(base + 16);

    for (uint32_t i = 0; i < count; ++i) {
        const size_t epos = static_cast<size_t>(entry_off) + static_cast<size_t>(i) * 24u;
        if (epos + 24 > size) break;
        const uint8_t* ent = base + epos;
        const uint32_t name_off = ReadU32(ent + 4);
        const uint32_t name_len = ReadU32(ent + 8);
        const uint32_t val_off  = ReadU32(ent + 16);
        const uint32_t val_cnt  = ReadU32(ent + 20);
        if (name_off + name_len > size) continue;

        std::string key = StripDllSuffix(Utf16ToAscii(base + name_off, name_len));
        std::vector<ApiSetHostEntry> hosts;
        for (uint32_t j = 0; j < val_cnt; ++j) {
            const size_t vpos = static_cast<size_t>(val_off) + static_cast<size_t>(j) * 20u;
            if (vpos + 20 > size) break;
            const uint8_t* ve = base + vpos;
            const uint32_t alias_off = ReadU32(ve + 4);
            const uint32_t alias_len = ReadU32(ve + 8);
            const uint32_t host_off  = ReadU32(ve + 12);
            const uint32_t host_len  = ReadU32(ve + 16);
            if (host_off + host_len > size) continue;

            ApiSetHostEntry he;
            if (alias_len > 0 && alias_off + alias_len <= size) {
                he.alias_module = ToLower(Utf16ToAscii(base + alias_off, alias_len));
            }
            he.host_dll = Utf16ToAscii(base + host_off, host_len);
            hosts.push_back(std::move(he));
        }
        if (!hosts.empty()) {
            const auto dash = key.rfind('-');
            if (dash != std::string::npos) {
                const std::string base_prefix = key.substr(0, dash);
                if (entries_.find(base_prefix) == entries_.end()) {
                    entries_[base_prefix] = hosts;
                }
            }
            entries_[std::move(key)] = std::move(hosts);
        }
    }
    return true;
}

bool ApiSetResolver::LoadFromPeBuffer(const uint8_t* data, size_t size, std::string* error_out) {
    entries_.clear();
    raw_section_.clear();
    version_ = 0;

    if (!data || size < sizeof(ImageDosHeader)) {
        if (error_out) *error_out = "ApiSetSchema buffer too small";
        return false;
    }
    ImageDosHeader dos{};
    std::memcpy(&dos, data, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE ||
        static_cast<size_t>(dos.e_lfanew) + sizeof(ImageNtHeaders32) > size) {
        if (error_out) *error_out = "Invalid ApiSetSchema PE headers";
        return false;
    }
    ImageNtHeaders32 nt{};
    std::memcpy(&nt, data + dos.e_lfanew, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE) {
        if (error_out) *error_out = "Invalid ApiSetSchema PE signature";
        return false;
    }

    const size_t sec_off = static_cast<size_t>(dos.e_lfanew) + 4u +
                           sizeof(ImageFileHeader) + nt.FileHeader.SizeOfOptionalHeader;
    const uint16_t num_secs = nt.FileHeader.NumberOfSections;
    if (sec_off + num_secs * sizeof(ImageSectionHeader) > size) {
        if (error_out) *error_out = "ApiSetSchema section table out of bounds";
        return false;
    }

    const uint8_t* apiset_ptr = nullptr;
    size_t apiset_size = 0;
    for (uint16_t i = 0; i < num_secs; ++i) {
        ImageSectionHeader sec{};
        std::memcpy(&sec, data + sec_off + i * sizeof(ImageSectionHeader), sizeof(sec));
        if (std::strncmp(sec.Name, ".apiset", 7) == 0) {
            const size_t copy_sz = std::min<size_t>(
                std::max(sec.VirtualSize, sec.SizeOfRawData),
                size > sec.PointerToRawData ? size - sec.PointerToRawData : 0);
            if (copy_sz >= 8) {
                raw_section_.assign(data + sec.PointerToRawData, data + sec.PointerToRawData + copy_sz);
                apiset_ptr = raw_section_.data();
                apiset_size = raw_section_.size();
            }
            break;
        }
    }
    if (!apiset_ptr) {
        if (error_out) *error_out = "ApiSetSchema.dll missing .apiset section";
        return false;
    }

    version_ = ReadU32(apiset_ptr);
    bool ok = false;
    switch (version_) {
        case 2: ok = ParseV2(apiset_ptr, apiset_size, error_out); break;
        case 4: ok = ParseV4(apiset_ptr, apiset_size, error_out); break;
        case 6: ok = ParseV6(apiset_ptr, apiset_size, error_out); break;
        default:
            if (error_out) {
                *error_out = "Unsupported ApiSetSchema version: " + std::to_string(version_);
            }
            return false;
    }

    if (ok) {
        std::ostringstream oss;
        oss << "Loaded ApiSetSchema v" << version_ << " (" << entries_.size()
            << " contracts, " << raw_section_.size() << " bytes)";
        Logger::Instance().Log(LogTag::LOADER, oss.str());
    }
    return ok;
}

bool ApiSetResolver::LoadFromFile(const std::string& path, std::string* error_out) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        if (error_out) *error_out = "Failed to open ApiSetSchema: " + path;
        return false;
    }
    const auto sz = file.tellg();
    if (sz <= 0) {
        if (error_out) *error_out = "Empty ApiSetSchema file: " + path;
        return false;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(buf.data()), sz);
    return LoadFromPeBuffer(buf.data(), buf.size(), error_out);
}

std::string ApiSetResolver::Resolve(const std::string& api_set_name,
                                    const std::string& caller_module_name) const {
    if (!IsLoaded() || api_set_name.empty()) {
        return {};
    }
    const std::string key = StripDllSuffix(api_set_name);
    auto it = entries_.find(key);
    if (it == entries_.end() || it->second.empty()) {
        // Windows 10 ApiSet v6 keys omit the trailing patch revision (e.g. "-l1-1" matches "-l1-1-2")
        const auto dash = key.rfind('-');
        if (dash != std::string::npos) {
            it = entries_.find(key.substr(0, dash));
        }
    }
    if (it == entries_.end() || it->second.empty()) {
        return {};
    }
    const std::string caller_lc = ToLower(caller_module_name);
    if (!caller_lc.empty()) {
        for (const auto& he : it->second) {
            if (!he.alias_module.empty() && he.alias_module == caller_lc) {
                return he.host_dll;
            }
        }
    }
    // Default host entry (empty alias)
    for (const auto& he : it->second) {
        if (he.alias_module.empty()) {
            return he.host_dll;
        }
    }
    return it->second.front().host_dll;
}

} // namespace ffubox::nt32
