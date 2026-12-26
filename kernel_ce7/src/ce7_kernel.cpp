#include "ffubox/ce7/ce7_kernel.h"
#include "ffubox/logger.h"

#include <sstream>

namespace ffubox::ce7 {

Ce7Kernel::Ce7Kernel(GuestArena& arena) : arena_(arena) {}

bool Ce7Kernel::Initialize(const std::string& profile_name) {
    profile_name_ = profile_name;
    Logger::Instance().Log(LogTag::CE7,
        "Initialized CE7 personality stub for profile=" + profile_name_ +
        " (2GB user space, Phase 4 bring-up)");
    return true;
}

bool Ce7Kernel::ReconstructPeFromImgfs(const std::string& imgfs_path,
                                       const std::string& /*out_dir*/,
                                       std::vector<ImgfsModuleEntry>& out_modules,
                                       std::string* error_out) {
    out_modules.clear();
    Logger::Instance().Log(LogTag::CE7,
        "ReconstructPeFromImgfs stub invoked for: " + imgfs_path);
    if (error_out) {
        *error_out = "IMGFS/XIP e32/o32 PE reconstruction scheduled for Phase 4";
    }
    return false;
}

NtStatus Ce7Kernel::DispatchCoredllTrap(uint32_t api_set, uint32_t method_index) {
    std::ostringstream oss;
    oss << "UNIMPL CE7 PSL trap api_set=" << api_set << " method=" << method_index;
    Logger::Instance().Log(LogTag::CE7, oss.str());
    return STATUS_NOT_IMPLEMENTED;
}

} // namespace ffubox::ce7
