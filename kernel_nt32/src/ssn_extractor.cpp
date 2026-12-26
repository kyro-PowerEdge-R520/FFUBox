#include "ffubox/nt32/ssn_extractor.h"
#include "ffubox/nt32/pe_armnt.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace ffubox::nt32 {

namespace {

uint32_t RvaToFileOffset(uint32_t rva,
                         const ImageSectionHeader* sections,
                         uint16_t num_sections,
                         uint32_t size_of_headers,
                         size_t file_size) {
    if (rva < size_of_headers) {
        return rva < file_size ? rva : UINT32_MAX;
    }
    for (uint16_t i = 0; i < num_sections; ++i) {
        const uint32_t sec_va = sections[i].VirtualAddress;
        const uint32_t sec_span = std::max(sections[i].VirtualSize, sections[i].SizeOfRawData);
        if (rva >= sec_va && rva < sec_va + sec_span) {
            const uint32_t delta = rva - sec_va;
            if (delta < sections[i].SizeOfRawData) {
                const uint32_t off = sections[i].PointerToRawData + delta;
                return off < file_size ? off : UINT32_MAX;
            }
        }
    }
    return UINT32_MAX;
}

std::string ReadAsciiAt(const uint8_t* data, size_t size, uint32_t offset) {
    if (offset == UINT32_MAX || offset >= size) {
        return {};
    }
    std::string out;
    for (size_t i = offset; i < size && data[i] != '\0' && out.size() < 256; ++i) {
        out.push_back(static_cast<char>(data[i]));
    }
    return out;
}

// Decodes Thumb-2 modified immediate (ThumbExpandImm) for MOV.W Rd, #imm
bool DecodeThumbExpandImm(uint32_t i, uint32_t imm3, uint32_t imm8, uint32_t& out) {
    const uint32_t imm12 = (i << 11) | (imm3 << 8) | imm8;
    const uint32_t top = (imm12 >> 10) & 0x3u;
    if (top == 0) {
        const uint32_t mode = (imm12 >> 8) & 0x3u;
        const uint32_t b = imm8;
        switch (mode) {
            case 0: out = b; return true;
            case 1: out = (b << 16) | b; return true;
            case 2: out = (b << 24) | (b << 8); return true;
            case 3: out = (b << 24) | (b << 16) | (b << 8) | b; return true;
        }
    }
    const uint32_t unrotated = 0x80u | (imm8 & 0x7Fu);
    const uint32_t rot = (imm12 >> 7) & 0x1Fu;
    out = (unrotated >> rot) | (unrotated << (32 - rot));
    return true;
}

// Disassembles an exported ARMNT syscall stub and extracts the SSN loaded into R12
// followed by SVC #1 (0xDF01). Handles:
//   - MOVW R12, #imm16 ; SVC #1 ; BX LR
//   - MOV.W R12, #imm  ; SVC #1 ; BX LR
//   - MOVS R<0..7>, #imm8 ; MOV R12, R<0..7> ; SVC #1
bool ParseArmntSyscallStub(const uint8_t* code, size_t avail, uint32_t& out_ssn) {
    bool found_r12 = false;
    uint32_t candidate_ssn = 0;
    bool reg_valid[8]{};
    uint32_t reg_imm[8]{};
    size_t pos = 0;

    // Inspect up to 24 bytes to tolerate alignment NOPs or multi-instruction idioms
    while (pos + 2 <= avail && pos < 24) {
        uint16_t hw1 = 0;
        std::memcpy(&hw1, code + pos, 2);

        // SVC #1 (0xDF01)
        if (hw1 == 0xDF01u) {
            if (found_r12) {
                out_ssn = candidate_ssn;
                return true;
            }
            return false;
        }

        // Thumb-32 instruction?
        const uint16_t top = hw1 >> 11;
        if ((top == 0b11101 || top == 0b11110 || top == 0b11111) && pos + 4 <= avail) {
            uint16_t hw2 = 0;
            std::memcpy(&hw2, code + pos + 2, 2);

            // MOVW R12, #imm16: 11110 i 100100 imm4 | 0 imm3 1100 imm8
            if ((hw1 & 0xFBF0u) == 0xF240u && (hw2 & 0x8F00u) == 0x0C00u) {
                const uint32_t i    = (hw1 >> 10) & 1u;
                const uint32_t imm4 = hw1 & 0xFu;
                const uint32_t imm3 = (hw2 >> 12) & 0x7u;
                const uint32_t imm8 = hw2 & 0xFFu;
                candidate_ssn = (imm4 << 12) | (i << 11) | (imm3 << 8) | imm8;
                found_r12 = true;
                pos += 4;
                continue;
            }
            // MOV.W R12, #imm: 11110 i 00010 S 1111 | 0 imm3 1100 imm8
            if ((hw1 & 0xFBEFu) == 0xF04Fu && (hw2 & 0x8F00u) == 0x0C00u) {
                const uint32_t i    = (hw1 >> 10) & 1u;
                const uint32_t imm3 = (hw2 >> 12) & 0x7u;
                const uint32_t imm8 = hw2 & 0xFFu;
                DecodeThumbExpandImm(i, imm3, imm8, candidate_ssn);
                found_r12 = true;
                pos += 4;
                continue;
            }
            // MOV.W R<0..7>, #imm
            if ((hw1 & 0xFBEFu) == 0xF04Fu && ((hw2 >> 8) & 0x0Fu) < 8 && (hw2 & 0x8000u) == 0) {
                const uint32_t rd   = (hw2 >> 8) & 0x7u;
                const uint32_t i    = (hw1 >> 10) & 1u;
                const uint32_t imm3 = (hw2 >> 12) & 0x7u;
                const uint32_t imm8 = hw2 & 0xFFu;
                DecodeThumbExpandImm(i, imm3, imm8, reg_imm[rd]);
                reg_valid[rd] = true;
                pos += 4;
                continue;
            }
            pos += 4;
            continue;
        }

        // Thumb-16 MOVS Rd, #imm8: 0010 0 Rd imm8
        if ((hw1 & 0xF800u) == 0x2000u) {
            const uint32_t rd = (hw1 >> 8) & 0x7u;
            reg_imm[rd] = hw1 & 0xFFu;
            reg_valid[rd] = true;
            pos += 2;
            continue;
        }
        // Thumb-16 MOV R12, Rm: 0100 0110 1 Rm 100
        if ((hw1 & 0xFF87u) == 0x4684u) {
            const uint32_t rm = (hw1 >> 3) & 0xFu;
            if (rm < 8 && reg_valid[rm]) {
                candidate_ssn = reg_imm[rm];
                found_r12 = true;
            }
            pos += 2;
            continue;
        }

        // Stop at BX LR (0x4770)
        if (hw1 == 0x4770u) {
            break;
        }
        pos += 2;
    }
    return false;
}

} // namespace

