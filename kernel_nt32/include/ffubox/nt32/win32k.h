#pragma once

#include "ffubox/cpu_backend.h"
#include "ffubox/guest_arena.h"
#include "ffubox/types.h"

#include <cstdint>
#include <mutex>
#include <string>

namespace ffubox::nt32 {

// Minimal user-mode win32k (SSN >= 0x1000) dispatcher for Windows 10 Mobile 10586.
// In W10M 10586 (TH2), win32k syscall stubs live in MinUser.dll, GDI32.dll, and dcomp.dll
// (predating the RS1 win32u.dll split).
class Win32kSubsystem {
public:
    Win32kSubsystem() = default;

    // Ensures the guest-visible SHAREDINFO / SERVERINFO / HANDLEENTRY region is mapped.
    bool EnsureSharedInfoMapped(GuestArena& arena);

    // Dispatches a win32k syscall (SSN >= 0x1000).
    // Returns true if handled with a stub/implementation, false if unimplemented.
    // Always sets out_name (known name or empty if unknown).
    bool DispatchSyscall(uint32_t ssn,
                         CpuContext& ctx,
                         GuestArena& arena,
                         NtStatus& out_status,
                         std::string& out_name);

    GuestAddr SharedInfoVa() const { return shared_info_va_; }
    GuestAddr ServerInfoVa() const { return server_info_va_; }
    GuestAddr HandleEntriesVa() const { return handle_entries_va_; }

private:
    static uint32_t ReadArg(const CpuContext& ctx, const GuestArena& arena, uint32_t index);

    std::mutex mutex_;
    bool shared_info_ready_ = false;
    GuestAddr shared_info_va_ = 0x7FC80000u;
    GuestAddr server_info_va_ = 0x7FC81000u;
    GuestAddr handle_entries_va_ = 0x7FC82000u;
    [[maybe_unused]] uint32_t next_hwnd_ = 0x00010010u;
    [[maybe_unused]] uint32_t next_hdc_ = 0x00010020u;
};

} // namespace ffubox::nt32
