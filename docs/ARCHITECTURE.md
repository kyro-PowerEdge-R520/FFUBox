# FFUBox Architecture & Low-Level Technical Specification

> **Mission:** Boot and run unmodified retail and prototype Windows 10 Mobile, Windows Phone 8 / 8.1, and Windows Phone 7 / 7.8 Lumia firmwares on unrooted Android devices using a **native user-mode kernel** paradigm — no QEMU full-system VM, no guest kernel, no MMU/chipset emulation, no root.

---

## 1. Repository & Module Architecture

```mermaid
flowchart TB
    subgraph APP["app/ (org.ffubox.app — Kotlin + JNI)"]
        UI["Metro/Pivot Live Tile Launcher\nSurfaceView + Capacitive Bar + SAF Picker"]
        NB["NativeBridge.kt"]
        UI --> NB
    end

    subgraph CORE["core/ → libffubox_core.so"]
        JNI["JNI Bridge (jni_bridge.cpp)"]
        TIER["Execution-Tier Detector\n(Tier 1 AArch32 / Tier 2 Dynarmic / Fallback)"]
        ARENA["4GB Guest Virtual Arena\n(4KB guest on 4KB/16KB host)"]
        CPU["CPU Backend\n(Dynarmic A32 / Thumb2BringupCpu / Native AArch32)"]
        THUNK["Native ARM64 HLE Thunk Registry\n(--native-thunk=d3d11,dxgi,mfplat,...)"]
        LOG["Rotating Logger (logs.log)"]
        HOST["Android Host Bridges (Phase 2/3)\nVulkan · AAudio · MediaCodec · Camera2"]
        JNI --> TIER
        TIER --> CPU
        CPU --> ARENA
        CPU --> THUNK
        THUNK --> HOST
    end

    subgraph NT32["kernel_nt32/ → libffubox_nt32.so"]
        PE["PE32 ARMNT Loader\n(relocs, IAT, ApiSetSchema, .pdata)"]
        SSN["Dynamic SSN Extractor\n(ntdll.dll / win32u.dll)"]
        NT["NT User-Mode Kernel\n(TEB/PEB/KUSER_SHARED_DATA, SVC #1, ALPC, Reg, VFS, win32k)"]
        PE --> SSN
        NT --> PE
    end

    subgraph CE7["kernel_ce7/ → libffubox_ce7.so"]
        IMGFS["XIP / IMGFS PE Reconstructor"]
        CEK["CE7 User-Mode Kernel\n(2GB space, coredll PSL, GWES)"]
        IMGFS --> CEK
    end

    subgraph PREP["tools/ffubox-prep/ → ffubox-prep CLI & lib"]
        FFU["FFU v1/v2 + GPT/NTFS/FAT Inspector"]
        WIM["WIM/ZIP Prototype Importer (stub)"]
        BIN["WP7 B000FF/IMGFS Importer (stub)"]
        PROF["Profile Manifest (profile.json)"]
        FFU --> PROF
        WIM --> PROF
        BIN --> PROF
    end

    NB --> JNI
    NT --> CORE
    CEK --> CORE
    PREP --> NT
    PREP --> CEK
```

### Shared Library Ownership

| Directory | Output | Responsibility |
| :--- | :--- | :--- |
| `core/` | `libffubox_core.so` | JNI bridge, tier auto-detection, W^X probe, 4GB guest arena, CPU backend (`Dynarmic` / `Thumb2BringupCpu`), Native ARM64 HLE thunk dispatcher, `logs.log`, and Phase 2/3 Android Vulkan/AAudio/MediaCodec/Camera2 bridges. |
| `kernel_nt32/` | `libffubox_nt32.so` | Personality 1 (WP 8.0 / 8.1 / W10M / Prototypes): `ARMNT` PE32 loader, dynamic `ntdll`/`win32u` SSN extractor, `TEB`/`PEB`/`KUSER_SHARED_DATA`, NT syscall dispatcher (`SVC #1`), and Phase 2+ subsystems (OB, Reg `regf`, ALPC, VFS, `win32k`/`dcomp`). |
| `kernel_ce7/` | `libffubox_ce7.so` | Personality 2 (WP 7 / 7.5 / 7.8): 2GB user space, `coredll` PSL trap dispatcher, `GWES`, and `IMGFS`/`XIP` PE reconstructor interface. |
| `tools/ffubox-prep/` | `ffubox-prep` + `ffubox_prep_lib` | Standalone desktop CLI & embeddable library: FFU v1/v2 parser, GPT + NTFS/FAT partition inspector, dynamic `ntdll` SSN dumper, built-in Lumia hardware profile templates, and `profile.json` generator. |
| `app/` | `org.ffubox.app` | Android host app (Kotlin + JNI) with Metro/Pivot Live Tile launcher, `SurfaceView`, capacitive Back/Start/Search bar, hardware button bindings, and SAF firmware picker. |