void SsnTable::Add(uint32_t ssn, const std::string& name, uint32_t rva) {
    // Prefer Nt* over Zw* when populating ssn_to_name (both alias the same SSN)
    const bool is_nt = name.rfind("Nt", 0) == 0;
    auto it = ssn_to_name.find(ssn);
    if (it == ssn_to_name.end() || (is_nt && it->second.rfind("Zw", 0) == 0)) {
        ssn_to_name[ssn] = name;
    }
    name_to_ssn[name] = ssn;
    entries.push_back(SsnEntry{ssn, name, rva});
}

std::string SsnTable::LookupName(uint32_t ssn) const {
    auto it = ssn_to_name.find(ssn);
    return it != ssn_to_name.end() ? it->second : std::string();
}

std::optional<uint32_t> SsnTable::LookupSsn(const std::string& name) const {
    auto it = name_to_ssn.find(name);
    if (it == name_to_ssn.end()) return std::nullopt;
    return it->second;
}

std::string SsnTable::ToJson() const {
    std::ostringstream oss;
    oss << "{\n  \"module\": \"" << module_name << "\",\n  \"count\": " << ssn_to_name.size()
        << ",\n  \"syscalls\": [\n";
    std::vector<std::pair<uint32_t, std::string>> sorted(ssn_to_name.begin(), ssn_to_name.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t i = 0; i < sorted.size(); ++i) {
        oss << "    { \"ssn\": \"0x" << std::uppercase << std::hex << std::setw(4) << std::setfill('0')
            << sorted[i].first << "\", \"name\": \"" << sorted[i].second << "\" }"
            << (i + 1 < sorted.size() ? "," : "") << "\n";
    }
    oss << "  ]\n}\n";
    return oss.str();
}

