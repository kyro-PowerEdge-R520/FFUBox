#include "ffubox/tier_detect.h"

#include <sstream>
#include <sys/mman.h>
#include <unistd.h>

#ifdef __linux__
#include <fstream>
#include <sys/auxv.h>
#include <sys/syscall.h>
#endif

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace ffubox {

namespace {

bool ProbeMprotectRx(size_t page_size) {
    void* mem = mmap(nullptr, page_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        return false;
    }
    const bool ok = (mprotect(mem, page_size, PROT_READ | PROT_EXEC) == 0);
    munmap(mem, page_size);
    return ok;
}

bool ProbeMemfdDualMap(size_t page_size) {
#ifdef __linux__
#ifdef SYS_memfd_create
    int fd = static_cast<int>(syscall(SYS_memfd_create, "ffubox_wx_probe", 0));
    if (fd < 0) {
        return false;
    }
    if (ftruncate(fd, static_cast<off_t>(page_size)) != 0) {
        close(fd);
        return false;
    }
    void* rw = mmap(nullptr, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    void* rx = mmap(nullptr, page_size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    const bool ok = (rw != MAP_FAILED && rx != MAP_FAILED);
    if (rw != MAP_FAILED) munmap(rw, page_size);
    if (rx != MAP_FAILED) munmap(rx, page_size);
    close(fd);
    return ok;
#else
    (void)page_size;
    return false;
#endif
#else
    (void)page_size;
    return false;
#endif
}

bool DetectAArch32El0() {
#if defined(FFUBOX_TIER1_NATIVE_AARCH32_BUILD) || defined(__arm__)
    return true;
#elif defined(__ANDROID__) && defined(__aarch64__)
    // Query Android's ro.product.cpu.abilist32 system property to detect whether
    // the device/kernel exposes 32-bit armeabi-v7a (AArch32 EL0) execution.
    // On 64-bit-only SoCs (e.g., SD 8 Gen 3 / 8 Elite / Armv9), this is empty.
    char abilist32[PROP_VALUE_MAX] = {};
    const int len = __system_property_get("ro.product.cpu.abilist32", abilist32);
    if (len > 0) {
        const std::string abis(abilist32, static_cast<size_t>(len));
        if (abis.find("armeabi-v7a") != std::string::npos) {
            return true;
        }
    }
    return false;
#elif defined(__linux__) && defined(__aarch64__)
    // Heuristic: on Linux/Android arm64, check /proc/cpuinfo CPU architecture / features
    // plus AT_HWCAP. Real Android launcher additionally spawns a tiny armeabi-v7a probe.
    std::ifstream cpuinfo("/proc/cpuinfo");
    if (!cpuinfo.is_open()) {
        return false;
    }
    std::string line;
    bool saw_arm64 = false;
    while (std::getline(cpuinfo, line)) {
        if (line.find("aarch64") != std::string::npos ||
            line.find("asimd") != std::string::npos) {
            saw_arm64 = true;
        }
    }
    // Conservative default on 64-bit-only kernels (SD 8 Gen 3 / 8 Elite / Armv9)
    // unless confirmed by an armeabi-v7a worker probe.
    (void)saw_arm64;
    return false;
#else
    return false;
#endif
}

} // namespace

HostCapabilities DetectHostCapabilities() {
    HostCapabilities caps{};
#if defined(__aarch64__) || defined(_M_ARM64)
    caps.arch = "arm64";
#elif defined(__arm__) || defined(_M_ARM)
    caps.arch = "arm32";
#elif defined(__x86_64__) || defined(_M_X64)
    caps.arch = "x86_64";
#else
    caps.arch = "unknown";
#endif

    const long ps = sysconf(_SC_PAGESIZE);
    caps.host_page_size = ps > 0 ? static_cast<size_t>(ps) : 4096u;
    caps.supports_aarch32_el0 = DetectAArch32El0();
    caps.supports_mprotect_rx = ProbeMprotectRx(caps.host_page_size);
    caps.supports_memfd_dual_map = ProbeMemfdDualMap(caps.host_page_size);

#ifdef FFUBOX_ENABLE_DYNARMIC
    caps.has_dynarmic_compiled = true;
#else
    caps.has_dynarmic_compiled = false;
#endif

    if (caps.supports_aarch32_el0) {
        caps.selected_tier = ExecutionTier::Tier1NativeAArch32;
    } else if (caps.has_dynarmic_compiled) {
        caps.selected_tier = ExecutionTier::Tier2DynarmicJit;
    } else {
        caps.selected_tier = ExecutionTier::Tier2InterpreterFallback;
    }

    std::ostringstream oss;
    oss << "arch=" << caps.arch
        << " host_page_size=" << caps.host_page_size
        << " aarch32_el0=" << (caps.supports_aarch32_el0 ? "yes" : "no")
        << " wx_mprotect=" << (caps.supports_mprotect_rx ? "yes" : "no")
        << " wx_memfd_dual=" << (caps.supports_memfd_dual_map ? "yes" : "no")
        << " tier=\"" << ExecutionTierName(caps.selected_tier) << "\"";
    caps.summary = oss.str();
    return caps;
}

} // namespace ffubox
