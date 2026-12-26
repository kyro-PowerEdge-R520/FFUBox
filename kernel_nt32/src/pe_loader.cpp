#include "ffubox/nt32/pe_loader.h"
#include "ffubox/cpu_backend.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/pe_armnt.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace ffubox::nt32 {

namespace {

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string EnsureDllExt(std::string name) {
    const std::string lc = ToLower(name);
    if (lc.size() < 4 || lc.compare(lc.size() - 4, 4, ".dll") != 0) {
        if (lc.find('.') == std::string::npos) {
            name += ".dll";
        }
    }
    return name;
}

uint32_t ExtractMovwImm(uint16_t hw1, uint16_t hw2) {
    const uint32_t imm4 = hw1 & 0xFu;
    const uint32_t i    = (hw1 >> 10) & 1u;
    const uint32_t imm3 = (hw2 >> 12) & 0x7u;
    const uint32_t imm8 = hw2 & 0xFFu;
    return (imm4 << 12) | (i << 11) | (imm3 << 8) | imm8;
}

void PatchMovwImm(uint16_t& hw1, uint16_t& hw2, uint16_t imm16) {
    const uint32_t rd = (hw2 >> 8) & 0xFu;
    thumb2::EncodeMovw(rd, imm16, hw1, hw2);
}

void PatchMovtImm(uint16_t& hw1, uint16_t& hw2, uint16_t imm16) {
    const uint32_t rd = (hw2 >> 8) & 0xFu;
    thumb2::EncodeMovt(rd, imm16, hw1, hw2);
}

PageFlags SectionCharsToPageFlags(uint32_t ch) {
    PageFlags flags = kPageNone;
    if (ch & IMAGE_SCN_MEM_READ)    flags = flags | kPageRead;
    if (ch & IMAGE_SCN_MEM_WRITE)   flags = flags | kPageWrite;
    if (ch & IMAGE_SCN_MEM_EXECUTE) flags = flags | kPageExec;
    if (flags == kPageNone)         flags = kPageRead;
    return flags;
}

} // namespace

PeLoader::PeLoader(GuestArena& arena, ThunkRegistry& thunks)
    : arena_(arena), thunks_(thunks) {}

bool PeLoader::SetRootfs(const std::string& rootfs_dir, const std::string& casefold_index_path) {
    rootfs_dir_ = rootfs_dir;
    casefold_map_.clear();
    if (!casefold_index_path.empty()) {
        std::ifstream f(casefold_index_path);
        if (!f.is_open()) {
            return false;
        }
        std::string line;
        while (std::getline(f, line)) {
            const auto tab = line.find('\t');
            if (tab == std::string::npos) continue;
            std::string key = line.substr(0, tab);
            std::string val = line.substr(tab + 1);
            if (!val.empty() && val.back() == '\r') val.pop_back();
            casefold_map_[std::move(key)] = std::move(val);
        }
    }
    return true;
}

std::string PeLoader::MapApiSet(const std::string& dll_name, const std::string& caller_name) const {
    if (apiset_ && ApiSetResolver::IsApiSetName(dll_name)) {
        const std::string mapped = apiset_->Resolve(dll_name, caller_name);
        if (!mapped.empty()) {
            return mapped;
        }
    }
    return dll_name;
}

