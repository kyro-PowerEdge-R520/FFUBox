#pragma once

#include "ffubox/guest_arena.h"
#include "ffubox/types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ffubox::ce7 {

// Windows Phone 7 / 7.5 / 7.8 (Windows CE 7) user-mode personality interface (Phase 4).
// Uses a 2GB user process space and coredll.dll PSL trap dispatch.
constexpr uint64_t kCe7UserSpaceSize = 0x80000000ULL;

struct ImgfsModuleEntry {
    std::string name;
    uint32_t e32_offset = 0;
    uint32_t o32_offset = 0;
    uint32_t size = 0;
};

class Ce7Kernel {
public:
    explicit Ce7Kernel(GuestArena& arena);

    bool Initialize(const std::string& profile_name);
    bool ReconstructPeFromImgfs(const std::string& imgfs_path,
                                const std::string& out_dir,
                                std::vector<ImgfsModuleEntry>& out_modules,
                                std::string* error_out = nullptr);

    // Dispatches Windows CE 7 coredll.dll PSL/API traps (Phase 4)
    NtStatus DispatchCoredllTrap(uint32_t api_set, uint32_t method_index);

private:
    [[maybe_unused]] GuestArena& arena_;
    std::string profile_name_;
};

} // namespace ffubox::ce7
