#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ffubox::nt32 {

struct ApiSetHostEntry {
    std::string alias_module; // Empty = default host; non-empty = per-caller override
    std::string host_dll;     // Target DLL name (e.g. "ntdll.dll", "kernelbase.dll")
};

// Parses Windows ApiSetSchema.dll (.apiset section) supporting v2, v4, and v6.
// W10M 10.0.10586 uses v6 (639 entries).
class ApiSetResolver {
public:
    ApiSetResolver() = default;

    bool LoadFromPeBuffer(const uint8_t* data, size_t size, std::string* error_out = nullptr);
    bool LoadFromFile(const std::string& path, std::string* error_out = nullptr);

    bool IsLoaded() const { return version_ != 0 && !entries_.empty(); }
    uint32_t Version() const { return version_; }
    size_t EntryCount() const { return entries_.size(); }

    // Raw .apiset section bytes to map into guest address space for PEB->ApiSetMap
    const std::vector<uint8_t>& RawSectionBytes() const { return raw_section_; }

    // Resolves api-ms-* / ext-ms-* DLL name to host DLL (empty if not an ApiSet contract).
    std::string Resolve(const std::string& api_set_name,
                        const std::string& caller_module_name = "") const;

    static bool IsApiSetName(const std::string& dll_name);

private:
    bool ParseV2(const uint8_t* base, size_t size, std::string* error_out);
    bool ParseV4(const uint8_t* base, size_t size, std::string* error_out);
    bool ParseV6(const uint8_t* base, size_t size, std::string* error_out);

    uint32_t version_ = 0;
    std::vector<uint8_t> raw_section_;
    // Key: lowercase contract name without ".dll" suffix (e.g. "api-ms-win-core-apiquery-l1-1-0")
    std::unordered_map<std::string, std::vector<ApiSetHostEntry>> entries_;
};

} // namespace ffubox::nt32
