#include "ffubox/nt32/win32k.h"
#include "ffubox/logger.h"

#include <cstring>
#include <iomanip>
#include <sstream>
#include <vector>

namespace ffubox::nt32 {

namespace {

constexpr uint32_t kSharedInfoRegionSize = 0x10000u; // 64KB
constexpr uint32_t kGdiSharedTableVa     = 0x7FA00000u;
constexpr uint32_t kGdiSharedTableSize   = 0x110000u; // +0x100000 = DEVCAPS, +0x101000 = DC_ATTRs
constexpr uint32_t kPebGdiSharedTableOff = 0x94u;
constexpr uint32_t kDefaultPid           = 100u;

// Known W10M 10586 ARMNT win32k SSNs discovered dynamically via MinUser/GDI32/dcomp probes
constexpr uint32_t kSsnNtGdiDeleteObjectApp          = 0x1005u;
constexpr uint32_t kSsnNtUserEnumDisplayMonitors     = 0x100Bu;
constexpr uint32_t kSsnNtGdiOpenDCW                  = 0x1011u;
constexpr uint32_t kSsnNtUserEnumDisplaySettings     = 0x1014u;
constexpr uint32_t kSsnNtGdiGetCurrentDpiInfo         = 0x10FCu;
constexpr uint32_t kSsnNtGdiGetDeviceCaps            = 0x10FDu;
constexpr uint32_t kSsnNtGdiInit                     = 0x1102u;
constexpr uint32_t kSsnNtUserInitialize              = 0x1108u;
constexpr uint32_t kSsnNtUserSetProcessDpiAwareness  = 0x114Fu;

} // namespace

uint32_t Win32kSubsystem::ReadArg(const CpuContext& ctx, const GuestArena& arena, uint32_t index) {
    if (index < 4) {
        return ctx.r[index];
    }
    uint32_t val = 0;
    arena.ReadValue(ctx.Sp() + (index - 4) * 4u, val);
    return val;
}

bool Win32kSubsystem::EnsureSharedInfoMapped(GuestArena& arena) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shared_info_ready_) {
        return true;
    }
    if (arena.ReserveAndCommit(shared_info_va_, kSharedInfoRegionSize, kPageRead | kPageWrite) != STATUS_SUCCESS) {
        return false;
    }
    std::vector<uint8_t> zeros(kSharedInfoRegionSize, 0);
    arena.WriteDirect(shared_info_va_, zeros.data(), kSharedInfoRegionSize);

    // Populate minimal 32-bit SHAREDINFO header:
    //   +0x00: PSERVERINFO psi
    //   +0x04: PHE aheList
    //   +0x08: ULONG HeEntrySize (0x0C on 32-bit Windows)
    //   +0x0C: ULONG_PTR pDispInfo
    //   +0x10: ULONG_PTR ulSharedDelta
    const uint32_t shared_info[5] = {
        server_info_va_,
        handle_entries_va_,
        12u,
        shared_info_va_ + 0x4000u,
        0u,
    };
    arena.WriteDirect(shared_info_va_, shared_info, sizeof(shared_info));

    // Populate minimal SERVERINFO fields (zero-safe defaults, 1440x2560 RM-1085 logical bounds)
    const uint32_t srv_flags = 0;
    arena.WriteDirect(server_info_va_, &srv_flags, sizeof(srv_flags));

    // Populate minimal DISPLAYINFO (pDispInfo = shared_info_va_ + 0x4000) and primary MONITOR (+0x5000)
    const uint32_t disp_info_va = shared_info_va_ + 0x4000u;
    const uint32_t monitor_va = shared_info_va_ + 0x5000u;
    const uint32_t c_monitors = 1u;
    arena.WriteDirect(disp_info_va + 0x2Cu, &c_monitors, sizeof(c_monitors));
    arena.WriteDirect(disp_info_va + 0x30u, &monitor_va, sizeof(monitor_va)); // pMonitorPrimary
    arena.WriteDirect(disp_info_va + 0x34u, &monitor_va, sizeof(monitor_va)); // pMonitorFirst

    // Minimal MONITOR struct (RM-1085 1440x2560)
    const uint32_t hmon = 0x10001u;
    const uint32_t mon_flags = 1u;
    const int32_t rc_mon[4] = {0, 0, 1440, 2560};
    arena.WriteDirect(monitor_va + 0x00u, &hmon, sizeof(hmon));
    arena.WriteDirect(monitor_va + 0x0Cu, &mon_flags, sizeof(mon_flags));
    arena.WriteDirect(monitor_va + 0x1Cu, rc_mon, sizeof(rc_mon)); // rcMonitor
    arena.WriteDirect(monitor_va + 0x2Cu, rc_mon, sizeof(rc_mon)); // rcWork

    shared_info_ready_ = true;

    // Also map GDI shared handle table + DEVCAPS for gdi32!ModerncoreGdiInit / GetDeviceCaps
    if (arena.ReserveAndCommit(kGdiSharedTableVa, kGdiSharedTableSize, kPageRead | kPageWrite) == STATUS_SUCCESS) {
        std::vector<uint8_t> gdi_zeros(kGdiSharedTableSize, 0);
        arena.WriteDirect(kGdiSharedTableVa, gdi_zeros.data(), kGdiSharedTableSize);
        const uint32_t tbl_va = kGdiSharedTableVa;
        // Write PEB+0x94 = GdiSharedHandleTable (kPebBase = 0x7FFDF000)
        arena.WriteDirect(0x7FFDF000u + kPebGdiSharedTableOff, &tbl_va, sizeof(tbl_va));
    }

    std::ostringstream oss;
    oss << "Win32k SHAREDINFO mapped at 0x" << std::hex << shared_info_va_
        << " (psi=0x" << server_info_va_ << ", aheList=0x" << handle_entries_va_ << ")";
    Logger::Instance().Log(LogTag::WIN32K, oss.str());
    return true;
}