std::string PeLoader::ResolveRelativePath(const std::string& rel_path) const {
    if (rootfs_dir_.empty() || rel_path.empty()) return {};
    std::string norm = rel_path;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    while (!norm.empty() && norm.front() == '/') norm.erase(norm.begin());
    while (!norm.empty() && norm.back() == '/') norm.pop_back();
    std::error_code ec;
    if (norm.empty()) {
        return std::filesystem::exists(rootfs_dir_, ec) ? rootfs_dir_ : std::string{};
    }

    // Fast path 1: casefold_index.txt lookup
    auto it = casefold_map_.find(ToLower(norm));
    if (it != casefold_map_.end()) {
        const auto p = std::filesystem::path(rootfs_dir_) / it->second;
        if (std::filesystem::exists(p, ec)) {
            return p.string();
        }
    }

    // Fast path 2: direct match
    const auto direct = std::filesystem::path(rootfs_dir_) / norm;
    if (std::filesystem::exists(direct, ec)) {
        return direct.string();
    }

    // Fallback 3: component-by-component case-insensitive directory walk
    std::filesystem::path cur = rootfs_dir_;
    size_t pos = 0;
    while (pos < norm.size()) {
        const size_t slash = norm.find('/', pos);
        const std::string comp = (slash == std::string::npos)
                                     ? norm.substr(pos)
                                     : norm.substr(pos, slash - pos);
        pos = (slash == std::string::npos) ? norm.size() : slash + 1;
        if (comp.empty()) continue;

        const auto next_direct = cur / comp;
        if (std::filesystem::exists(next_direct, ec)) {
            cur = next_direct;
            continue;
        }
        const std::string comp_lc = ToLower(comp);
        bool matched = false;
        for (const auto& entry : std::filesystem::directory_iterator(cur, ec)) {
            if (ec) break;
            if (ToLower(entry.path().filename().string()) == comp_lc) {
                cur = entry.path();
                matched = true;
                break;
            }
        }
        if (!matched) {
            return {};
        }
    }
    return cur.string();
}

std::string PeLoader::ResolveRootfsPath(const std::string& dll_name) const {
    if (rootfs_dir_.empty()) return {};
    const std::string lc_name = ToLower(EnsureDllExt(dll_name));
    const std::string sys32_key = "windows/system32/" + lc_name;
    auto it = casefold_map_.find(sys32_key);
    if (it != casefold_map_.end()) {
        return (std::filesystem::path(rootfs_dir_) / it->second).string();
    }
    // Direct fallback
    const auto direct = std::filesystem::path(rootfs_dir_) / "Windows" / "System32" / EnsureDllExt(dll_name);
    if (std::filesystem::exists(direct)) {
        return direct.string();
    }
    return {};
}

bool PeLoader::LoadDependencyByName(const std::string& dll_name,
                                    const std::string& caller_name,
                                    LoadedModule& out_mod,
                                    std::string* error_out) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::string mapped = MapApiSet(dll_name, caller_name);
    const std::string lc_key = ToLower(EnsureDllExt(mapped));

    if (const LoadedModule* existing = FindModule(mapped)) {
        out_mod = *existing;
        return true;
    }
    if (loading_in_progress_.count(lc_key) != 0) {
        // Circular dependency already mapped; callers resolve later/directly
        return false;
    }
    const std::string path = ResolveRootfsPath(mapped);
    if (path.empty()) {
        if (error_out) *error_out = "Dependency not found in rootfs: " + mapped;
        return false;
    }
    return LoadImageFromFile(path, out_mod, error_out);
}

