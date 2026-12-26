#pragma once

#include "ffubox/types.h"

#include <cstddef>
#include <string>

namespace ffubox {

struct HostCapabilities {
    std::string arch;
    size_t host_page_size = 4096;
    bool supports_aarch32_el0 = false;
    bool supports_mprotect_rx = false;
    bool supports_memfd_dual_map = false;
    bool has_dynarmic_compiled = false;
    ExecutionTier selected_tier = ExecutionTier::Tier2InterpreterFallback;
    std::string summary;
};

HostCapabilities DetectHostCapabilities();

} // namespace ffubox