---

## 2. Low-Level Technical Specification

### 2.1 4GB Guest Memory Arena & 4KB-on-16KB Host Page Strategy

Windows Phone 7/8/8.1/W10M binaries are 32-bit ARM with a 4GB virtual address space (user range `0x00010000`–`0x7FFF0000` for NT32; 2GB `0x00010000`–`0x7FFFFFFF` for CE7). Modern Android kernels (Android 15/16+ on Armv9) increasingly use **16KB host pages** (`sysconf(_SC_PAGESIZE) == 16384`).

FFUBox decouples guest virtual memory semantics completely from the host page size:

1. **Contiguous 4GB Virtual Reservation:**
   - At arena initialization, `GuestArena::Initialize()` reserves a contiguous 4GB (`0x100000000ULL`) region via:
     ```cpp
     mmap(nullptr, 0x100000000ULL, PROT_NONE,
          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
     ```
   - On `arm64`, user VA space is 39–48 bits (512GB–256TB), so a single `PROT_NONE` 4GB reservation consumes zero physical RAM and enables **Dynarmic fastmem direct-offset addressing**:
     $$\text{host\_ptr} = \text{arena\_base} + \text{guest\_va}$$
   - If the OS denies a full 4GB reservation (e.g., constrained virtual address ulimit), `GuestArena` logs a warning and gracefully falls back to a 2GB or configurable arena size.

2. **Software Page Table (1,048,576 × 4KB Entries):**
   - `GuestArena` maintains a flat array of `uint16_t` page state descriptors indexed by `guest_va >> 12`:
     - Bit flags: `kPageReserved`, `kPageCommitted`, `kPageRead`, `kPageWrite`, `kPageExec`, `kPageGuard`.
   - **64KB NT Allocation Granularity:** `Reserve(addr, size)` aligns addresses down/up to `64KB` (`0x10000`), matching Windows `VirtualAlloc(MEM_RESERVE)`.
   - **4KB Commit/Protect Granularity:** `Commit(addr, size, prot)` and `Protect(addr, size, prot)` operate strictly on `4KB` (`0x1000`) guest pages.

3. **4KB-on-16KB Host Page Coalescing:**
   - When `host_page_size_ > 4096` (e.g., 16KB = 4 guest pages per host page), `ApplyHostProtect(guest_start, guest_end)`:
     - Aligns the affected range to `host_page_size_`.
     - Computes the **union** of `PROT_READ | PROT_WRITE | PROT_EXEC` across all committed, non-guard 4KB guest pages sharing that host page.
     - Issues `mprotect()` on the host page with that union mask.
   - **Strict Software Enforcement:** Guard pages (`kPageGuard`) and sub-host-page `PROT_NONE`/read-only boundaries are enforced identically via:
     - `GuestArena::Read*` / `Write*` / `Translate` software checks (returning fault status on guard or unpermitted access).
     - Dynarmic `UserCallbacks::Memory*` hooks for unmapped/guarded pages (fastmem miss → slow path fault check → NT `STATUS_GUARD_PAGE_VIOLATION` / `STATUS_ACCESS_VIOLATION`).

4. **W^X Compliance Probe (Android 12–16+):**
   - `DetectHostCapabilities()` tests both `mmap(PROT_READ|PROT_WRITE)` → `mprotect(PROT_READ|PROT_EXEC)` and (on Linux/Android) dual-mapped `memfd_create` RW/RX alias feasibility during startup pre-flight.
   - Tier 2 Dynarmic automatically selects the supported code cache allocation strategy (`RW→RX` transition or dual-mapped RW/RX alias).

### 2.2 `ARMNT` (`Thumb-2`) `SVC #1` + `R12` Dynamic SSN Extraction & `TPIDRURW` TEB

All Windows Phone 8 / 8.1 / Windows 10 Mobile binaries target `IMAGE_FILE_MACHINE_ARMNT` (`0x01C4`): **Thumb-2 only (`CPSR.T = 1`)**.