bool Win32kSubsystem::DispatchSyscall(uint32_t ssn,
                                      CpuContext& ctx,
                                      GuestArena& arena,
                                      NtStatus& out_status,
                                      std::string& out_name) {
    out_status = STATUS_NOT_IMPLEMENTED;
    out_name.clear();

    switch (ssn) {
        case kSsnNtGdiDeleteObjectApp: {
            out_name = "NtGdiDeleteObjectApp";
            out_status = 1u;
            return true;
        }
        case kSsnNtUserEnumDisplayMonitors: {
            out_name = "NtUserEnumDisplayMonitors";
            // NtUserEnumDisplayMonitors(hdc, lprcClip, lpfnEnum, dwData)
            // Stub returns TRUE (1); user-mode monitor callback delivery is not yet wired.
            out_status = 1u;
            return true;
        }
        case kSsnNtUserEnumDisplaySettings: {
            out_name = "NtUserEnumDisplaySettings";
            const GuestAddr p_devmode = ReadArg(ctx, arena, 2);
            if (p_devmode != 0) {
                uint8_t dm[0xDC]{};
                const uint16_t dm_size = 0xDCu;
                const uint32_t dm_fields = 0x005C0000u; // DM_BITSPERPEL|PELSWIDTH|PELSHEIGHT|DISPLAYFREQUENCY
                const uint32_t dm_bpp = 32u;
                const uint32_t dm_w = 1440u;
                const uint32_t dm_h = 2560u;
                const uint32_t dm_hz = 60u;
                std::memcpy(dm + 0x44u, &dm_size, sizeof(dm_size));
                std::memcpy(dm + 0x48u, &dm_fields, sizeof(dm_fields));
                std::memcpy(dm + 0xA8u, &dm_bpp, sizeof(dm_bpp));
                std::memcpy(dm + 0xACu, &dm_w, sizeof(dm_w));
                std::memcpy(dm + 0xB0u, &dm_h, sizeof(dm_h));
                std::memcpy(dm + 0xB8u, &dm_hz, sizeof(dm_hz));
                arena.Write(p_devmode, dm, sizeof(dm));
            }
            out_status = STATUS_SUCCESS;
            return true;
        }
        case kSsnNtGdiGetCurrentDpiInfo: {
            out_name = "NtGdiGetCurrentDpiInfo";
            const GuestAddr out_ptr = ReadArg(ctx, arena, 1);
            if (out_ptr != 0) {
                // Populate both DPI (96) and DEVICE_SCALE_FACTOR (100 = 1.0x) slots so
                // SHCore!GetScaleFactorForMonitor never returns 0 (which causes UIXn.dll
                // pixel-snapping vdiv by 0.0f -> NaN/Inf across all Visual bounds).
                const uint32_t dpi_info[8] = {
                    96u,  96u,   // +0x00, +0x04: raw/logical DPI
                    100u, 100u,  // +0x08, +0x0C: scale factor (%)
                    100u, 100u,  // +0x10, +0x14: min/max/recommended scale (%)
                    100u, 100u,  // +0x18, +0x1C: current scale (%)
                };
                arena.Write(out_ptr, dpi_info, sizeof(dpi_info));
            }
            out_status = STATUS_SUCCESS;
            return true;
        }
        case kSsnNtGdiGetDeviceCaps: {
            // RM-1085 (Lumia 950 XL): 1440x2560, 5.7" (~71x126mm), 32bpp
            out_name = "NtGdiGetDeviceCaps";
            const uint32_t index = ReadArg(ctx, arena, 1);
            uint32_t val = 0;
            switch (index) {
                case 4:  val = 71; break;   // HORZSIZE (mm)
                case 6:  val = 126; break;  // VERTSIZE (mm)
                case 8:  val = 1440; break; // HORZRES
                case 10: val = 2560; break; // VERTRES
                case 12: val = 32; break;   // BITSPIXEL
                case 14: val = 1; break;    // PLANES
                case 88: val = 96; break;   // LOGPIXELSX
                case 90: val = 96; break;   // LOGPIXELSY
                case 117: val = 2560; break;// DESKTOPVERTRES
                case 118: val = 1440; break;// DESKTOPHORZRES
                default: val = 0; break;
            }
            out_status = val;
            return true;
        }
        case kSsnNtGdiOpenDCW: {
            out_name = "NtGdiOpenDCW";
            uint32_t hdc = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                hdc = next_hdc_;
                next_hdc_ += 4u;
            }
            EnsureSharedInfoMapped(arena);
            const uint32_t idx = hdc & 0xFFFFu;
            const uint32_t upper = (hdc >> 16) & 0xFFFFu;
            if (idx < 0x1000u) {
                const GuestAddr entry_va = kGdiSharedTableVa + idx * 16u;
                const GuestAddr dc_attr_va = kGdiSharedTableVa + 0x101000u + (idx & 0xFFu) * 0x100u;
                const uint32_t pid = kDefaultPid;
                const uint16_t up16 = static_cast<uint16_t>(upper);
                const uint8_t obj_type_dc = 1u;
                arena.WriteDirect(entry_va + 0x04u, &pid, sizeof(pid));
                arena.WriteDirect(entry_va + 0x08u, &up16, sizeof(up16));
                arena.WriteDirect(entry_va + 0x0Au, &obj_type_dc, sizeof(obj_type_dc));
                arena.WriteDirect(entry_va + 0x0Cu, &dc_attr_va, sizeof(dc_attr_va));
                // Set DC_ATTR flag 0x10000 so GetDeviceCaps reads DEVCAPS at +0x100000
                const uint32_t dc_flags = 0x00010000u;
                arena.WriteDirect(dc_attr_va + 0x04u, &dc_flags, sizeof(dc_flags));
            }
            std::ostringstream oss;
            oss << "STUB win32k!NtGdiOpenDCW(SSN=0x1011, iType=" << ReadArg(ctx, arena, 3)
                << ") -> HDC=0x" << std::hex << hdc;
            Logger::Instance().Log(LogTag::WIN32K, oss.str());
            out_status = hdc;
            return true;
        }
        case kSsnNtGdiInit: {
            out_name = "NtGdiInit";
            Logger::Instance().Log(LogTag::WIN32K, "STUB win32k!NtGdiInit(SSN=0x1102) -> TRUE");
            out_status = 1u;
            return true;
        }
        case kSsnNtUserSetProcessDpiAwareness: {
            out_name = "NtUserSetProcessDpiAwareness";
            Logger::Instance().Log(LogTag::WIN32K,
                "STUB win32k!NtUserSetProcessDpiAwareness(SSN=0x114f) -> STATUS_SUCCESS");
            out_status = STATUS_SUCCESS;
            return true;
        }
        case kSsnNtUserInitialize: {
            // W10M 10586 MinUser.dll!ModerncoreUserInit (MinUser.dll+0x1a440 -> +0x1880):
            //   R0 = pVersionOrConnectInfo (stack ptr)
            //   R1 = pOutTable / callback array (MinUser.dll+0x50434)
            //   R2 = pNameOrGuid (MinUser.dll+0x35548)
            //   R3 = 0
            out_name = "NtUserInitialize";
            EnsureSharedInfoMapped(arena);
            const GuestAddr r0 = ReadArg(ctx, arena, 0);
            const GuestAddr r1 = ReadArg(ctx, arena, 1);
            const GuestAddr r2 = ReadArg(ctx, arena, 2);
            const GuestAddr r3 = ReadArg(ctx, arena, 3);
            // Populate USERCONNECT.siClient (0x11C bytes at r0 + 0x04) so MinUser.dll's
            // memcpy(&gSharedInfo, &USERCONNECT.siClient, 0x11C) gets valid pointers.
            if (r0 != 0) {
                std::vector<uint8_t> si_client(0x11Cu, 0);
                const uint32_t shared_info[5] = {
                    server_info_va_,
                    handle_entries_va_,
                    12u,
                    shared_info_va_ + 0x4000u,
                    0u,
                };
                std::memcpy(si_client.data(), shared_info, sizeof(shared_info));
                arena.Write(r0 + 0x04u, si_client.data(), static_cast<uint32_t>(si_client.size()));
            }
            std::ostringstream oss;
            oss << "STUB win32k!NtUserInitialize(SSN=0x1108, R0=0x" << std::hex << r0
                << ", R1=0x" << r1 << ", R2=0x" << r2 << ", R3=0x" << r3
                << ") -> STATUS_SUCCESS";
            Logger::Instance().Log(LogTag::WIN32K, oss.str());
            out_status = STATUS_SUCCESS;
            return true;
        }
        default: {
            std::ostringstream oss;
            oss << "UNIMPL win32k SSN=0x" << std::hex << std::setw(4) << std::setfill('0') << ssn
                << " R0=0x" << ctx.r[0] << " R1=0x" << ctx.r[1]
                << " R2=0x" << ctx.r[2] << " R3=0x" << ctx.r[3];
            Logger::Instance().Log(LogTag::WIN32K, oss.str());
            return false;
        }
    }
}

} // namespace ffubox::nt32