bool PeLoader::LoadImageFromBuffer(const uint8_t* data,
                                   size_t size,
                                   const std::string& module_name,
                                   LoadedModule& out_mod,
                                   std::string* error_out) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!data || size < sizeof(ImageDosHeader)) {
        if (error_out) *error_out = "PE buffer too small";
        return false;
    }

    ImageDosHeader dos{};
    std::memcpy(&dos, data, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE) {
        if (error_out) *error_out = "Invalid MZ header";
        return false;
    }
    if (static_cast<size_t>(dos.e_lfanew) + sizeof(ImageNtHeaders32) > size) {
        if (error_out) *error_out = "NT header out of bounds";
        return false;
    }

    ImageNtHeaders32 nt{};
    std::memcpy(&nt, data + dos.e_lfanew, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.FileHeader.Machine != IMAGE_FILE_MACHINE_ARMNT ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        if (error_out) *error_out = "Unsupported PE image (expected PE32 ARMNT 0x01C4)";
        return false;
    }

    const size_t sec_off = static_cast<size_t>(dos.e_lfanew) + 4u +
                           sizeof(ImageFileHeader) + nt.FileHeader.SizeOfOptionalHeader;
    const uint16_t num_sections = nt.FileHeader.NumberOfSections;
    if (sec_off + num_sections * sizeof(ImageSectionHeader) > size) {
        if (error_out) *error_out = "Section table out of bounds";
        return false;
    }
    std::vector<ImageSectionHeader> sections(num_sections);
    std::memcpy(sections.data(), data + sec_off, num_sections * sizeof(ImageSectionHeader));

    // Reserve at preferred ImageBase (or let GuestArena choose a 64KB-aligned base)
    GuestAddr target_base = nt.OptionalHeader.ImageBase;
    if (target_base == 0 || (arena_.GetPageFlags(target_base) & kPageReserved) != 0) {
        target_base = 0;
    }
    if (arena_.Reserve(target_base, nt.OptionalHeader.SizeOfImage) != STATUS_SUCCESS) {
        if (error_out) *error_out = "Failed to reserve guest memory for PE image";
        return false;
    }

    // Commit & copy PE headers (read-only)
    const uint32_t hdr_size = std::min<uint32_t>(nt.OptionalHeader.SizeOfHeaders, static_cast<uint32_t>(size));
    arena_.Commit(target_base, std::max<uint32_t>(hdr_size, kGuestPageSize), kPageRead);
    arena_.WriteDirect(target_base, data, hdr_size);

    // Map each section at 4KB granularity with exact guest R/W/X flags
    for (const auto& sec : sections) {
        const uint32_t map_size = std::max(sec.VirtualSize, sec.SizeOfRawData);
        if (map_size == 0) {
            continue;
        }
        const GuestAddr sec_va = target_base + sec.VirtualAddress;
        const PageFlags flags = SectionCharsToPageFlags(sec.Characteristics);
        if (arena_.Commit(sec_va, map_size, flags) != STATUS_SUCCESS) {
            if (error_out) *error_out = "Failed to commit section memory";
            return false;
        }
        if (sec.SizeOfRawData > 0 && static_cast<size_t>(sec.PointerToRawData) + sec.SizeOfRawData <= size) {
            arena_.WriteDirect(sec_va, data + sec.PointerToRawData, sec.SizeOfRawData);
        }
    }

    LoadedModule mod;
    mod.name = module_name;
    mod.base = target_base;
    mod.size = nt.OptionalHeader.SizeOfImage;
    mod.entry_point = (nt.OptionalHeader.AddressOfEntryPoint != 0)
                          ? (target_base + nt.OptionalHeader.AddressOfEntryPoint) | 1u
                          : 0;

    // Apply base relocations if relocated
    const int64_t delta = static_cast<int64_t>(target_base) -
                          static_cast<int64_t>(nt.OptionalHeader.ImageBase);
    if (delta != 0) {
        ApplyRelocations(mod, delta);
    }

    // Index exports & forwarders BEFORE resolving imports (enables circular/self-imports!)
    const auto& exp_dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (exp_dir.VirtualAddress != 0 && exp_dir.Size >= sizeof(ImageExportDirectory)) {
        IndexExports(mod, exp_dir.VirtualAddress, exp_dir.Size);
    }

    // Index TLS callbacks
    const auto& tls_dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (tls_dir.VirtualAddress != 0 && tls_dir.Size >= 24) {
        IndexTlsCallbacks(mod, tls_dir.VirtualAddress, tls_dir.Size);
    }

    const std::string lc_mod = ToLower(EnsureDllExt(mod.name));
    loading_in_progress_.insert(lc_mod);
    modules_.push_back(mod);

    // Resolve imports against loaded modules, ApiSetSchema, recursive deps, or HLE thunks
    const auto& imp_dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp_dir.VirtualAddress != 0 && imp_dir.Size >= sizeof(ImageImportDescriptor)) {
        if (!ResolveImports(mod, imp_dir.VirtualAddress, imp_dir.Size, error_out)) {
            loading_in_progress_.erase(lc_mod);
            return false;
        }
    }

    loading_in_progress_.erase(lc_mod);

    std::ostringstream oss;
    oss << "Loaded ARMNT module " << mod.name
        << " base=0x" << std::hex << mod.base
        << " size=0x" << mod.size
        << " entry=0x" << mod.entry_point
        << " exports=" << std::dec << mod.exports.size()
        << " fwd=" << mod.forwarders.size()
        << " tls=" << mod.tls_callbacks.size();
    Logger::Instance().Log(LogTag::LOADER, oss.str());

    out_mod = mod;
    return true;
}

