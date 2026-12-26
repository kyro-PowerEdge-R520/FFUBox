#include "ffubox/nt32/win32k.h"
#include "ffubox/logger.h"

#include <cstring>
#include <iomanip>
#include <sstream>
#include <vector>

namespace ffubox::nt32 {

namespace {

constexpr uint32_t kSharedInfoRegionSize = 0x10000u; // 64KB

// Known W10M 10586 ARMNT win32k SSNs discovered dynamically via MinUser/GDI32/dcomp probes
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

    shared_info_ready_ = true;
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
