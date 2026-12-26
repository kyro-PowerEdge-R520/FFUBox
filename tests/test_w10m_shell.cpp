#include "ffubox/cpu_backend.h"
#include "ffubox/guest_arena.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/apiset.h"
#include "ffubox/nt32/nt_kernel.h"
#include "ffubox/nt32/pe_loader.h"
#include "ffubox/nt32/ssn_extractor.h"
#include "ffubox/prep/regf_reader.h"
#include "ffubox/thunk_registry.h"
#include "ffubox/tier_detect.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <strings.h>
#include <thread>
#include <unordered_map>

using namespace ffubox;
using namespace ffubox::nt32;
using namespace ffubox::prep;

namespace {

class RegfRegistryAdapter final : public IRegistryReader {
public:
    bool Mount(const std::string& name, const std::string& path) {
        RegfHive hive;
        if (!hive.OpenFile(path)) return false;
        hives_[name] = std::move(hive);
        return true;
    }

    bool KeyExists(const std::string& hive, const std::string& subkey) const override {
        auto it = hives_.find(hive);
        if (it == hives_.end()) return false;
        std::vector<std::string> sk;
        return it->second.EnumSubkeys(subkey, sk);
    }

    bool QueryValue(const std::string& hive,
                    const std::string& subkey,
                    const std::string& value_name,
                    uint32_t& out_type,
                    std::vector<uint8_t>& out_data) const override {
        auto it = hives_.find(hive);
        if (it == hives_.end()) return false;
        std::vector<RegValueEntry> vals;
        if (!it->second.EnumValues(subkey, vals)) return false;
        for (const auto& v : vals) {
            if (strcasecmp(v.name.c_str(), value_name.c_str()) == 0) {
                out_type = v.type;
                out_data = v.data;
                return true;
            }
        }
        return false;
    }

private:
    std::unordered_map<std::string, RegfHive> hives_;
};

} // namespace