bool PeLoader::LoadImageFromFile(const std::string& path,
                                 LoadedModule& out_mod,
                                 std::string* error_out) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        if (error_out) *error_out = "Cannot open PE file: " + path;
        return false;
    }
    const auto sz = file.tellg();
    if (sz <= 0) {
        if (error_out) *error_out = "Empty PE file: " + path;
        return false;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(buf.data()), sz);
    const auto slash = path.find_last_of("/\\");
    const std::string name = (slash != std::string::npos) ? path.substr(slash + 1) : path;
    return LoadImageFromBuffer(buf.data(), buf.size(), name, out_mod, error_out);
}

bool PeLoader::ApplyRelocations(const LoadedModule& mod, int64_t delta) {
    ImageDosHeader dos{};
    arena_.Read(mod.base, &dos, sizeof(dos));
    ImageNtHeaders32 nt{};
    arena_.Read(mod.base + dos.e_lfanew, &nt, sizeof(nt));

    const auto& reloc_dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    if (reloc_dir.VirtualAddress == 0 || reloc_dir.Size == 0) {
        return true;
    }

    uint32_t offset = 0;
    while (offset + sizeof(ImageBaseRelocation) <= reloc_dir.Size) {
        ImageBaseRelocation blk{};
        arena_.Read(mod.base + reloc_dir.VirtualAddress + offset, &blk, sizeof(blk));
        if (blk.SizeOfBlock < sizeof(ImageBaseRelocation)) {
            break;
        }
        const uint32_t count = (blk.SizeOfBlock - sizeof(ImageBaseRelocation)) / 2u;
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t entry = 0;
            arena_.Read(mod.base + reloc_dir.VirtualAddress + offset + sizeof(blk) + i * 2u, &entry, 2);
            const uint16_t type = entry >> 12;
            const uint16_t off  = entry & 0x0FFFu;
            const GuestAddr patch_va = mod.base + blk.VirtualAddress + off;
            if (type == IMAGE_REL_BASED_ABSOLUTE) {
                continue;
            } else if (type == IMAGE_REL_BASED_HIGHLOW) {
                uint32_t val = 0;
                arena_.Read(patch_va, &val, 4);
                val = static_cast<uint32_t>(static_cast<int64_t>(val) + delta);
                arena_.WriteDirect(patch_va, &val, 4);
            } else if (type == IMAGE_REL_BASED_ARM_MOV32T) {
                uint16_t ins[4]{};
                arena_.Read(patch_va, ins, sizeof(ins));
                const uint32_t lo = ExtractMovwImm(ins[0], ins[1]);
                const uint32_t hi = ExtractMovwImm(ins[2], ins[3]);
                const uint32_t combined = static_cast<uint32_t>(
                    static_cast<int64_t>((hi << 16) | lo) + delta);
                PatchMovwImm(ins[0], ins[1], static_cast<uint16_t>(combined & 0xFFFFu));
                PatchMovtImm(ins[2], ins[3], static_cast<uint16_t>(combined >> 16));
                arena_.WriteDirect(patch_va, ins, sizeof(ins));
            }
        }
        offset += blk.SizeOfBlock;
    }
    return true;
}

