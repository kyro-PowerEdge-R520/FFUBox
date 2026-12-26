#pragma once

#include "ffubox/guest_arena.h"
#include "ffubox/nt32/apiset.h"
#include "ffubox/thunk_registry.h"
#include "ffubox/types.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ffubox::nt32 {

struct LoadedModule {
    std::string name;
    GuestAddr base = 0;
    uint32_t size = 0;
    GuestAddr entry_point = 0; // Includes Thumb bit (| 1) for ARMNT
    uint32_t export_base = 1;
    std::unordered_map<std::string, GuestAddr> exports;
    std::unordered_map<uint32_t, GuestAddr> ordinal_exports;
    std::unordered_map<std::string, std::string> forwarders; // sym -> "target.Func"
    std::vector<GuestAddr> tls_callbacks;
};

class PeLoader {
public:
    PeLoader(GuestArena& arena, ThunkRegistry& thunks);

    void SetApiSetResolver(const ApiSetResolver* resolver) { apiset_ = resolver; }
    bool SetRootfs(const std::string& rootfs_dir, const std::string& casefold_index_path = "");

    bool LoadImageFromBuffer(const uint8_t* data,
                             size_t size,
                             const std::string& module_name,
                             LoadedModule& out_mod,
                             std::string* error_out = nullptr);

    bool LoadImageFromFile(const std::string& path,
                           LoadedModule& out_mod,
                           std::string* error_out = nullptr);

    // Case-insensitive load by DLL name (resolves ApiSet contracts & casefold_index.txt)
    bool LoadDependencyByName(const std::string& dll_name,
                              const std::string& caller_name,
                              LoadedModule& out_mod,
                              std::string* error_out = nullptr);

    // Case-insensitive resolution of a rootfs-relative path (e.g. "Windows/SYSTEM32/KERNELBASE.dll").
    // Returns empty string if not found.
    std::string ResolveRelativePath(const std::string& rel_path) const;

    // Resolves a guest PC to "<module>+0x<rva>" for UNIMPL/diagnostic logs
    std::string SymbolizeAddress(GuestAddr addr) const;
    const LoadedModule* FindModule(const std::string& name) const;
    bool FindModuleContaining(GuestAddr addr, GuestAddr& out_base, uint32_t& out_size) const;
    GuestAddr ResolveExport(const std::string& module_name,
                            const std::string& symbol_name,
                            int depth = 0);
    GuestAddr ResolveExportByOrdinal(const std::string& module_name,
                                     uint32_t ordinal,
                                     int depth = 0);

    const std::vector<LoadedModule>& LoadedModules() const { return modules_; }

private:
    bool ApplyRelocations(const LoadedModule& mod, int64_t delta);
    bool ResolveImports(const LoadedModule& mod,
                        uint32_t import_rva,
                        uint32_t import_size,
                        std::string* error_out);
    void IndexExports(LoadedModule& mod, uint32_t export_rva, uint32_t export_size);
    void IndexTlsCallbacks(LoadedModule& mod, uint32_t tls_rva, uint32_t tls_size);
    std::string ResolveRootfsPath(const std::string& dll_name) const;
    std::string MapApiSet(const std::string& dll_name, const std::string& caller_name) const;

    GuestArena& arena_;
    ThunkRegistry& thunks_;
    const ApiSetResolver* apiset_ = nullptr;
    std::string rootfs_dir_;
    std::unordered_map<std::string, std::string> casefold_map_;
    mutable std::recursive_mutex mutex_;
    std::vector<LoadedModule> modules_;
    std::unordered_set<std::string> loading_in_progress_;
};

} // namespace ffubox::nt32