int main() {
    const std::string profile_dir = "profiles/rm1085_10586";
    const std::string rootfs_dir  = profile_dir + "/rootfs";
    const std::string sys32_dir   = rootfs_dir + "/Windows/System32";
#ifdef __ANDROID__
    const std::string tmp_dir = "/data/local/tmp/ffubox";
#else
    const std::string tmp_dir = "/tmp";
#endif
    const std::string overlay_dir = tmp_dir + "/ffubox_overlay_sihost";
    const std::string log_path    = tmp_dir + "/ffubox_w10m_shell.log";

    std::error_code ec;
    std::filesystem::remove_all(overlay_dir, ec);
    std::filesystem::create_directories(overlay_dir, ec);

    Logger::Instance().Configure(log_path, 2048, 8 * 1024 * 1024, false);
    const auto caps = DetectHostCapabilities();
    std::cout << "=== FFUBox Phase 4A W10M 10586 Shell Probe (sihost.exe) ===\n"
              << "Host: " << caps.summary << "\n"
              << "Log : " << log_path << "\n";

    ApiSetResolver apiset;
    std::string err;
    if (!apiset.LoadFromFile(sys32_dir + "/ApiSetSchema.dll", &err)) {
        std::cerr << "Failed to load ApiSetSchema.dll: " << err << "\n";
        return 1;
    }

    RegfRegistryAdapter reg;
    if (!reg.Mount("SYSTEM", sys32_dir + "/config/SYSTEM") ||
        !reg.Mount("SOFTWARE", sys32_dir + "/config/SOFTWARE")) {
        std::cerr << "Failed to mount SYSTEM/SOFTWARE hives\n";
        return 1;
    }

    GuestArena arena;
    if (!arena.Initialize(kFullGuestArenaSize)) {
        std::cerr << "GuestArena::Initialize failed\n";
        return 1;
    }

    ThunkRegistry thunks;
    thunks.Initialize(arena);

    PeLoader loader(arena, thunks);
    loader.SetApiSetResolver(&apiset);
    if (!loader.SetRootfs(rootfs_dir, profile_dir + "/casefold_index.txt")) {
        std::cerr << "PeLoader::SetRootfs failed\n";
        return 1;
    }

    Nt32Kernel kernel(arena, thunks, loader);
    kernel.SetRootfsDir(rootfs_dir);
    kernel.SetOverlayDir(overlay_dir);
    const bool enable_fastmem = true;
    if (!kernel.Initialize("RM-1085_10586", 10, 0, 10586, enable_fastmem)) {
        std::cerr << "Nt32Kernel::Initialize failed\n";
        return 1;
    }
    kernel.SetApiSetMap(apiset.RawSectionBytes());
    kernel.SetRegistryReader(&reg);
    kernel.SetTraceSyscalls(true);
    kernel.SetStopOnUnimpl(false);

    // Extract primary NT SSN table + merge win32k stubs from MinUser/GDI32/dcomp
    SsnTable ntdll_ssn;
    if (!ExtractSsnTableFromFile(sys32_dir + "/ntdll.dll", ntdll_ssn, &err)) {
        std::cerr << "SSN extraction failed for ntdll.dll: " << err << "\n";
        return 1;
    }
    kernel.SetSsnTable(std::move(ntdll_ssn));
    for (const char* w32_mod : {"MinUser.dll", "GDI32.dll", "dcomp.dll"}) {
        SsnTable extra;
        if (ExtractSsnTableFromFile(sys32_dir + "/" + w32_mod, extra, &err)) {
            kernel.MergeSsnTable(extra);
        }
    }

    LoadedModule ntdll_mod, kbase_mod, exe_mod;
    if (!loader.LoadImageFromFile(sys32_dir + "/ntdll.dll", ntdll_mod, &err)) {
        std::cerr << "Failed to load ntdll.dll: " << err << "\n";
        return 1;
    }
    if (!loader.LoadImageFromFile(sys32_dir + "/kernelbase.dll", kbase_mod, &err)) {
        std::cerr << "Failed to load kernelbase.dll: " << err << "\n";
        return 1;
    }
    if (!loader.LoadImageFromFile(sys32_dir + "/sihost.exe", exe_mod, &err)) {
        std::cerr << "Failed to load sihost.exe: " << err << "\n";
        return 1;
    }

    kernel.SetImageSubsystem(2); // IMAGE_SUBSYSTEM_WINDOWS_GUI
    kernel.SetConsoleHandle(0);
    kernel.SetProcessCommandLine("C:\\Windows\\System32\\sihost.exe", "C:\\Windows\\System32\\sihost.exe");

    std::atomic<bool> done{false};
    std::atomic<bool> timed_out{false};
    std::thread watchdog([&]() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (!done.load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                timed_out.store(true, std::memory_order_release);
                kernel.RequestStopAll();
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });

    const bool ok = kernel.ExecuteLdrInitializeThunk(ntdll_mod, exe_mod.base, exe_mod.entry_point, 50000000ULL);
    done.store(true, std::memory_order_release);
    if (watchdog.joinable()) watchdog.join();

    const auto diag = kernel.GetDiagnostics();
    const auto& ctx = kernel.Cpu()->Context();

    std::cout << "\n--- Execution Summary ---\n"
              << "  Run returned    : " << (ok ? "true" : "false") << "\n"
              << "  Watchdog timeout: " << (timed_out.load() ? "yes (15s)" : "no") << "\n"
              << "  Terminated      : " << (kernel.DidTerminate() ? "yes" : "no")
              << " (exit_code=0x" << std::hex << kernel.ExitCode() << std::dec << ")\n"
              << "  Final PC        : 0x" << std::hex << ctx.Pc()
              << " (" << kernel.SymbolizeAddress(ctx.Pc()) << ")\n"
              << "  Final LR        : 0x" << ctx.Lr()
              << " (" << kernel.SymbolizeAddress(ctx.Lr()) << ")\n"
              << "  CPU LastError   : " << (kernel.Cpu()->LastError().empty() ? "<none>" : kernel.Cpu()->LastError()) << "\n"
              << "  Threads created : " << std::dec << diag.threads_created << "\n"
              << "  Total syscalls  : " << diag.total_syscalls << "\n"
              << "  Loaded modules  : " << loader.LoadedModules().size() << "\n";

    std::cout << "\n--- Loaded Modules ---\n";
    for (const auto& m : loader.LoadedModules()) {
        std::cout << "  0x" << std::hex << std::setw(8) << std::setfill('0') << m.base
                  << "  " << m.name << " (size=0x" << m.size << ")\n";
    }

    std::cout << "\n--- UNIMPL NT Syscalls (SSN < 0x1000, ordered) [" << std::dec
              << diag.unimpl_nt_syscalls.size() << "] ---\n";
    for (const auto& e : diag.unimpl_nt_syscalls) {
        std::cout << "  SSN=0x" << std::hex << std::setw(4) << std::setfill('0') << e.ssn
                  << "  " << (e.name.empty() ? "<unknown>" : e.name)
                  << "  count=" << std::dec << e.count
                  << "  first_caller=" << e.first_caller << "\n";
    }

    std::cout << "\n--- win32k Syscalls (SSN >= 0x1000, ordered) [" << std::dec
              << diag.win32k_syscalls.size() << "] ---\n";
    for (const auto& e : diag.win32k_syscalls) {
        std::cout << "  SSN=0x" << std::hex << std::setw(4) << std::setfill('0') << e.ssn
                  << "  " << (e.name.empty() ? "<unknown>" : e.name)
                  << "  count=" << std::dec << e.count
                  << "  first_caller=" << e.first_caller << "\n";
    }

    std::cout << "\n--- Missing Files / DLLs [" << std::dec << diag.missing_files.size() << "] ---\n";
    for (const auto& p : diag.missing_files) {
        std::cout << "  " << p << "\n";
    }

    Logger::Instance().Flush();
    std::filesystem::remove_all(overlay_dir, ec);
    return 0;
}