void PeLoader::IndexExports(LoadedModule& mod, uint32_t export_rva, uint32_t export_size) {
    ImageExportDirectory exp{};
    arena_.Read(mod.base + export_rva, &exp, sizeof(exp));
    mod.export_base = exp.Base;

    // Index all functions by ordinal first
    for (uint32_t ord_idx = 0; ord_idx < exp.NumberOfFunctions; ++ord_idx) {
        uint32_t func_rva = 0;
        arena_.Read(mod.base + exp.AddressOfFunctions + ord_idx * 4u, &func_rva, 4);
        if (func_rva == 0) continue;
        if (func_rva >= export_rva && func_rva < export_rva + export_size) continue;
        mod.ordinal_exports[exp.Base + ord_idx] = (mod.base + func_rva) | 1u;
    }

    for (uint32_t i = 0; i < exp.NumberOfNames; ++i) {
        uint32_t name_rva = 0;
        uint16_t ord_idx = 0;
        arena_.Read(mod.base + exp.AddressOfNames + i * 4u, &name_rva, 4);
        arena_.Read(mod.base + exp.AddressOfNameOrdinals + i * 2u, &ord_idx, 2);
        if (ord_idx >= exp.NumberOfFunctions) {
            continue;
        }
        uint32_t func_rva = 0;
        arena_.Read(mod.base + exp.AddressOfFunctions + ord_idx * 4u, &func_rva, 4);
        const std::string sym = arena_.ReadCString(mod.base + name_rva);
        if (sym.empty()) continue;

        if (func_rva >= export_rva && func_rva < export_rva + export_size) {
            const std::string fwd = arena_.ReadCString(mod.base + func_rva);
            if (!fwd.empty()) {
                mod.forwarders[sym] = fwd;
            }
            continue;
        }
        mod.exports[sym] = (mod.base + func_rva) | 1u;
    }
}

void PeLoader::IndexTlsCallbacks(LoadedModule& mod, uint32_t tls_rva, uint32_t /*tls_size*/) {
    // IMAGE_TLS_DIRECTORY32: AddressOfCallBacks at offset +12
    GuestAddr callbacks_va = 0;
    if (arena_.Read(mod.base + tls_rva + 12, &callbacks_va, 4) != STATUS_SUCCESS || callbacks_va == 0) {
        return;
    }
    for (int i = 0; i < 64; ++i) {
        GuestAddr cb = 0;
        if (arena_.Read(callbacks_va + i * 4u, &cb, 4) != STATUS_SUCCESS || cb == 0) {
            break;
        }
        mod.tls_callbacks.push_back(cb);
    }
}

bool PeLoader::ResolveImports(const LoadedModule& mod,
                              uint32_t import_rva,
                              uint32_t /*import_size*/,
                              std::string* error_out) {
    GuestAddr desc_va = mod.base + import_rva;
    for (;;) {
        ImageImportDescriptor desc{};
        if (arena_.Read(desc_va, &desc, sizeof(desc)) != STATUS_SUCCESS) {
            break;
        }
        if (desc.Name == 0 && desc.FirstThunk == 0) {
            break;
        }
        const std::string raw_dll = arena_.ReadCString(mod.base + desc.Name);
        const std::string resolved_dll = MapApiSet(raw_dll, mod.name);

        // Ensure dependency is loaded if not thunked
        if (!thunks_.IsDllEnabled(resolved_dll) && !FindModule(resolved_dll)) {
            LoadedModule dep;
            std::string dep_err;
            if (!LoadDependencyByName(resolved_dll, mod.name, dep, &dep_err)) {
                Logger::Instance().Log(LogTag::LOADER,
                    "Warning: could not auto-load dependency " + raw_dll +
                    " (mapped=" + resolved_dll + ") for " + mod.name + ": " + dep_err);
            }
        }

        GuestAddr ilt_va = mod.base + (desc.OriginalFirstThunk ? desc.OriginalFirstThunk : desc.FirstThunk);
        GuestAddr iat_va = mod.base + desc.FirstThunk;

        for (;;) {
            uint32_t thunk = 0;
            if (arena_.Read(ilt_va, &thunk, 4) != STATUS_SUCCESS || thunk == 0) {
                break;
            }
            GuestAddr resolved = 0;
            std::string sym_label;

            if ((thunk & 0x80000000u) != 0) {
                const uint32_t ordinal = thunk & 0xFFFFu;
                sym_label = "#" + std::to_string(ordinal);
                resolved = ResolveExportByOrdinal(resolved_dll, ordinal);
            } else {
                const std::string sym = arena_.ReadCString(mod.base + thunk + 2u);
                sym_label = sym;
                // 1. Native ARM64 HLE Thunk Registry fast-path (Tier 3)
                if (thunks_.IsDllEnabled(raw_dll)) {
                    resolved = thunks_.GetOrCreateStub(raw_dll, sym);
                }
                if (resolved == 0 && thunks_.IsDllEnabled(resolved_dll)) {
                    resolved = thunks_.GetOrCreateStub(resolved_dll, sym);
                }
                // 2. Fallback to loaded guest module (following forwarders)
                if (resolved == 0) {
                    resolved = ResolveExport(resolved_dll, sym);
                }
            }

            if (resolved == 0) {
                Logger::Instance().Log(LogTag::LOADER,
                    "Unresolved import " + raw_dll + " (" + resolved_dll + ")!" + sym_label + " in " + mod.name);
                if (error_out) {
                    *error_out = "Unresolved import: " + raw_dll + "!" + sym_label;
                }
                return false;
            }
            arena_.WriteDirect(iat_va, &resolved, 4);
            ilt_va += 4;
            iat_va += 4;
        }
        desc_va += sizeof(ImageImportDescriptor);
    }
    return true;
}

