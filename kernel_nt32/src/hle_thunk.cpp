#include "ffubox/nt32/hle_thunk.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/pe_armnt.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>
#include <vector>

namespace ffubox::nt32 {

namespace {
constexpr GuestAddr kHleTrampolineBase = 0x7FB10000u; // 4 KB RWX between GDI table (..0x7FB10000) and CoreUiHle (0x7FB20000)
constexpr uint32_t  kHleTrampolineSize = 0x00001000u;
} // namespace

std::string HleExportPatcher::Normalize(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

void HleExportPatcher::RegisterExportHook(const std::string& dll_name,
                                          const std::string& export_name,
                                          ThunkFn handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    hooks_[Normalize(dll_name)][Normalize(export_name)] = {export_name, std::move(handler)};
}

bool HleExportPatcher::HasHooksForModule(const std::string& module_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hooks_.find(Normalize(module_name)) != hooks_.end();
}

size_t HleExportPatcher::PatchMappedModule(const std::string& module_name,
                                           GuestAddr image_base,
                                           GuestArena& arena,
                                           ThunkRegistry& thunks,
                                           CpuBackend* cpu) {
    std::unordered_map<std::string, std::pair<std::string, ThunkFn>> mod_hooks;
    const std::string norm_mod = Normalize(module_name);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = hooks_.find(norm_mod);
        if (it == hooks_.end() || it->second.empty()) {
            return 0;
        }
        mod_hooks = it->second;
    }

    ImageDosHeader dos{};
    if (arena.Read(image_base, &dos, sizeof(dos)) != STATUS_SUCCESS ||
        dos.e_magic != IMAGE_DOS_SIGNATURE) {
        return 0;
    }

    ImageNtHeaders32 nt{};
    if (arena.Read(image_base + dos.e_lfanew, &nt, sizeof(nt)) != STATUS_SUCCESS ||
        nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        return 0;
    }

    const auto& exp_dir_entry = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (exp_dir_entry.VirtualAddress == 0 || exp_dir_entry.Size == 0) {
        return 0;
    }

    const uint32_t exp_rva = exp_dir_entry.VirtualAddress;
    const uint32_t exp_size = exp_dir_entry.Size;
    ImageExportDirectory exp{};
    if (arena.Read(image_base + exp_rva, &exp, sizeof(exp)) != STATUS_SUCCESS) {
        return 0;
    }

    if (exp.NumberOfNames == 0 || exp.AddressOfNames == 0 ||
        exp.AddressOfNameOrdinals == 0 || exp.AddressOfFunctions == 0) {
        return 0;
    }

    const GuestAddr names_va = image_base + exp.AddressOfNames;
    const GuestAddr ords_va  = image_base + exp.AddressOfNameOrdinals;
    const GuestAddr funcs_va = image_base + exp.AddressOfFunctions;

    size_t patched = 0;
    for (uint32_t i = 0; i < exp.NumberOfNames; ++i) {
        uint32_t name_rva = 0;
        if (!arena.ReadValue(names_va + i * 4u, name_rva) || name_rva == 0) {
            continue;
        }

        // Read null-terminated ASCII export name
        char name_buf[256]{};
        const GuestAddr name_va = image_base + name_rva;
        size_t len = 0;
        while (len + 1 < sizeof(name_buf)) {
            uint8_t ch = 0;
            if (arena.Read(name_va + static_cast<uint32_t>(len), &ch, 1) != STATUS_SUCCESS || ch == 0) {
                break;
            }
            name_buf[len++] = static_cast<char>(ch);
        }
        name_buf[len] = '\0';

        const std::string norm_sym = Normalize(name_buf);
        auto hit = mod_hooks.find(norm_sym);
        if (hit == mod_hooks.end()) {
            continue;
        }

        uint16_t ord_idx = 0;
        if (!arena.ReadValue(ords_va + i * 2u, ord_idx) || ord_idx >= exp.NumberOfFunctions) {
            continue;
        }

        uint32_t func_rva = 0;
        if (!arena.ReadValue(funcs_va + static_cast<uint32_t>(ord_idx) * 4u, func_rva) || func_rva == 0) {
            continue;
        }

        // Skip forwarders inside the export directory
        if (func_rva >= exp_rva && func_rva < exp_rva + exp_size) {
            Logger::Instance().Log(LogTag::THUNK,
                "Skipping forwarder export " + module_name + "!" + name_buf);
            continue;
        }

        const GuestAddr export_va = (image_base + func_rva) & ~1u;
        const uint32_t thunk_id = thunks.RegisterThunkAndGetId(
            norm_mod, hit->second.first, hit->second.second);

        // Save original 8 bytes into a 16-byte Thumb-2 fallthrough trampoline:
        //   +0..+7 : original 8 bytes of export_va
        //   +8..+11: LDR.W PC, [PC, #0]  (0xF8DF, 0xF000)
        //   +12..+15: (export_va + 8) | 1
        uint8_t orig_bytes[8]{};
        const bool read_orig_ok =
            (arena.Read(export_va, orig_bytes, sizeof(orig_bytes)) == STATUS_SUCCESS);

        uint16_t hw[4]{};
        thumb2::EncodeMovw(12, static_cast<uint16_t>(thunk_id & 0xFFFFu), hw[0], hw[1]);
        hw[2] = thumb2::EncodeSvc(kSvcHleThunk);
        hw[3] = thumb2::kBxLr;

        if (arena.WriteDirect(export_va, hw, sizeof(hw)) != STATUS_SUCCESS) {
            Logger::Instance().Log(LogTag::THUNK,
                "Failed to patch export " + module_name + "!" + name_buf);
            continue;
        }
        if (cpu != nullptr) {
            cpu->InvalidateCache(export_va, sizeof(hw));
        }

        GuestAddr tramp_va = 0;
        if (read_orig_ok) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (trampoline_page_va_ == 0) {
                if (arena.ReserveAndCommit(kHleTrampolineBase, kHleTrampolineSize,
                                           kPageRead | kPageWrite | kPageExec) == STATUS_SUCCESS) {
                    trampoline_page_va_ = kHleTrampolineBase;
                    trampoline_next_off_ = 0;
                }
            }
            if (trampoline_page_va_ != 0 && trampoline_next_off_ + 16u <= kHleTrampolineSize) {
                tramp_va = trampoline_page_va_ + trampoline_next_off_;
                trampoline_next_off_ += 16u;
                uint8_t tramp_buf[16]{};
                std::memcpy(tramp_buf + 0, orig_bytes, 8);
                const uint16_t ldr_pc[2] = {0xF8DFu, 0xF000u};
                std::memcpy(tramp_buf + 8, ldr_pc, 4);
                const uint32_t resume_va = (export_va + 8u) | 1u;
                std::memcpy(tramp_buf + 12, &resume_va, 4);
                if (arena.WriteDirect(tramp_va, tramp_buf, sizeof(tramp_buf)) == STATUS_SUCCESS) {
                    if (cpu != nullptr) {
                        cpu->InvalidateCache(tramp_va, sizeof(tramp_buf));
                    }
                    trampolines_[norm_mod][norm_sym] = tramp_va;
                } else {
                    tramp_va = 0;
                }
            }
        }

        std::ostringstream oss;
        oss << "Patched HLE export " << module_name << "!" << name_buf
            << " at 0x" << std::hex << export_va
            << " (rva=0x" << func_rva << ", thunk_id=" << std::dec << thunk_id
            << ", tramp=0x" << std::hex << tramp_va << ")";
        Logger::Instance().Log(LogTag::THUNK, oss.str());
        ++patched;
    }

    return patched;
}

GuestAddr HleExportPatcher::GetOriginalTrampoline(const std::string& dll_name,
                                                  const std::string& export_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto mit = trampolines_.find(Normalize(dll_name));
    if (mit == trampolines_.end()) {
        return 0;
    }
    auto eit = mit->second.find(Normalize(export_name));
    if (eit == mit->second.end()) {
        return 0;
    }
    return eit->second;
}

} // namespace ffubox::nt32
