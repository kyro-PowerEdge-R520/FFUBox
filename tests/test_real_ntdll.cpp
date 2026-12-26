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

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <strings.h>
#include <unordered_map>

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::cerr << "CHECK failed at line " << __LINE__ << ": " #expr "\n"; \
        std::exit(1); \
    } \
} while (0)

using namespace ffubox;
using namespace ffubox::nt32;
using namespace ffubox::prep;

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

static void RunRetailBinaryTest(const std::string& label,
                                const std::string& exe_name,
                                uint32_t subsystem,
                                GuestAddr console_handle,
                                const std::string& cmd_line,
                                const std::string& profile_dir,
                                const std::string& rootfs_dir,
                                const std::string& sys32_dir,
                                const ApiSetResolver& apiset,
                                const RegfRegistryAdapter& reg,
                                const std::string& overlay_dir,
                                bool expect_stdout,
                                bool enable_fastmem) {
    std::cout << "\n--- [" << label << "] " << exe_name
              << " (subsys=" << subsystem << ", fastmem=" << (enable_fastmem ? "true" : "false") << ") ---\n";

    std::error_code ec;
    std::filesystem::remove_all(overlay_dir, ec);
    std::filesystem::create_directories(overlay_dir, ec);

    GuestArena arena;
    CHECK(arena.Initialize(kFullGuestArenaSize));

    ThunkRegistry thunks;
    thunks.Initialize(arena);

    PeLoader loader(arena, thunks);
    loader.SetApiSetResolver(&apiset);
    CHECK(loader.SetRootfs(rootfs_dir, profile_dir + "/casefold_index.txt"));

    Nt32Kernel kernel(arena, thunks, loader);
    kernel.SetRootfsDir(rootfs_dir);
    kernel.SetOverlayDir(overlay_dir);
    CHECK(kernel.Initialize("RM-1085_10586", 10, 0, 10586, enable_fastmem));
    kernel.SetApiSetMap(apiset.RawSectionBytes());
    kernel.SetRegistryReader(&reg);
    kernel.SetTraceSyscalls(true);
    kernel.SetStopOnUnimpl(true);

    std::string captured_stdout;
    kernel.SetStdoutCallback([&captured_stdout](const std::string& text) {
        captured_stdout += text;
    });

    SsnTable ssn_table;
    std::string err;
    CHECK(ExtractSsnTableFromFile(sys32_dir + "/ntdll.dll", ssn_table, &err));
    kernel.SetSsnTable(std::move(ssn_table));

    LoadedModule ntdll_mod, kbase_mod, exe_mod;
    CHECK(loader.LoadImageFromFile(sys32_dir + "/ntdll.dll", ntdll_mod, &err));
    CHECK(loader.LoadImageFromFile(sys32_dir + "/kernelbase.dll", kbase_mod, &err));
    CHECK(loader.LoadImageFromFile(sys32_dir + "/" + exe_name, exe_mod, &err));
    CHECK(ntdll_mod.exports.count("LdrInitializeThunk") == 1);

    kernel.SetImageSubsystem(subsystem);
    kernel.SetConsoleHandle(console_handle);
    if (!cmd_line.empty()) {
        kernel.SetProcessCommandLine("C:\\Windows\\System32\\" + exe_name, cmd_line);
    }

    const bool ok = kernel.ExecuteLdrInitializeThunk(ntdll_mod, exe_mod.base, exe_mod.entry_point, 20000000);

    std::cout << "  Run returned : " << (ok ? "true" : "false") << "\n"
              << "  Terminated   : " << (kernel.DidTerminate() ? "yes" : "no")
              << " (exit_code=" << kernel.ExitCode() << ")\n"
              << "  Hit UNIMPL   : " << (kernel.HitUnimpl() ? "yes" : "no") << "\n";
    if (kernel.HitUnimpl()) {
        std::cout << "  First UNIMPL : " << kernel.LastUnimplLine() << "\n";
    }
    if (!captured_stdout.empty()) {
        std::cout << "  Stdout (" << captured_stdout.size() << " bytes): \"" << captured_stdout << "\"\n";
    }
    if (!ok || !kernel.Cpu()->LastError().empty()) {
        std::cout << "  CPU LastError: " << kernel.Cpu()->LastError() << "\n";
    }

    CHECK(ok);
    CHECK(kernel.DidTerminate());
    CHECK(!kernel.HitUnimpl());
    if (expect_stdout) {
        CHECK(!captured_stdout.empty());
    }

    std::filesystem::remove_all(overlay_dir, ec);
}

int main() {
    const std::string profile_dir = "profiles/rm1085_10586";
    const std::string rootfs_dir  = profile_dir + "/rootfs";
    const std::string sys32_dir   = rootfs_dir + "/Windows/System32";
#ifdef __ANDROID__
    const std::string tmp_dir = "/data/local/tmp/ffubox";
#else
    const std::string tmp_dir = "/tmp";
#endif

    Logger::Instance().Configure(tmp_dir + "/ffubox_real_ntdll.log", 1024, 4 * 1024 * 1024, false);
    const auto caps = DetectHostCapabilities();
    std::cout << "=== FFUBox Phase 2C Real W10M 10586 Verification ===\n"
              << "Host: " << caps.summary << "\n";

    ApiSetResolver apiset;
    std::string err;
    CHECK(apiset.LoadFromFile(sys32_dir + "/ApiSetSchema.dll", &err));
    CHECK(apiset.Resolve("api-ms-win-core-apiquery-l1-1-0.dll", "kernelbase.dll") == "ntdll.dll");
    CHECK(apiset.Resolve("api-ms-win-eventing-provider-l1-1-0.dll", "kernelbase.dll") == "kernelbase.dll");
    CHECK(apiset.Resolve("api-ms-win-core-processthreads-l1-1-2.dll", "fltMC.exe") == "kernelbase.dll");

    RegfRegistryAdapter reg;
    CHECK(reg.Mount("SYSTEM", sys32_dir + "/config/SYSTEM"));
    CHECK(reg.Mount("SOFTWARE", sys32_dir + "/config/SOFTWARE"));

    const char* fm_env = std::getenv("FFUBOX_FASTMEM");
    const bool enable_fastmem = !(fm_env && std::string(fm_env) == "0");

    // 1. Native NT utility (BootPrep.exe, subsys=2) with temp overlay dir
    RunRetailBinaryTest(
        "TEST 1", "BootPrep.exe", /*subsystem=*/2, /*console_handle=*/0,
        "C:\\Windows\\System32\\BootPrep.exe",
        profile_dir, rootfs_dir, sys32_dir, apiset, reg,
        tmp_dir + "/ffubox_overlay_bootprep",
        /*expect_stdout=*/false,
        enable_fastmem);

    // 2. Win32 CUI utility (fltMC.exe, subsys=3) with ConDrv handle and captured stdout
    RunRetailBinaryTest(
        "TEST 2", "fltMC.exe", /*subsystem=*/3, /*console_handle=*/0x1Cu,
        "fltMC.exe /?",
        profile_dir, rootfs_dir, sys32_dir, apiset, reg,
        tmp_dir + "/ffubox_overlay_fltmc",
        /*expect_stdout=*/true,
        enable_fastmem);

    Logger::Instance().Flush();
    std::cout << "\nALL REAL W10M 10586 TESTS PASSED (fastmem="
              << (enable_fastmem ? "true" : "false") << ").\n";
    return 0;
}