std::string PeLoader::SymbolizeAddress(GuestAddr addr) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const GuestAddr clean = addr & ~1u;
    for (const auto& mod : modules_) {
        if (clean >= mod.base && clean < mod.base + mod.size) {
            std::ostringstream oss;
            oss << mod.name << "+0x" << std::hex << (clean - mod.base);
            return oss.str();
        }
    }
    std::ostringstream oss;
    oss << "0x" << std::hex << clean;
    return oss.str();
}

const LoadedModule* PeLoader::FindModule(const std::string& name) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::string needle = ToLower(EnsureDllExt(name));
    for (const auto& mod : modules_) {
        if (ToLower(EnsureDllExt(mod.name)) == needle) {
            return &mod;
        }
    }
    return nullptr;
}

bool PeLoader::FindModuleContaining(GuestAddr addr, GuestAddr& out_base, uint32_t& out_size) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    for (const auto& mod : modules_) {
        if (addr >= mod.base && addr < mod.base + mod.size) {
            out_base = mod.base;
            out_size = mod.size;
            return true;
        }
    }
    return false;
}

GuestAddr PeLoader::ResolveExport(const std::string& module_name,
                                  const std::string& symbol_name,
                                  int depth) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (depth > 8) return 0;
    const LoadedModule* mod = FindModule(module_name);
    if (!mod) {
        return 0;
    }
    auto it = mod->exports.find(symbol_name);
    if (it != mod->exports.end()) {
        return it->second;
    }
    auto fit = mod->forwarders.find(symbol_name);
    if (fit != mod->forwarders.end()) {
        const std::string& fwd = fit->second;
        const auto dot = fwd.rfind('.');
        if (dot != std::string::npos) {
            const std::string target_dll = MapApiSet(fwd.substr(0, dot), mod->name);
            const std::string target_sym = fwd.substr(dot + 1);
            if (!FindModule(target_dll)) {
                LoadedModule dep;
                LoadDependencyByName(target_dll, mod->name, dep, nullptr);
            }
            return ResolveExport(target_dll, target_sym, depth + 1);
        }
    }
    return 0;
}

GuestAddr PeLoader::ResolveExportByOrdinal(const std::string& module_name,
                                           uint32_t ordinal,
                                           int depth) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (depth > 8) return 0;
    const LoadedModule* mod = FindModule(module_name);
    if (!mod) return 0;
    auto it = mod->ordinal_exports.find(ordinal);
    return it != mod->ordinal_exports.end() ? it->second : 0;
}

} // namespace ffubox::nt32
