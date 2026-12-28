#include "ffubox/cpu_backend.h"
#include "ffubox/guest_arena.h"
#include "ffubox/logger.h"
#include "ffubox/nt32/apiset.h"
#include "ffubox/nt32/coreui_hle.h"
#include "ffubox/nt32/d3d11_hle.h"
#include "ffubox/nt32/nt_kernel.h"
#include "ffubox/nt32/pe_loader.h"
#include "ffubox/nt32/ssn_extractor.h"
#include "ffubox/prep/regf_reader.h"
#include "ffubox/thunk_registry.h"
#include "ffubox/tier_detect.h"

#include <algorithm>
#include <atomic>
#include <cctype>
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
#include <unordered_set>
#include <vector>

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

    bool EnumSubkeys(const std::string& hive,
                     const std::string& subkey,
                     std::vector<std::string>& out_subkeys) const override {
        auto it = hives_.find(hive);
        if (it == hives_.end()) return false;
        return it->second.EnumSubkeys(subkey, out_subkeys);
    }

    bool EnumValues(const std::string& hive,
                    const std::string& subkey,
                    std::vector<ValueEntry>& out_values) const override {
        auto it = hives_.find(hive);
        if (it == hives_.end()) return false;
        std::vector<RegValueEntry> vals;
        if (!it->second.EnumValues(subkey, vals)) return false;
        out_values.clear();
        out_values.reserve(vals.size());
        for (auto& v : vals) {
            out_values.push_back(ValueEntry{std::move(v.name), v.type, std::move(v.data)});
        }
        return true;
    }

private:
    std::unordered_map<std::string, RegfHive> hives_;
};

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool IsGraphicsOrCompositionName(const std::string& s) {
    const std::string lc = ToLowerAscii(s);
    return lc.find("dcomp") != std::string::npos ||
           lc.find("dxgi") != std::string::npos ||
           lc.find("d3d11") != std::string::npos ||
           lc.find("d3dkmt") != std::string::npos ||
           lc.find("d3dcompiler") != std::string::npos ||
           lc.find("dwm") != std::string::npos ||
           lc.find("uixrender") != std::string::npos ||
           lc.find("minuser") != std::string::npos ||
           lc.find("gdi32") != std::string::npos;
}

struct ProbeResult {
    bool ran = false;
    bool terminated = false;
    uint32_t exit_code = 0;
    bool timed_out = false;
    uint32_t unimpl_nt_count = 0;
    uint32_t win32k_count = 0;
    uint32_t threads_created = 0;
    uint64_t total_syscalls = 0;
    size_t loaded_module_count = 0;
};

