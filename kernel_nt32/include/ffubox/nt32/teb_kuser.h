#pragma once

#include "ffubox/types.h"

#include <cstdint>

namespace ffubox::nt32 {

constexpr GuestAddr kProcessEnvBase    = 0x7FFDB000u; // 4KB process environment block
constexpr GuestAddr kProcessParamsBase = 0x7FFDC000u;
constexpr GuestAddr kApiSetMapBase     = 0x7FFB0000u; // 0x7FFB0000..0x7FFC4000
constexpr GuestAddr kNlsTablesBase     = 0x7FF40000u; // 0x7FF40000..0x7FFA0000 (3 x 128KB slots)
constexpr GuestAddr kLocaleNlsBase     = 0x7FE80000u; // Real locale.nls (~775KB -> 0x7FE80000..0x7FF3E000)
constexpr GuestAddr kSharedSectionBase = 0x7FD00000u; // 64KB+ \Windows\SharedSection

#pragma pack(push, 1)

struct UnicodeString32 {
    uint16_t Length;
    uint16_t MaximumLength;
    GuestAddr Buffer;
};

struct NtTib32 {
    GuestAddr ExceptionList;      // +0x00
    GuestAddr StackBase;          // +0x04
    GuestAddr StackLimit;         // +0x08
    GuestAddr SubSystemTib;       // +0x0C
    GuestAddr FiberData;          // +0x10
    GuestAddr ArbitraryUserPtr;   // +0x14
    GuestAddr Self;               // +0x18 (points to TEB base)
};

struct Teb32 {
    NtTib32   NtTib;                    // +0x00
    GuestAddr EnvironmentPointer;       // +0x1C
    uint32_t  ClientIdUniqueProcess;    // +0x20
    uint32_t  ClientIdUniqueThread;     // +0x24
    GuestAddr ActiveRpcHandle;          // +0x28
    GuestAddr ThreadLocalStoragePointer;// +0x2C
    GuestAddr ProcessEnvironmentBlock;  // +0x30
    uint32_t  LastErrorValue;           // +0x34
    uint32_t  CountOfOwnedCriticalSections; // +0x38
    uint8_t   Pad[0x100 - 0x3C];
};

// Exact Windows 10 32-bit PEB key offsets (subset up to 0x280 bytes)
struct Peb32 {
    uint8_t   InheritedAddressSpace;    // +0x00
    uint8_t   ReadImageFileExecOptions; // +0x01
    uint8_t   BeingDebugged;            // +0x02
    uint8_t   BitField;                 // +0x03
    GuestAddr Mutant;                   // +0x04
    GuestAddr ImageBaseAddress;         // +0x08
    GuestAddr Ldr;                      // +0x0C
    GuestAddr ProcessParameters;        // +0x10
    GuestAddr SubSystemData;            // +0x14
    GuestAddr ProcessHeap;              // +0x18
    GuestAddr FastPebLock;              // +0x1C
    uint8_t   Pad20[0x38 - 0x20];
    GuestAddr ApiSetMap;                // +0x38
    uint8_t   Pad3C[0x50 - 0x3C];
    GuestAddr ReadOnlySharedMemoryBase; // +0x50
    GuestAddr ReadOnlyStaticServerData; // +0x54 (PVOID* array indexed by server DLL ID)
    GuestAddr AnsiCodePageData;         // +0x58
    GuestAddr OemCodePageData;          // +0x5C
    GuestAddr UnicodeCaseTableData;     // +0x60
    uint32_t  NumberOfProcessors;       // +0x64
    uint32_t  NtGlobalFlag;             // +0x68
    uint8_t   Pad6C[0xA4 - 0x6C];
    uint32_t  OSMajorVersion;           // +0xA4
    uint32_t  OSMinorVersion;           // +0xA8
    uint16_t  OSBuildNumber;            // +0xAC
    uint16_t  OSCSDVersion;             // +0xAE
    uint32_t  OSPlatformId;             // +0xB0 (2 = VER_PLATFORM_WIN32_NT)
    uint32_t  ImageSubsystem;           // +0xB4 (3 = CONSOLE)
    uint32_t  ImageSubsystemMajor;      // +0xB8
    uint32_t  ImageSubsystemMinor;      // +0xBC
    uint8_t   PadC0[0xF0 - 0xC0];
    uint32_t  SessionId;                // +0xF0 (1)
    uint8_t   PadF4[0x280 - 0xF4];
};

static_assert(offsetof(Peb32, ImageBaseAddress) == 0x08, "PEB.ImageBaseAddress offset");
static_assert(offsetof(Peb32, ProcessParameters) == 0x10, "PEB.ProcessParameters offset");
static_assert(offsetof(Peb32, ApiSetMap) == 0x38, "PEB.ApiSetMap offset");
static_assert(offsetof(Peb32, ReadOnlySharedMemoryBase) == 0x50, "PEB.ReadOnlySharedMemoryBase offset");
static_assert(offsetof(Peb32, ReadOnlyStaticServerData) == 0x54, "PEB.ReadOnlyStaticServerData offset");
static_assert(offsetof(Peb32, NumberOfProcessors) == 0x64, "PEB.NumberOfProcessors offset");
static_assert(offsetof(Peb32, OSMajorVersion) == 0xA4, "PEB.OSMajorVersion offset");
static_assert(offsetof(Peb32, OSBuildNumber) == 0xAC, "PEB.OSBuildNumber offset");
static_assert(offsetof(Peb32, OSPlatformId) == 0xB0, "PEB.OSPlatformId offset");
static_assert(offsetof(Peb32, SessionId) == 0xF0, "PEB.SessionId offset");

struct RtlUserProcessParameters32 {
    uint32_t MaximumLength;             // +0x00
    uint32_t Length;                    // +0x04
    uint32_t Flags;                     // +0x08 (1 = NORMALIZED)
    uint32_t DebugFlags;                // +0x0C
    GuestAddr ConsoleHandle;            // +0x10
    uint32_t ConsoleFlags;              // +0x14
    GuestAddr StandardInput;            // +0x18
    GuestAddr StandardOutput;           // +0x1C
    GuestAddr StandardError;            // +0x20
    UnicodeString32 CurrentDirectoryDosPath; // +0x24
    GuestAddr CurrentDirectoryHandle;   // +0x2C
    UnicodeString32 DllPath;            // +0x30
    UnicodeString32 ImagePathName;      // +0x38
    UnicodeString32 CommandLine;        // +0x40
    GuestAddr Environment;              // +0x48
};

static_assert(offsetof(RtlUserProcessParameters32, ConsoleHandle) == 0x10, "PP.ConsoleHandle offset");
static_assert(offsetof(RtlUserProcessParameters32, ConsoleFlags) == 0x14, "PP.ConsoleFlags offset");
static_assert(offsetof(RtlUserProcessParameters32, StandardInput) == 0x18, "PP.StandardInput offset");
static_assert(offsetof(RtlUserProcessParameters32, StandardOutput) == 0x1C, "PP.StandardOutput offset");
static_assert(offsetof(RtlUserProcessParameters32, StandardError) == 0x20, "PP.StandardError offset");
static_assert(offsetof(RtlUserProcessParameters32, CurrentDirectoryDosPath) == 0x24, "PP.CurrentDirectoryDosPath offset");
static_assert(offsetof(RtlUserProcessParameters32, CurrentDirectoryHandle) == 0x2C, "PP.CurrentDirectoryHandle offset");
static_assert(offsetof(RtlUserProcessParameters32, DllPath) == 0x30, "PP.DllPath offset");
static_assert(offsetof(RtlUserProcessParameters32, ImagePathName) == 0x38, "PP.ImagePathName offset");
static_assert(offsetof(RtlUserProcessParameters32, CommandLine) == 0x40, "PP.CommandLine offset");
static_assert(offsetof(RtlUserProcessParameters32, Environment) == 0x48, "PP.Environment offset");

struct KuserSharedData32 {
    uint32_t TickCountLowDeprecated;    // +0x000
    uint32_t TickCountMultiplier;       // +0x004
    uint32_t InterruptTimeLow;          // +0x008
    uint32_t InterruptTimeHigh1;        // +0x00C
    uint32_t InterruptTimeHigh2;        // +0x010
    uint32_t SystemTimeLow;             // +0x014
    uint32_t SystemTimeHigh1;           // +0x018
    uint32_t SystemTimeHigh2;           // +0x01C
    uint32_t TimeZoneBiasLow;           // +0x020
    uint32_t TimeZoneBiasHigh1;         // +0x024
    uint32_t TimeZoneBiasHigh2;         // +0x028
    uint16_t ImageNumberLow;            // +0x02C (0x01C4 ARMNT)
    uint16_t ImageNumberHigh;           // +0x02E
    uint16_t NtSystemRoot[260];         // +0x030 (L"C:\\Windows")
    uint32_t MaxStackTraceDepth;        // +0x238
    uint32_t CryptoExponent;            // +0x23C
    uint32_t TimeZoneId;                // +0x240
    uint32_t LargePageMinimum;          // +0x244
    uint32_t AitSamplingValue;          // +0x248
    uint32_t AppCompatFlag;             // +0x24C
    uint64_t RNGSeedVersion;            // +0x250
    uint32_t GlobalValidationRunlevel;  // +0x258
    int32_t  TimeZoneBiasStamp;         // +0x25C
    uint32_t NtBuildNumber;             // +0x260
    uint32_t NtProductType;             // +0x264 (1 = WinNt)
    uint8_t  ProductTypeIsValid;        // +0x268
    uint8_t  Reserved0;                 // +0x269
    uint16_t NativeProcessorArchitecture; // +0x26A (5 = ARM)
    uint32_t NtMajorVersion;            // +0x26C
    uint32_t NtMinorVersion;            // +0x270
    uint8_t  ProcessorFeatures[64];     // +0x274
    uint32_t Reserved1;                 // +0x2B4
    uint32_t Reserved3;                 // +0x2B8
    uint32_t TimeSlip;                  // +0x2BC
    uint32_t AlternativeArchitecture;   // +0x2C0
    uint32_t BootId;                    // +0x2C4
    uint64_t SystemExpirationDate;      // +0x2C8
    uint32_t SuiteMask;                 // +0x2D0
    uint8_t  KdDebuggerEnabled;         // +0x2D4
    uint8_t  MitigationPolicies;        // +0x2D5
    uint8_t  Reserved6[2];              // +0x2D6
    uint32_t ActiveConsoleId;           // +0x2D8
    uint32_t DismountCount;             // +0x2DC
    uint32_t ComPlusPackage;            // +0x2E0
    uint32_t LastSystemRITEventTickCount; // +0x2E4
    uint32_t NumberOfPhysicalPages;     // +0x2E8
    uint8_t  SafeBootMode;              // +0x2EC
    uint8_t  VirtualizationFlags;       // +0x2ED
    uint8_t  Reserved12[2];             // +0x2EE
    uint32_t SharedDataFlags;           // +0x2F0
    uint32_t DataFlagsPad[1];           // +0x2F4
    uint64_t TestRetInstruction;        // +0x2F8
    uint64_t QpcFrequency;              // +0x300
    uint32_t SystemCall;                // +0x308
    uint32_t SystemCallPad0;            // +0x30C
    uint64_t SystemCallPad[2];          // +0x310
    uint64_t TickCountQuad;             // +0x320
    uint8_t  Pad328[0x400 - 0x328];
};

static_assert(offsetof(KuserSharedData32, NtSystemRoot) == 0x030, "KUSER.NtSystemRoot offset");
static_assert(offsetof(KuserSharedData32, NtBuildNumber) == 0x260, "KUSER.NtBuildNumber offset");
static_assert(offsetof(KuserSharedData32, NtProductType) == 0x264, "KUSER.NtProductType offset");
static_assert(offsetof(KuserSharedData32, NtMajorVersion) == 0x26C, "KUSER.NtMajorVersion offset");
static_assert(offsetof(KuserSharedData32, NtMinorVersion) == 0x270, "KUSER.NtMinorVersion offset");

// Simplified Windows ARMNT CONTEXT (0x1A0 bytes) passed to LdrInitializeThunk(PCONTEXT, BaseOfNtdll)
struct ArmntContext32 {
    uint32_t ContextFlags; // +0x00 (0x00200007 = CONTEXT_ARM | CONTROL | INTEGER)
    uint32_t R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11, R12;
    uint32_t Sp;
    uint32_t Lr;
    uint32_t Pc;
    uint32_t Cpsr;
    uint32_t Fpscr;
    uint32_t Padding;
    uint64_t D[32];
    uint32_t Bvr[8];
    uint32_t Bcr[8];
    uint32_t Wvr[1];
    uint32_t Wcr[1];
    uint32_t Padding2[2];
};

#pragma pack(pop)

} // namespace ffubox::nt32
