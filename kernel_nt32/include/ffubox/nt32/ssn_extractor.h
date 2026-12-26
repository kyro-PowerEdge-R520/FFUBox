#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ffubox::nt32 {

struct SsnEntry {
    uint32_t ssn = 0;
    std::string name;
    uint32_t export_rva = 0;
};

struct SsnTable {
    std::string module_name;
    std::vector<SsnEntry> entries;
    std::unordered_map<uint32_t, std::string> ssn_to_name;
    std::unordered_map<std::string, uint32_t> name_to_ssn;

    void Add(uint32_t ssn, const std::string& name, uint32_t rva);
    std::string LookupName(uint32_t ssn) const;
    std::optional<uint32_t> LookupSsn(const std::string& name) const;
    std::string ToJson() const;
};

// Dynamically extracts NT/Win32k syscall numbers from an unmodified ARMNT ntdll.dll or win32u.dll
// by disassembling exported Nt*/Zw* stubs (MOVW R12, #imm16 / MOV.W R12, #imm followed by SVC #1).
bool ExtractSsnTableFromBuffer(const uint8_t* data,
                               size_t size,
                               const std::string& module_name,
                               SsnTable& out_table,
                               std::string* error_out = nullptr);

bool ExtractSsnTableFromFile(const std::string& path,
                             SsnTable& out_table,
                             std::string* error_out = nullptr);

std::string CombinedSsnTablesToJson(const SsnTable& ntdll, const SsnTable& win32u);

} // namespace ffubox::nt32