#### Syscall ABI & Dynamic SSN Discovery
- Windows ARM32 system call stubs in `ntdll.dll` and `win32u.dll` use:
  ```asm
  MOVW  R12, #<SSN>   ; 32-bit Thumb-2: hw1 = F240..F6CF, hw2 = 0C00..7CFF
  SVC   #1            ; 16-bit Thumb-1: DF01
  BX    LR            ; 16-bit Thumb-1: 4770
  ```
  (Older/compact stubs with SSN < 256 or modified-immediate encodings may also use `MOV.W R12, #imm` (`hw1 & 0xFBFF == 0xF04F`) or `MOVS R12, #imm8`.)
- **Never hardcode SSNs:** `kernel_nt32/src/ssn_extractor.cpp` parses the guest's actual `ntdll.dll` and `win32u.dll` Export Directories, maps each `Nt*` / `Zw*` export RVA through PE section headers to file bytes, decodes the Thumb-2 immediate loaded into `R12`, verifies the following `SVC #1` (`0xDF01`), and builds exact `ssn → name` and `name → ssn` maps per OS build (8.0, 8.1, 10586, 14393, 15254, 16236, prototypes).
- Unimplemented syscalls emit a deterministic diagnostic line via `Logger::LogUnimplementedSyscall`:
  ```text
  [PROFILE][PID:TID] UNIMPL SSN=0xXXXX Name=<resolved_from_ntdll> GuestPC=0x... Caller=<mod+rva> R0..R3=(0x..., 0x..., 0x..., 0x...)
  ```

#### `TPIDRURW` TEB & Fixed NT Pages
| Guest Address | Size | Structure |
| :--- | :--- | :--- |
| `0x7FFDE000` | 4 KB | **TEB** (`NT_TIB` at `+0x00`, `ExceptionList` at `+0x00`, `StackBase` `+0x04`, `StackLimit` `+0x08`, `Self` `+0x18`, `ClientId` `+0x20`, `PEB*` `+0x30`, `LastErrorValue` `+0x34`). |
| `0x7FFDF000` | 4 KB | **PEB** (`BeingDebugged` `+0x02`, `ImageBaseAddress` `+0x08`, `Ldr` `+0x0C`, `ProcessParameters` `+0x10`, `ProcessHeap` `+0x18`, OS version fields). |
| `0x7FFE0000` | 4 KB | **`KUSER_SHARED_DATA`** (read-only to guest; `TickCountMultiplier`, `SystemTime`, `NtMajorVersion`, `NtMinorVersion`, `NtBuildNumber`, `ProcessorFeatures`). |
| `0x7F000000` | 8 MB | **HLE Native Thunk Trampoline Region** (executable stubs emitting `MOVW R12, #thunk_id; SVC #0xFE; BX LR`). |

- Guest code reads the TEB pointer via:
  ```asm
  MRC p15, 0, Rt, c13, c0, 2   ; ARM/Thumb-2 encoding: 0xEE1D RtF50 (read TPIDRURW)
  ```
- **Tier 2 (`Dynarmic`):** Handled via a `Coprocessor` implementation registered for `CP15` (`CRn=13, opc1=0, CRm=0, opc2=2`) returning `cpu.tpidrurw`.
- **Tier 1 (`Native AArch32`):** Bound directly to the kernel TLS register via `set_tls` / `TPIDRURW` inside the `armeabi-v7a` worker process.

### 2.3 Native ARM64 DLL Thunking ABI Bridge (ARM32 AAPCS-VFP ↔ ARM64 Host C++)

High-cost guest libraries (`d3d11.dll`, `dxgi.dll`, `dcomp.dll`, `d2d1.dll`, `mfplat.dll`, `bcrypt.dll`, codecs, Lumia Camera HAL) bypass JIT execution via the **Native Thunk Registry**:

1. **IAT Redirection at Load Time:**
   - When `PeLoader` resolves an import `<dll>!<symbol>`:
     - If `<dll>` is enabled in `ThunkRegistry` (controlled via `--native-thunk=d3d11,dxgi,mfplat`), `ThunkRegistry::GetOrCreateStub(dll, symbol)` allocates a 10-byte stub inside `0x7F000000`:
       ```asm
       MOVW R12, #<thunk_id>   ; 32-bit Thumb-2
       SVC  #0xFE              ; FFUBox HLE thunk trap (distinct from NT SVC #1)
       BX   LR                 ; Return to guest caller
       ```
     - The guest IAT slot receives `stub_addr | 1` (Thumb interworking bit set).
   - If the DLL is disabled (for accuracy/differential debugging), `PeLoader` loads and binds the original unmodified 32-bit guest DLL.