bool ExtractSsnTableFromBuffer(const uint8_t* data,
                               size_t size,
                               const std::string& module_name,
                               SsnTable& out_table,
                               std::string* error_out) {
    if (!data || size < sizeof(ImageDosHeader)) {
        if (error_out) *error_out = "Buffer too small for DOS header";
        return false;
    }

    ImageDosHeader dos{};
    std::memcpy(&dos, data, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE) {
        if (error_out) *error_out = "Invalid MZ signature";
        return false;
    }
    if (static_cast<size_t>(dos.e_lfanew) + sizeof(ImageNtHeaders32) > size) {
        if (error_out) *error_out = "PE header out of bounds";
        return false;
    }

    ImageNtHeaders32 nt{};
    std::memcpy(&nt, data + dos.e_lfanew, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE) {
        if (error_out) *error_out = "Invalid PE signature";
        return false;
    }
    if (nt.FileHeader.Machine != IMAGE_FILE_MACHINE_ARMNT) {
        if (error_out) *error_out = "PE is not IMAGE_FILE_MACHINE_ARMNT (0x01C4)";
        return false;
    }
    if (nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        if (error_out) *error_out = "PE is not PE32 optional header";
        return false;
    }

    const size_t sec_offset = static_cast<size_t>(dos.e_lfanew) + 4u +
                              sizeof(ImageFileHeader) + nt.FileHeader.SizeOfOptionalHeader;
    const uint16_t num_sections = nt.FileHeader.NumberOfSections;
    if (sec_offset + num_sections * sizeof(ImageSectionHeader) > size) {
        if (error_out) *error_out = "Section table out of bounds";
        return false;
    }
    std::vector<ImageSectionHeader> sections(num_sections);
    std::memcpy(sections.data(), data + sec_offset, num_sections * sizeof(ImageSectionHeader));

    const auto& exp_dir_meta = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (exp_dir_meta.VirtualAddress == 0 || exp_dir_meta.Size < sizeof(ImageExportDirectory)) {
        if (error_out) *error_out = "Missing Export Directory";
        return false;
    }

    const uint32_t exp_off = RvaToFileOffset(exp_dir_meta.VirtualAddress, sections.data(),
                                             num_sections, nt.OptionalHeader.SizeOfHeaders, size);
    if (exp_off == UINT32_MAX || exp_off + sizeof(ImageExportDirectory) > size) {
        if (error_out) *error_out = "Export Directory offset out of bounds";
        return false;
    }

    ImageExportDirectory exp{};
    std::memcpy(&exp, data + exp_off, sizeof(exp));

    const uint32_t names_off = RvaToFileOffset(exp.AddressOfNames, sections.data(),
                                               num_sections, nt.OptionalHeader.SizeOfHeaders, size);
    const uint32_t ords_off  = RvaToFileOffset(exp.AddressOfNameOrdinals, sections.data(),
                                               num_sections, nt.OptionalHeader.SizeOfHeaders, size);
    const uint32_t funcs_off = RvaToFileOffset(exp.AddressOfFunctions, sections.data(),
                                               num_sections, nt.OptionalHeader.SizeOfHeaders, size);
    if (names_off == UINT32_MAX || ords_off == UINT32_MAX || funcs_off == UINT32_MAX) {
        if (error_out) *error_out = "Invalid export sub-table RVAs";
        return false;
    }

    out_table = SsnTable{};
    out_table.module_name = module_name;

    for (uint32_t i = 0; i < exp.NumberOfNames; ++i) {
        if (names_off + (i + 1) * 4u > size || ords_off + (i + 1) * 2u > size) {
            break;
        }
        uint32_t name_rva = 0;
        uint16_t ord_idx = 0;
        std::memcpy(&name_rva, data + names_off + i * 4u, 4);
        std::memcpy(&ord_idx, data + ords_off + i * 2u, 2);
        if (ord_idx >= exp.NumberOfFunctions || funcs_off + (ord_idx + 1) * 4u > size) {
            continue;
        }

        const uint32_t name_off = RvaToFileOffset(name_rva, sections.data(), num_sections,
                                                  nt.OptionalHeader.SizeOfHeaders, size);
        const std::string name = ReadAsciiAt(data, size, name_off);
        if (name.rfind("Nt", 0) != 0 && name.rfind("Zw", 0) != 0) {
            continue;
        }

        uint32_t func_rva = 0;
        std::memcpy(&func_rva, data + funcs_off + ord_idx * 4u, 4);
        // Strip Thumb bit if present in export RVA
        func_rva &= ~1u;

        // Ignore forwarded exports
        if (func_rva >= exp_dir_meta.VirtualAddress &&
            func_rva < exp_dir_meta.VirtualAddress + exp_dir_meta.Size) {
            continue;
        }

        const uint32_t code_off = RvaToFileOffset(func_rva, sections.data(), num_sections,
                                                  nt.OptionalHeader.SizeOfHeaders, size);
        if (code_off == UINT32_MAX || code_off >= size) {
            continue;
        }
        uint32_t ssn = 0;
        if (ParseArmntSyscallStub(data + code_off, size - code_off, ssn)) {
            out_table.Add(ssn, name, func_rva);
        }
    }

    return true;
}

bool ExtractSsnTableFromFile(const std::string& path,
                             SsnTable& out_table,
                             std::string* error_out) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        if (error_out) *error_out = "Failed to open file: " + path;
        return false;
    }
    const auto sz = file.tellg();
    if (sz <= 0) {
        if (error_out) *error_out = "Empty file: " + path;
        return false;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(buf.data()), sz);
    const auto slash = path.find_last_of("/\\");
    const std::string mod_name = (slash != std::string::npos) ? path.substr(slash + 1) : path;
    return ExtractSsnTableFromBuffer(buf.data(), buf.size(), mod_name, out_table, error_out);
}

std::string CombinedSsnTablesToJson(const SsnTable& ntdll, const SsnTable& win32u) {
    std::ostringstream oss;
    oss << "{\n"
        << "  \"ntdll\": " << ntdll.ToJson() << ",\n"
        << "  \"win32u\": " << win32u.ToJson() << "\n"
        << "}\n";
    return oss.str();
}

} // namespace ffubox::nt32