ProbeResult RunShellBinaryProbe(const std::string& label,
                                const std::string& host_exe_path,
                                const std::string& guest_exe_path,
                                const std::string& profile_dir,
                                const std::string& rootfs_dir,
                                const std::string& sys32_dir,
                                const std::string& tmp_dir,
                                ApiSetResolver& apiset,
                                RegfRegistryAdapter& reg,
                                bool append_log) {
    ProbeResult result;
    const std::string overlay_dir = tmp_dir + "/ffubox_overlay_" + label;
    const std::string log_path = tmp_dir + "/ffubox_w10m_shell.log";

    std::error_code ec;
    std::filesystem::remove_all(overlay_dir, ec);
    std::filesystem::create_directories(overlay_dir, ec);

    Logger::Instance().Configure(log_path, 4096, 16 * 1024 * 1024, append_log);
    Logger::Instance().Log(LogTag::LOADER, "=== PROBE START: " + label + " (" + guest_exe_path + ") ===");

    std::cout << "\n============================================================\n"
              << "Probe Target: " << label << " (" << guest_exe_path << ")\n"
              << "============================================================\n";

    GuestArena arena;
    if (!arena.Initialize(kFullGuestArenaSize)) {
        std::cerr << "GuestArena::Initialize failed\n";
        return result;
    }

    ThunkRegistry thunks;
    thunks.Initialize(arena);

    PeLoader loader(arena, thunks);
    loader.SetApiSetResolver(&apiset);
    if (!loader.SetRootfs(rootfs_dir, profile_dir + "/casefold_index.txt")) {
        std::cerr << "PeLoader::SetRootfs failed\n";
        return result;
    }

    Nt32Kernel kernel(arena, thunks, loader);
    kernel.SetRootfsDir(rootfs_dir);
    kernel.SetOverlayDir(overlay_dir);
    const bool enable_fastmem = true;
    if (!kernel.Initialize("RM-1085_10586", 10, 0, 10586, enable_fastmem)) {
        std::cerr << "Nt32Kernel::Initialize failed\n";
        return result;
    }
    kernel.SetApiSetMap(apiset.RawSectionBytes());
    kernel.SetRegistryReader(&reg);
    kernel.SetTraceSyscalls(true);
    kernel.SetStopOnUnimpl(false);

    // Phase 5B/5C: Reusable CoreUiHle + D3D11Hle modules ONLY for StartHost.exe (sihost remains untouched)
    CoreUiHle coreui_hle;
    D3D11Hle d3d11_hle;
    std::atomic<uint32_t> cb_present_count{0};
    std::atomic<uint32_t> cb_last_w{0};
    std::atomic<uint32_t> cb_last_h{0};
    std::atomic<uint64_t> cb_last_nonzero_px{0};
    std::atomic<uint32_t> cb_sample_bgra{0};
    std::atomic<bool> cb_frame_dumped{false};
    const bool use_coreui_hle = (label == "starthost");
    if (use_coreui_hle) {
        if (!coreui_hle.Install(kernel, arena, thunks)) {
            std::cerr << "CoreUiHle::Install failed\n";
            return result;
        }
        if (!d3d11_hle.Install(kernel, arena, thunks)) {
            std::cerr << "D3D11Hle::Install failed\n";
            return result;
        }
        d3d11_hle.SetPresentCallback([&](const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t pcnt) {
            cb_present_count.store(pcnt, std::memory_order_release);
            cb_last_w.store(w, std::memory_order_release);
            cb_last_h.store(h, std::memory_order_release);
            uint64_t nz = 0;
            const uint32_t* p32 = reinterpret_cast<const uint32_t*>(bgra);
            const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
            for (size_t i = 0; i < total; ++i) {
                if (p32[i] != 0) ++nz;
            }
            cb_last_nonzero_px.store(nz, std::memory_order_release);
            if (nz > 0 && w > 0 && h > 0) {
                const size_t center = (static_cast<size_t>(h / 2) * w + (w / 2)) * 4u;
                uint32_t sample = 0;
                std::memcpy(&sample, bgra + center, 4);
                cb_sample_bgra.store(sample, std::memory_order_release);
                if (!cb_frame_dumped.exchange(true, std::memory_order_acq_rel)) {
                    if (FILE* f = std::fopen("/tmp/ffubox_starthost_frame.ppm", "wb")) {
                        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
                        std::vector<uint8_t> rgb(static_cast<size_t>(w) * 3u);
                        for (uint32_t y = 0; y < h; ++y) {
                            const uint8_t* src = bgra + static_cast<size_t>(y) * w * 4u;
                            for (uint32_t x = 0; x < w; ++x) {
                                rgb[x * 3 + 0] = src[x * 4 + 2];
                                rgb[x * 3 + 1] = src[x * 4 + 1];
                                rgb[x * 3 + 2] = src[x * 4 + 0];
                            }
                            std::fwrite(rgb.data(), 1, rgb.size(), f);
                        }
                        std::fclose(f);
                    }
                }
            }
        });
    }

    std::string err;
    SsnTable ntdll_ssn;
    if (!ExtractSsnTableFromFile(sys32_dir + "/ntdll.dll", ntdll_ssn, &err)) {
        std::cerr << "SSN extraction failed for ntdll.dll: " << err << "\n";
        return result;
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
        return result;
    }
    if (!loader.LoadImageFromFile(sys32_dir + "/kernelbase.dll", kbase_mod, &err)) {
        std::cerr << "Failed to load kernelbase.dll: " << err << "\n";
        return result;
    }
    if (!loader.LoadImageFromFile(host_exe_path, exe_mod, &err)) {
        std::cerr << "Failed to load " << host_exe_path << ": " << err << "\n";
        return result;
    }

    kernel.SetImageSubsystem(2); // IMAGE_SUBSYSTEM_WINDOWS_GUI
    kernel.SetConsoleHandle(0);
    kernel.SetProcessCommandLine(guest_exe_path, guest_exe_path);

    int watchdog_secs = 45;
    if (const char* env_wd = std::getenv("FFUBOX_WATCHDOG_SECS")) {
        const int parsed = std::atoi(env_wd);
        if (parsed > 0) watchdog_secs = parsed;
    }

    std::atomic<bool> done{false};
    std::atomic<bool> timed_out{false};
    std::thread watchdog([&]() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(watchdog_secs);
        while (!done.load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                timed_out.store(true, std::memory_order_release);
                if (use_coreui_hle) {
                    coreui_hle.RequestStop();
                }
                kernel.RequestStopAll();
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });

    const bool ok = kernel.ExecuteLdrInitializeThunk(ntdll_mod, exe_mod.base, exe_mod.entry_point, 2000000000ULL);
    if (use_coreui_hle) {
        coreui_hle.RequestStop();
    }
    done.store(true, std::memory_order_release);
    if (watchdog.joinable()) watchdog.join();

    const auto diag = kernel.GetDiagnostics();
    const auto& ctx = kernel.Cpu()->Context();
    const auto mapped = kernel.MappedImages();

    // Merge pre-loaded and dynamically mapped modules in order without duplicates
    struct OrderedModule {
        GuestAddr base;
        uint32_t size;
        std::string name;
        const char* source;
    };
    std::vector<OrderedModule> all_mods;
    std::unordered_set<GuestAddr> seen_bases;
    for (const auto& m : loader.LoadedModules()) {
        if (seen_bases.insert(m.base).second) {
            all_mods.push_back({m.base, m.size, m.name, "preload"});
        }
    }
    for (const auto& m : mapped) {
        if (seen_bases.insert(m.base).second) {
            all_mods.push_back({m.base, m.size, m.name, "NtMapViewOfSection"});
        }
    }

    std::cout << "\n--- Execution Summary (" << label << ") ---\n"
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
              << "  Loaded modules  : " << all_mods.size() << "\n";

    std::cout << "\n--- Loaded Modules (ordered) [" << all_mods.size() << "] ---\n";
    for (const auto& m : all_mods) {
        std::cout << "  0x" << std::hex << std::setw(8) << std::setfill('0') << m.base
                  << "  " << m.name << " (size=0x" << m.size << ", " << m.source << ")\n";
    }

    std::cout << "\n--- Graphics / Composition Modules ---\n";
    size_t gfx_mod_count = 0;
    for (const auto& m : all_mods) {
        if (IsGraphicsOrCompositionName(m.name)) {
            std::cout << "  0x" << std::hex << std::setw(8) << std::setfill('0') << m.base
                      << "  " << m.name << "\n";
            ++gfx_mod_count;
        }
    }
    if (gfx_mod_count == 0) {
        std::cout << "  <none>\n";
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

    std::cout << "\n--- Graphics / Composition Calls (dcomp/dxgi/d3d11/D3DKMT) ---\n";
    size_t gfx_call_count = 0;
    for (const auto& e : diag.win32k_syscalls) {
        if (IsGraphicsOrCompositionName(e.name) || IsGraphicsOrCompositionName(e.first_caller)) {
            std::cout << "  win32k SSN=0x" << std::hex << std::setw(4) << std::setfill('0') << e.ssn
                      << "  " << (e.name.empty() ? "<unknown>" : e.name)
                      << "  count=" << std::dec << e.count
                      << "  first_caller=" << e.first_caller << "\n";
            ++gfx_call_count;
        }
    }
    for (const auto& e : diag.unimpl_nt_syscalls) {
        if (IsGraphicsOrCompositionName(e.name) || IsGraphicsOrCompositionName(e.first_caller)) {
            std::cout << "  NT SSN=0x" << std::hex << std::setw(4) << std::setfill('0') << e.ssn
                      << "  " << (e.name.empty() ? "<unknown>" : e.name)
                      << "  count=" << std::dec << e.count
                      << "  first_caller=" << e.first_caller << "\n";
            ++gfx_call_count;
        }
    }
    if (gfx_call_count == 0) {
        std::cout << "  <none>\n";
    }

    std::cout << "\n--- Missing Files / DLLs [" << std::dec << diag.missing_files.size() << "] ---\n";
    for (const auto& p : diag.missing_files) {
        std::cout << "  " << p << "\n";
    }

    std::cout << "\n--- OutputDebugString Messages [" << std::dec << diag.debug_strings.size() << "] ---\n";
    for (const auto& ds : diag.debug_strings) {
        std::cout << "  " << ds << "\n";
    }

    if (use_coreui_hle) {
        const auto st = coreui_hle.GetStats();
        const auto d3d = d3d11_hle.GetStats();
        std::cout << "\n--- CoreUiHle Stats ---\n"
                  << "  ICoreUI instances : " << st.coreui_instances << "\n"
                  << "  Handlers reg      : " << st.handlers_registered << "\n"
                  << "  Msgs enqueued     : " << st.messages_enqueued << "\n"
                  << "  Msgs dispatched   : " << st.messages_dispatched << "\n"
                  << "  vtable[28] enters : " << st.v28_iterations << "\n"
                  << "  dwmmobile calls   : " << st.dwm_calls << "\n";
        std::cout << "\n--- D3D11Hle Stats & Render Pass Profile ---\n"
                  << "  dxgi calls        : " << d3d.dxgi_calls << "\n"
                  << "  d3d11 calls       : " << d3d.d3d11_calls << "\n"
                  << "  Present count     : " << d3d.present_count
                  << " (callback=" << cb_present_count.load()
                  << ", " << cb_last_w.load() << "x" << cb_last_h.load()
                  << ", nonzero_px=" << cb_last_nonzero_px.load() << ")\n";
        if (cb_frame_dumped.load(std::memory_order_acquire)) {
            const uint32_t s = cb_sample_bgra.load(std::memory_order_acquire);
            std::cout << "  Sample center RGBA: (" << ((s >> 16) & 0xFF) << ", "
                      << ((s >> 8) & 0xFF) << ", " << (s & 0xFF) << ", "
                      << ((s >> 24) & 0xFF) << ") -> /tmp/ffubox_starthost_frame.ppm\n";
        }
        std::cout << "  ClearRTV calls    : " << d3d.clear_rtv_calls << "\n"
                  << "  Draw calls        : " << d3d.draw_calls << "\n"
                  << "  DrawIndexed calls : " << d3d.draw_indexed_calls << "\n"
                  << "  Buffers created   : " << d3d.buffers_created << "\n"
                  << "  Textures created  : " << d3d.textures_created << "\n"
                  << "  RTVs / SRVs       : " << d3d.rtvs_created << " / " << d3d.srvs_created << "\n"
                  << "  VS / PS created   : " << d3d.vs_created << " / " << d3d.ps_created << "\n"
                  << "  InputLayouts      : " << d3d.input_layouts_created << "\n"
                  << "  Blend/DS/RS/Samp  : " << d3d.blend_states_created << " / "
                  << d3d.depth_stencil_states_created << " / "
                  << d3d.rasterizer_states_created << " / "
                  << d3d.sampler_states_created << "\n"
                  << "  Queries created   : " << d3d.queries_created << "\n";
        std::cout << "  Textures [" << d3d.textures.size() << "]:\n";
        for (const auto& t : d3d.textures) {
            std::cout << "    0x" << std::hex << t.guest_va << std::dec
                      << "  " << t.width << "x" << t.height
                      << " fmt=" << t.format << " mips=" << t.mip_levels
                      << " bind=0x" << std::hex << t.bind_flags << std::dec
                      << (t.is_backbuffer ? " [BACKBUFFER]" : "")
                      << " bytes=" << t.byte_size
                      << " nonZero=" << (t.has_nonzero_data ? "yes" : "no")
                      << " (" << t.nonzero_bytes << " B)\n";
        }
        std::cout << "  Unique Shaders [" << d3d.unique_shaders.size() << "]:\n";
        for (const auto& sh : d3d.unique_shaders) {
            std::cout << "    " << (sh.is_pixel ? "PS" : "VS")
                      << " size=" << sh.byte_size
                      << " dxbc=" << (sh.has_dxbc_magic ? "yes" : "no")
                      << " hash=0x" << std::hex << std::setw(16) << std::setfill('0') << sh.hash
                      << std::dec << "\n";
        }
        if (!d3d.frames.empty()) {
            std::cout << "  Captured Frames [" << d3d.frames.size() << "]:\n";
            for (size_t i = 0; i < d3d.frames.size() && i < 5; ++i) {
                const auto& f = d3d.frames[i];
                std::cout << "    Frame #" << f.present_index << " " << f.width << "x" << f.height
                          << " clears=" << f.clears.size()
                          << " Draw=" << f.draw_calls << " DrawIdx=" << f.draw_indexed_calls
                          << " verts=" << f.total_vertices << " idx=" << f.total_indices
                          << " boundTex=" << f.bound_textures.size()
                          << " VS=" << f.vs_hashes.size() << " PS=" << f.ps_hashes.size() << "\n";
            }
        }
    }

    Logger::Instance().Flush();
    std::filesystem::remove_all(overlay_dir, ec);

    result.ran = true;
    result.terminated = kernel.DidTerminate();
    result.exit_code = kernel.ExitCode();
    result.timed_out = timed_out.load();
    result.unimpl_nt_count = static_cast<uint32_t>(diag.unimpl_nt_syscalls.size());
    result.win32k_count = static_cast<uint32_t>(diag.win32k_syscalls.size());
    result.threads_created = diag.threads_created;
    result.total_syscalls = diag.total_syscalls;
    result.loaded_module_count = all_mods.size();
    return result;
}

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
    const std::string log_path = tmp_dir + "/ffubox_w10m_shell.log";

    const auto caps = DetectHostCapabilities();
    std::cout << "=== FFUBox Phase 4D W10M 10586 Shell & Start Host Probe ===\n"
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

    const auto sihost_res = RunShellBinaryProbe(
        "sihost",
        sys32_dir + "/sihost.exe",
        "C:\\Windows\\System32\\sihost.exe",
        profile_dir, rootfs_dir, sys32_dir, tmp_dir,
        apiset, reg, /*append_log=*/false);

    if (!sihost_res.ran) {
        std::cerr << "sihost.exe probe failed to start\n";
        return 1;
    }

    const std::string starthost_host = rootfs_dir + "/Programs/Start/starthost.exe";
    const auto start_res = RunShellBinaryProbe(
        "starthost",
        starthost_host,
        "C:\\Programs\\Start\\StartHost.exe",
        profile_dir, rootfs_dir, sys32_dir, tmp_dir,
        apiset, reg, /*append_log=*/true);

    if (!start_res.ran) {
        std::cerr << "StartHost.exe probe failed to start\n";
        return 1;
    }

    std::cout << "\n=== Phase 4D Summary ===\n"
              << "  sihost.exe    : terminated=" << (sihost_res.terminated ? "yes" : "no")
              << " exit=0x" << std::hex << sihost_res.exit_code << std::dec
              << " syscalls=" << sihost_res.total_syscalls
              << " unimpl_nt=" << sihost_res.unimpl_nt_count
              << " win32k=" << sihost_res.win32k_count
              << " modules=" << sihost_res.loaded_module_count << "\n"
              << "  StartHost.exe : terminated=" << (start_res.terminated ? "yes" : "no")
              << " exit=0x" << std::hex << start_res.exit_code << std::dec
              << " syscalls=" << start_res.total_syscalls
              << " unimpl_nt=" << start_res.unimpl_nt_count
              << " win32k=" << start_res.win32k_count
              << " modules=" << start_res.loaded_module_count
              << " threads=" << start_res.threads_created << "\n";

    if (!sihost_res.terminated || sihost_res.exit_code != 0 || sihost_res.unimpl_nt_count != 0) {
        std::cerr << "FAIL: sihost.exe did not exit cleanly with 0 unimplemented NT syscalls\n";
        return 1;
    }
    return 0;
}
