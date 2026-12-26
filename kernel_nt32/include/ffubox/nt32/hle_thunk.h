#pragma once

#include "ffubox/cpu_backend.h"
#include "ffubox/guest_arena.h"
#include "ffubox/thunk_registry.h"
#include "ffubox/types.h"

#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_map>

namespace ffubox::nt32 {

// Opt-in Tier-3 native ARM64 HLE export patcher.
// When a PE image is mapped into guest memory via NtMapViewOfSection(IMAGE),
// any registered (dll_name, export_name) hook overwrites the export's entry
// bytes with an 8-byte Thumb-2 trampoline:
//   MOVW R12, #thunk_id
//   SVC  #0xFE
//   BX   LR
// Modules without registered hooks are untouched.
class HleExportPatcher {
public:
    void RegisterExportHook(const std::string& dll_name,
                            const std::string& export_name,
                            ThunkFn handler);

    bool HasHooksForModule(const std::string& module_name) const;

    size_t PatchMappedModule(const std::string& module_name,
                             GuestAddr image_base,
                             GuestArena& arena,
                             ThunkRegistry& thunks,
                             CpuBackend* cpu);

private:
    static std::string Normalize(const std::string& s);

    mutable std::mutex mutex_;
    // lower(dll_name) -> { lower(export_name) -> (original_name, handler) }
    std::unordered_map<std::string,
                       std::unordered_map<std::string, std::pair<std::string, ThunkFn>>> hooks_;
};

} // namespace ffubox::nt32