2. **ARM32 AAPCS-VFP ↔ ARM64 C++ Marshaling (`ThunkCallContext`):**
   - **Integer / pointer arguments:**
     - Arg `0..3` → `cpu.r[0..3]`.
     - Arg `N ≥ 4` → guest stack `*(uint32_t*)(arena_base + cpu.r[13] + (N - 4) * 4)`.
     - 32-bit guest pointers are validated against `GuestArena` and translated to host `void*` (`arena_base + guest_va`) with bounds checks.
     - COM interface `this` pointers (`IUnknown*`, `ID3D11Device*`) are passed as Arg `0` (matching ARM32 Microsoft C++ `__thiscall` == AAPCS).
   - **Floating-point / VFP arguments (AAPCS-VFP hard-float):**
     - `float` args → `S0..S15` (`cpu.vfp_s[i]`).
     - `double` args → `D0..D7` (`cpu.vfp_d[i]`).
   - **Return values:**
     - 32-bit integer / `HRESULT` / `NTSTATUS` / guest pointer → `cpu.r[0]`.
     - 64-bit integer → `cpu.r[0]` (low), `cpu.r[1]` (high).
     - `float` / `double` → `S0` / `D0`.
   - **Caller-preserved invariant:** Host thunk dispatcher restores no guest volatile registers beyond AAPCS expectations; `R4–R11` and `SP` (`R13`) remain untouched, and `BX LR` returns cleanly to the guest caller.

---

## 3. Execution-Tier Auto-Selection

| Tier | Host Condition | Guest Execution | Syscall / Thunk Interception |
| :--- | :--- | :--- | :--- |
| **Tier 1** | `armeabi-v7a` worker on AArch32-EL0-capable SoC | Native hardware ARMv7/Thumb-2 EL0 (zero JIT) | `seccomp(SECCOMP_RET_TRAP)` + `SIGSYS` + `ntdll` stub patching |
| **Tier 2** | `arm64-v8a` only SoC (SD 8 Gen 3 / 8 Elite / Armv9) | `Dynarmic` A32 → AArch64 user-mode JIT + 4GB fastmem | `CallSVC` (`SVC #1` NT, `SVC #0xFE` HLE thunk) + CP15 callback |
| **Tier 2 Fallback** | Host builds without Dynarmic (e.g., macOS CI bring-up) | `Thumb2BringupCpu` lightweight Thumb-2 interpreter | Same `SyscallHandler` & `ThunkRegistry` interfaces |
| **Tier 3** | Always on (per-DLL toggleable) | Native ARM64 C++ / Vulkan / MediaCodec / AAudio / Camera2 | `SVC #0xFE` HLE trampoline stubs |

---

## 4. Incremental Bring-Up Roadmap

- **Phase 0 (Implemented Starter + Verified):** `ffubox-prep` FFU v1/v2 + GPT/NTFS/FAT inspector, `ntdll.dll`/`win32u.dll` dynamic SSN extractor, Lumia hardware profile manifests (`profile.json`).
- **Phase 1 (Implemented Starter + Verified):** `libffubox_core.so` (tier detect, W^X check, `logs.log`, 4GB `GuestArena` with 4KB-on-16KB tracking, `ThunkRegistry`, `Dynarmic` adapter + `Thumb2BringupCpu`) and `libffubox_nt32.so` (`ARMNT` PE32 loader, `TEB`/`PEB`/`KUSER_SHARED_DATA`, `SVC #1` dispatch, `UNIMPL` logging).
- **Phase 2 (Next):** `ApiSetSchema` v2/v4/v6 resolver, `.pdata`/`.xdata` SEH unwind, ALPC, `regf` hive parser + write overlay, case-insensitive VFS, `win32k` software framebuffer → `ANativeWindow`.
- **Phase 3 (Next):** Native ARM64 Vulkan (`d3d11`/`dxgi`/`dcomp`/`d2d1`) thunks, AAudio/MediaCodec, Lumia 1020 Camera2 RAW/DNG HAL bridge, 950 XL Continuum output, boot WP8.1/W10M Start Screen.
- **Phase 4 (Scaffolded):** `libffubox_ce7.so` (`IMGFS`/`XIP` PE reconstructor, `coredll` PSL, `GWES`) for WP7/7.8 Lumia 800/900 + McLaren `1030` 3D Touch hover events.
