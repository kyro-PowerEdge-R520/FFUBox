#pragma once

#include <cstddef>
#include <cstdint>

namespace ffubox {

using GuestAddr = uint32_t;
using NtStatus  = uint32_t;

constexpr uint32_t kGuestPageSize       = 4096u;
constexpr uint32_t kGuestPageShift      = 12u;
constexpr uint32_t kGuestPageMask       = kGuestPageSize - 1u;
constexpr uint32_t kNtAllocGranularity  = 65536u; // 64KB MEM_RESERVE granularity
constexpr uint64_t kFullGuestArenaSize  = 0x100000000ULL; // 4GB

// Reserved guest virtual addresses (NT32 user-mode personality)
constexpr GuestAddr kThunkStubRegionBase = 0x7F000000u;
constexpr uint32_t  kThunkStubRegionSize = 0x00800000u; // 8MB

constexpr GuestAddr kTebBase             = 0x7FFDE000u;
constexpr GuestAddr kPebBase             = 0x7FFDF000u;
constexpr GuestAddr kKuserSharedDataBase = 0x7FFE0000u;

// SVC immediates
constexpr uint32_t kSvcNtSyscall   = 0x01u; // Windows ARMNT syscall: MOVW R12, #SSN; SVC #1
constexpr uint32_t kSvcHleThunk    = 0xFEu; // FFUBox native ARM64 HLE thunk trampoline
constexpr uint32_t kSvcCe7PslTrap  = 0x10u; // Reserved for CE7 personality

// Common NTSTATUS values
constexpr NtStatus STATUS_SUCCESS               = 0x00000000u;
constexpr NtStatus STATUS_UNSUCCESSFUL          = 0xC0000001u;
constexpr NtStatus STATUS_NOT_IMPLEMENTED       = 0xC0000002u;
constexpr NtStatus STATUS_ACCESS_VIOLATION      = 0xC0000005u;
constexpr NtStatus STATUS_INVALID_HANDLE        = 0xC0000008u;
constexpr NtStatus STATUS_INVALID_PARAMETER     = 0xC000000Du;
constexpr NtStatus STATUS_NO_MEMORY             = 0xC0000017u;
constexpr NtStatus STATUS_GUARD_PAGE_VIOLATION  = 0x80000001u;

// Guest 4KB page flags (independent of Android 4KB / 16KB host page size)
enum PageFlags : uint16_t {
    kPageNone      = 0,
    kPageReserved  = 1u << 0,
    kPageCommitted = 1u << 1,
    kPageRead      = 1u << 2,
    kPageWrite     = 1u << 3,
    kPageExec      = 1u << 4,
    kPageGuard     = 1u << 5,
};

inline PageFlags operator|(PageFlags a, PageFlags b) {
    return static_cast<PageFlags>(static_cast<uint16_t>(a) | static_cast<uint16_t>(b));
}
inline PageFlags operator&(PageFlags a, PageFlags b) {
    return static_cast<PageFlags>(static_cast<uint16_t>(a) & static_cast<uint16_t>(b));
}

enum class ExecutionTier : uint8_t {
    Tier1NativeAArch32       = 1,
    Tier2DynarmicJit         = 2,
    Tier2InterpreterFallback = 3,
};

inline const char* ExecutionTierName(ExecutionTier tier) {
    switch (tier) {
        case ExecutionTier::Tier1NativeAArch32:       return "Native AArch32 EL0";
        case ExecutionTier::Tier2DynarmicJit:         return "Dynarmic ARM32->ARM64 JIT";
        case ExecutionTier::Tier2InterpreterFallback: return "Thumb2BringupCpu (No-Dynarmic Fallback)";
    }
    return "Unknown";
}

enum class LogTag : uint8_t {
    PREP,
    CPU_JIT,
    LOADER,
    SYSCALL,
    UNIMPL,
    THUNK,
    REG,
    ALPC,
    WIN32K,
    D3D_VK,
    CAMERA,
    CE7,
};

inline const char* LogTagName(LogTag tag) {
    switch (tag) {
        case LogTag::PREP:    return "PREP";
        case LogTag::CPU_JIT: return "CPU_JIT";
        case LogTag::LOADER:  return "LOADER";
        case LogTag::SYSCALL: return "SYSCALL";
        case LogTag::UNIMPL:  return "UNIMPL";
        case LogTag::THUNK:   return "THUNK";
        case LogTag::REG:     return "REG";
        case LogTag::ALPC:    return "ALPC";
        case LogTag::WIN32K:  return "WIN32K";
        case LogTag::D3D_VK:  return "D3D_VK";
        case LogTag::CAMERA:  return "CAMERA";
        case LogTag::CE7:     return "CE7";
    }
    return "UNKNOWN";
}

} // namespace ffubox
