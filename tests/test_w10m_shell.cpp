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

    // Phase 5A: Opt-in HLE export hooks ONLY for StartHost.exe (sihost remains untouched)
    if (label == "starthost") {
        // Synthetic CoreUI / WinIDManager / DXGI / D3D11 COM object pool at 0x7FD00000
        constexpr GuestAddr kFakeComPoolBase = 0x7FD00000u;
        arena.ReserveAndCommit(kFakeComPoolBase, 0x10000u, kPageRead | kPageWrite | kPageExec);
        auto next_com_off = std::make_shared<uint32_t>(0x1000u);
        auto v28_count = std::make_shared<std::atomic<uint32_t>>(0);
        auto v21_count = std::make_shared<std::atomic<uint32_t>>(0);
        thunks.EnableDll("hle_com.dll");
        std::function<GuestAddr(const char*, uint32_t)> make_fake_com_obj =
            [&arena, &thunks, next_com_off, v28_count, v21_count](const char* tag, uint32_t num_slots) -> GuestAddr {
            const GuestAddr obj_va = kFakeComPoolBase + *next_com_off;
            const GuestAddr vtbl_va = obj_va + 0x100u;
            *next_com_off += 0x400u;
            arena.WriteValue(obj_va, vtbl_va);
            for (uint32_t slot = 0; slot < num_slots; ++slot) {
                const std::string sym = std::string(tag) + "_slot" + std::to_string(slot);
                thunks.RegisterThunkAndGetId(
                    "hle_com.dll", sym, [tag, slot, v28_count, v21_count](ThunkCallContext& tc) {
                        const bool is_v28 = (std::strcmp(tag, "ICoreUI") == 0 && slot == 28);
                        const bool is_v21 = (std::strcmp(tag, "ICoreUI") == 0 && slot == 21);
                        const uint32_t c28 = is_v28 ? ++(*v28_count) : 0;
                        const uint32_t c21 = is_v21 ? ++(*v21_count) : 0;
                        const bool log_it = (!is_v28 || c28 <= 5) && (!is_v21 || c21 <= 5);
                        if (log_it) {
                            std::ostringstream oss;
                            oss << "[HLE-COM] " << tag << "::vtable[" << slot << "]("
                                << "this=0x" << std::hex << tc.ReadArgU32(0)
                                << ", a1=0x" << tc.ReadArgU32(1)
                                << ", a2=0x" << tc.ReadArgU32(2)
                                << ", a3=0x" << tc.ReadArgU32(3)
                                << ", lr=0x" << tc.Cpu().Lr() << ")";
                            Logger::Instance().Log(LogTag::THUNK, oss.str());
                            std::fprintf(stderr, "  %s\n", oss.str().c_str());
                        }
                        if (is_v21) {
                            // UIXn.dll+0x10a00 passes an out-pointer in arg4 ([sp]) and writes
                            // fields at +0x00, +0x04, +0x08, +0x0C of the returned struct.
                            const GuestAddr out_ptr = tc.ReadArgU32(4);
                            if (out_ptr != 0) {
                                constexpr GuestAddr kTaskBuf = 0x7FD0E000u;
                                tc.Arena().WriteValue(out_ptr, kTaskBuf);
                            }
                            tc.SetReturnU32(0);
                        } else if (is_v28) {
                            // SpContextRun calls ICoreUI::vtable[28] as the main UI message pump.
                            if (c28 >= 5) {
                                tc.SetReturnU32(0x80004004u); // E_ABORT: end probe loop cleanly
                            } else {
                                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                                tc.SetReturnU32(0);
                            }
                        } else if (slot == 1) {
                            tc.SetReturnU32(2); // AddRef
                        } else if (slot == 2) {
                            tc.SetReturnU32(1); // Release
                        } else if (slot == 0) {
                            tc.SetReturnU32(0x80004002u); // QueryInterface -> E_NOINTERFACE
                        } else {
                            tc.SetReturnU32(0); // S_OK
                        }
                    });
                const GuestAddr stub = thunks.GetOrCreateStub("hle_com.dll", sym);
                arena.WriteValue(vtbl_va + slot * 4u, stub);
            }
            return obj_va;
        };

        auto& hle = kernel.HlePatcher();

        hle.RegisterExportHook("CoreMessaging.dll", "CoreUICreate", [&kernel, make_fake_com_obj](ThunkCallContext& tc) {
            const uint32_t r0 = tc.ReadArgU32(0);
            const uint32_t r1 = tc.ReadArgU32(1);
            const uint32_t r2 = tc.ReadArgU32(2);
            const uint32_t r3 = tc.ReadArgU32(3);
            const GuestAddr fake = make_fake_com_obj("ICoreUI", 32);
            if (r0 != 0) {
                tc.Arena().WriteValue(r0, fake);
            }
            std::ostringstream oss;
            oss << "[HLE] CoreMessaging.dll!CoreUICreate("
                << "out=0x" << std::hex << r0
                << ", a1=0x" << r1 << ", a2=0x" << r2 << ", a3=0x" << r3
                << ", lr=" << kernel.SymbolizeAddress(tc.Cpu().Lr())
                << ") -> fake=0x" << fake << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(0); // S_OK
        });

        hle.RegisterExportHook("CoreMessaging.dll", "CoreUICreateClientWindowIDManager", [&kernel, make_fake_com_obj](ThunkCallContext& tc) {
            const uint32_t r0 = tc.ReadArgU32(0);
            const GuestAddr fake = make_fake_com_obj("IWindowIDMgr", 16);
            if (r0 != 0) {
                tc.Arena().WriteValue(r0, fake);
            }
            std::ostringstream oss;
            oss << "[HLE] CoreMessaging.dll!CoreUICreateClientWindowIDManager(out=0x"
                << std::hex << r0 << ", lr=" << kernel.SymbolizeAddress(tc.Cpu().Lr())
                << ") -> fake=0x" << fake << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(0);
        });

        for (const char* comp_fn : {"CoreUIClientCreate", "CoreUIFactoryCreate", "CoreUIServerCreate"}) {
            hle.RegisterExportHook("CoreUIComponents.dll", comp_fn, [&kernel, make_fake_com_obj, comp_fn](ThunkCallContext& tc) {
                const uint32_t r0 = tc.ReadArgU32(0);
                const GuestAddr fake = make_fake_com_obj(comp_fn, 32);
                if (r0 != 0) {
                    tc.Arena().WriteValue(r0, fake);
                }
                std::ostringstream oss;
                oss << "[HLE] CoreUIComponents.dll!" << comp_fn << "(out=0x"
                    << std::hex << r0 << ", a1=0x" << tc.ReadArgU32(1)
                    << ", lr=" << kernel.SymbolizeAddress(tc.Cpu().Lr())
                    << ") -> fake=0x" << fake << " (S_OK)";
                Logger::Instance().Log(LogTag::THUNK, oss.str());
                std::fprintf(stderr, "  %s\n", oss.str().c_str());
                tc.SetReturnU32(0);
            });
        }

        hle.RegisterExportHook("dwmmobile.dll", "InitializeBridgedDWM", [&kernel](ThunkCallContext& tc) {
            std::ostringstream oss;
            oss << "[HLE] dwmmobile.dll!InitializeBridgedDWM("
                << "a0=0x" << std::hex << tc.ReadArgU32(0)
                << ", a1=0x" << tc.ReadArgU32(1)
                << ", a2=0x" << tc.ReadArgU32(2)
                << ", a3=0x" << tc.ReadArgU32(3)
                << ", lr=" << kernel.SymbolizeAddress(tc.Cpu().Lr()) << ") -> S_OK";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(0);
        });

        hle.RegisterExportHook("dxgi.dll", "CreateDXGIFactory1", [&kernel, make_fake_com_obj](ThunkCallContext& tc) {
            const GuestAddr riid_ptr = tc.ReadArgU32(0);
            const GuestAddr pp_factory = tc.ReadArgU32(1);
            const GuestAddr fake = make_fake_com_obj("IDXGIFactory1", 20);
            if (pp_factory != 0) tc.Arena().WriteValue(pp_factory, fake);
            std::ostringstream oss;
            oss << "[HLE] dxgi.dll!CreateDXGIFactory1(riid=0x" << std::hex << riid_ptr
                << ", ppFactory=0x" << pp_factory
                << ", lr=" << kernel.SymbolizeAddress(tc.Cpu().Lr())
                << ") -> fake=0x" << fake << " (S_OK)";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(0);
        });

        hle.RegisterExportHook("d3d11.dll", "D3D11CreateDevice", [&kernel, make_fake_com_obj](ThunkCallContext& tc) {
            const uint32_t adapter = tc.ReadArgU32(0);
            const uint32_t driver_type = tc.ReadArgU32(1);
            const uint32_t software = tc.ReadArgU32(2);
            const uint32_t flags = tc.ReadArgU32(3);
            const uint32_t fl_ptr = tc.ReadArgU32(4);
            const uint32_t fl_count = tc.ReadArgU32(5);
            const uint32_t sdk_ver = tc.ReadArgU32(6);
            const uint32_t pp_dev = tc.ReadArgU32(7);
            const uint32_t p_fl = tc.ReadArgU32(8);
            const uint32_t pp_ctx = tc.ReadArgU32(9);
            std::ostringstream oss;
            oss << "[HLE] d3d11.dll!D3D11CreateDevice(adapter=0x" << std::hex << adapter
                << ", driverType=" << std::dec << driver_type
                << ", sw=0x" << std::hex << software
                << ", flags=0x" << flags
                << ", sdkVer=" << std::dec << sdk_ver
                << ", flCount=" << fl_count;
            if (fl_ptr != 0 && fl_count > 0 && fl_count <= 16) {
                oss << " levels=[";
                for (uint32_t i = 0; i < fl_count; ++i) {
                    uint32_t fl = 0;
                    tc.Arena().ReadValue(fl_ptr + i * 4u, fl);
                    if (i) oss << ",";
                    oss << "0x" << std::hex << fl;
                }
                oss << "]";
            }
            const GuestAddr fake_dev = make_fake_com_obj("ID3D11Device", 48);
            const GuestAddr fake_ctx = make_fake_com_obj("ID3D11DeviceContext", 64);
            if (pp_dev != 0) tc.Arena().WriteValue(pp_dev, fake_dev);
            if (pp_ctx != 0) tc.Arena().WriteValue(pp_ctx, fake_ctx);
            if (p_fl != 0) tc.Arena().WriteValue(p_fl, 0xB000u); // D3D_FEATURE_LEVEL_11_0
            oss << ", lr=" << kernel.SymbolizeAddress(tc.Cpu().Lr()) << ") -> S_OK";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(0);
        });

        hle.RegisterExportHook("d3d11.dll", "D3D11CreateDeviceAndSwapChain", [&kernel, make_fake_com_obj](ThunkCallContext& tc) {
            const uint32_t adapter = tc.ReadArgU32(0);
            const uint32_t driver_type = tc.ReadArgU32(1);
            const uint32_t flags = tc.ReadArgU32(3);
            const uint32_t fl_ptr = tc.ReadArgU32(4);
            const uint32_t fl_count = tc.ReadArgU32(5);
            const uint32_t sdk_ver = tc.ReadArgU32(6);
            const uint32_t sc_desc_ptr = tc.ReadArgU32(7);
            const uint32_t pp_sc = tc.ReadArgU32(8);
            const uint32_t pp_dev = tc.ReadArgU32(9);
            const uint32_t p_fl = tc.ReadArgU32(10);
            const uint32_t pp_ctx = tc.ReadArgU32(11);
            std::ostringstream oss;
            oss << "[HLE] d3d11.dll!D3D11CreateDeviceAndSwapChain(adapter=0x" << std::hex << adapter
                << ", driverType=" << std::dec << driver_type
                << ", flags=0x" << std::hex << flags
                << ", sdkVer=" << std::dec << sdk_ver
                << ", flCount=" << fl_count;
            if (fl_ptr != 0 && fl_count > 0 && fl_count <= 16) {
                oss << " levels=[";
                for (uint32_t i = 0; i < fl_count; ++i) {
                    uint32_t fl = 0;
                    tc.Arena().ReadValue(fl_ptr + i * 4u, fl);
                    if (i) oss << ",";
                    oss << "0x" << std::hex << fl;
                }
                oss << "]";
            }
            if (sc_desc_ptr != 0) {
                uint32_t w = 0, h = 0, fmt = 0, usage = 0, buf_cnt = 0, hwnd = 0, windowed = 0;
                tc.Arena().ReadValue(sc_desc_ptr + 0x00, w);
                tc.Arena().ReadValue(sc_desc_ptr + 0x04, h);
                tc.Arena().ReadValue(sc_desc_ptr + 0x10, fmt);
                tc.Arena().ReadValue(sc_desc_ptr + 0x24, usage);
                tc.Arena().ReadValue(sc_desc_ptr + 0x28, buf_cnt);
                tc.Arena().ReadValue(sc_desc_ptr + 0x2C, hwnd);
                tc.Arena().ReadValue(sc_desc_ptr + 0x30, windowed);
                oss << " swapChain={w=" << std::dec << w << ", h=" << h
                    << ", fmt=" << fmt << ", usage=0x" << std::hex << usage
                    << ", bufCnt=" << std::dec << buf_cnt
                    << ", hwnd=0x" << std::hex << hwnd
                    << ", windowed=" << std::dec << windowed << "}";
            }
            const GuestAddr fake_sc = make_fake_com_obj("IDXGISwapChain", 20);
            const GuestAddr fake_dev = make_fake_com_obj("ID3D11Device", 48);
            const GuestAddr fake_ctx = make_fake_com_obj("ID3D11DeviceContext", 64);
            if (pp_sc != 0) tc.Arena().WriteValue(pp_sc, fake_sc);
            if (pp_dev != 0) tc.Arena().WriteValue(pp_dev, fake_dev);
            if (pp_ctx != 0) tc.Arena().WriteValue(pp_ctx, fake_ctx);
            if (p_fl != 0) tc.Arena().WriteValue(p_fl, 0xB000u);
            oss << ", lr=" << kernel.SymbolizeAddress(tc.Cpu().Lr()) << ") -> S_OK";
            Logger::Instance().Log(LogTag::THUNK, oss.str());
            std::fprintf(stderr, "  %s\n", oss.str().c_str());
            tc.SetReturnU32(0);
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

    const bool ok = kernel.ExecuteLdrInitializeThunk(ntdll_mod, exe_mod.base, exe_mod.entry_point, 100000000ULL);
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
