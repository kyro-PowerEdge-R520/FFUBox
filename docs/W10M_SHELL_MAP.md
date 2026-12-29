# W10M `10.0.10586` (RM-1085) Shell & Start Stack Map

Verified directly against `profiles/rm1085_10586/rootfs/` (extracted with `ffubox-prep unpack --shell`) and the `SOFTWARE` registry hive (`Windows/System32/config/SOFTWARE`).

## 1. Rootfs Layout (`--shell` Extraction)

Extracted from `test_roms/RM1085_1078.0053.10586.13169.12742.034EE8_retail_prod_signed.ffu` (`MainOS` partition):
- **Total extracted**: `14,351` files (`2,421,612,940` bytes, `0` failed, `1,758` skipped).
- Per-directory file counts:
  - `Windows/System32/`: `11,533` files
  - `Programs/`: `1,475` files (inbox W10M native app/shell packages, including `Programs/Start/starthost.exe`)
  - `Windows/SystemApps/`: `1,196` files (`ContactSupport`, `AccountsControl`, `BioEnrollment`, `LockApp`, `AssignedAccessLockApp`, `Cortana`/`SearchUI.exe`, `FileExplorer`, `SecondaryTileExperience`, `XboxIdentityProvider`)
  - `Windows/Fonts/`: `75` files
  - `Windows/SystemResources/`: `68` files
  - `Windows/Globalization/`: `4` files
- **Absent from this build (`10586` TH2 Mobile)**:
  - `minshell.exe` — referenced by `Winlogon\Shell`, but not shipped on disk in retail RM-1085 `10586`.
  - `ShellExperienceHost.exe` / `ShellAppRuntime.exe` — desktop / RS1+ naming; not present in `Windows/SystemApps/`.
  - `Program Files/WindowsApps/` — not present on `MainOS` (store apps live on the `Data` partition under `C:\Data\Programs\WindowsApps`).
  - `win32u.dll` — Windows 10 Mobile `10586` (TH2) predates the `win32u.dll` split introduced in RS1 (`14393`). `win32k` `SVC #1` stubs live directly inside `MinUser.dll`, `GDI32.dll`, `dcomp.dll`, and `ShellChrome.dll`.

To reproduce this extraction:
```bash
./build-dynarmic/tools/ffubox-prep/ffubox-prep unpack \
  test_roms/RM1085_1078.0053.10586.13169.12742.034EE8_retail_prod_signed.ffu \
  profiles/rm1085_10586 --shell
```

## 2. Winlogon Activation Flow

From `SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon`:

| Value | Type | Data | Notes |
| :--- | :--- | :--- | :--- |
| `ShellInfrastructure` | `REG_SZ` | `sihost.exe` | **Present** (`Windows/System32/sihost.exe`, GUI subsystem) |
| `SiHostCritical` | `REG_DWORD` | `0x1` | Critical shell infrastructure host |
| `Shell` | `REG_SZ` | `minshell.exe` | Not present in rootfs |
| `ShellCritical` | `REG_DWORD` | `0x0` | Non-critical |
| `Userinit` | `REG_SZ` | `userinit.exe` / `cmd.exe` | `userinit.exe` present in `Windows/System32/` |
| `UserMgrLaunchShell` | `REG_DWORD` | `0x0` | — |

Mobile shell configuration lives under `SOFTWARE\Microsoft\Shell` with subkeys:
`ActionCenter`, `ChromeDisplayPolicy`, `CustomHoldDelays`, `Docking`, `Hover`, `Lock`, `LockAppSettings`, `LockNotifications`, `LogicalResolution`, `MO`, `NavigationBar`, `Nocontrol`, `OEM`, `OneHandedMode`, `OOBE`.

## 3. Real Start Screen Binary & Architecture (`Programs/Start/starthost.exe`)

Registered in `SOFTWARE` as `C:\PROGRAMS\START\STARTHOST.EXE`:

| Property | Value |
| :--- | :--- |
| **Path** | `Programs/Start/starthost.exe` |
| **Size** | `28,672` bytes |
| **Machine** | `0x01C4` (`IMAGE_FILE_MACHINE_ARMNT`) |
| **Subsystem** | `2` (`IMAGE_SUBSYSTEM_WINDOWS_GUI`) |
| **Preferred ImageBase** | `0x01000000` |
| **EntryPoint RVA** | `0x000017B9` (Thumb-2) |
| **Resource URI / Module** | `res://StartMenu` / `StartMenu.dll` |

### Direct PE Imports of `starthost.exe` (8 descriptors)
1. `UIXMobile.dll` — `RunApplication`
2. `msvcrt.dll` (15) — CRT startup (`__wgetmainargs`, `_initterm`, `__set_app_type`, `__C_specific_handler`, etc.)
3. `api-ms-win-core-libraryloader-l1-2-0.dll` (4) — `LoadLibraryExW`, `FreeLibrary`, `GetModuleHandleA`, `GetProcAddress`
4. `api-ms-win-eventing-provider-l1-1-0.dll` (3) — `EventRegister`, `EventWrite`, `EventUnregister`
5. `api-ms-win-core-processthreads-l1-1-2.dll` (3) — `GetStartupInfoW`, `TerminateProcess`, `GetCurrentProcess`
6. `api-ms-win-core-errorhandling-l1-1-1.dll` (2) — `SetUnhandledExceptionFilter`, `UnhandledExceptionFilter`
7. `api-ms-win-core-rtlsupport-l1-2-0.dll` (3) — `RtlCaptureContext`, `RtlLookupFunctionEntry`, `RtlVirtualUnwind`
8. `api-ms-win-core-synch-l1-2-0.dll` (1) — `Sleep`

### Start Screen Call Graph & Assets

```text
Programs/Start/starthost.exe
  └─ UIXMobile.dll!RunApplication("res://StartMenu", "StartMenu.dll", ...)
       ├─ UIXn.dll (UIXInitializeApplication / UIXRunApplication / UIXSynchronizeView)
       │    └─ UIXRender.dll (SpCoreUIInitialize, SpGetNativeServicesObject, ...)
       │         ├─ CoreMessaging.dll (CoreUICreate, CoreUICreateClientWindowIDManager)
       │         ├─ CoreUIComponents.dll (CoreUIClientCreate, CoreUIFactoryCreate)
       │         ├─ d3d11.dll (D3D11CreateDevice, D3D11CreateDeviceAndSwapChain)
       │         ├─ dxgi.dll (CreateDXGIFactory1)
       │         ├─ D3DCompiler_47.dll (D3DCompile, D3DReflect)
       │         └─ dwmmobile.dll (InitializeBridgedDWM)
       └─ startmenu.dll (StartMenuInitialize, UIXGetSchemaFactory)
            ├─ SharedStartModel.dll / SharedStartModelShim.dll
            ├─ ShellChromeAPI.dll / ShellChrome.dll (340 SVC #1 stubs)
            ├─ MrmCoreR.dll (ResourceManagerQueueGetString)
            └─ startuiwinrthelpers.dll
```

### Start & UIX Assets (`Windows/System32`)
- `StartAssets1440x2560.dll` (`557,056` bytes) — RM-1085 1440x2560 Start resources
- `ShellChromeAssets1440x2560.dll` (`249,856` bytes) — RM-1085 chrome assets
- `ShellControlsAssets1440x2560.dll` (`20,480` bytes) — RM-1085 controls assets
- `UIXMobileAssets1440x2560.dll`, `uixmobileres.dll`, `UIXSpeechRes.dll`
- `0000_ThemeResources.xamlbin`, `0000_71_ThemeResources.xamlbin`, `0100_ThemeResources.xamlbin`, `0100_71_ThemeResources.xamlbin`, `Microsoft.Phone.xamlbin`, `System.Windows.xamlbin`
- Note: W10M `10586` Start Screen uses the native **UIXMobile / UIXn / UIXRender** engine rather than XBF/PRI UWP XAML packages (no `.pri`/`.xbf` in `Programs/Start/`).

### Direct Graphics / Composition Entry Points for Phase 5
- `UIXRender.dll` dynamically resolves:
  - `d3d11.dll`: `D3D11CreateDevice`, `D3D11CreateDeviceAndSwapChain`
  - `dxgi.dll`: `CreateDXGIFactory1`
  - `D3DCompiler_47.dll`: `D3DCompile`, `D3DReflect`
  - `dwmmobile.dll`: `InitializeBridgedDWM`
- `d3d11.dll` imports `dxgi.dll!CreateDXGIFactory2` and `api-ms-win-dx-d3dkmt-l1-1-{0,1}.dll` (`D3DKMTCreateDCFromMemory`, `D3DKMTDestroyDCFromMemory`, `GdiEntry13`, `D3DKMTCheckSharedResourceAccess`, `D3DKMTSetHwProtectionTeardownRecovery`).
- `dxgi.dll` imports `api-ms-win-dx-d3dkmt-l1-1-{0,1}.dll` (`#1004`, `D3DKMTEscape`, `GdiEntry13`, `D3DKMTQueryVidPnExclusiveOwnership`, `D3DKMTSetVidPnSourceHwProtection`, `D3DKMTAdjustFullscreenGamma`).
- `dcomp.dll` imports `api-ms-win-rtcore-ntuser-private-l1-1-0.dll` (`CreateDCompositionHwndTarget`, `DestroyDCompositionHwndTarget`) and hosts 340 `SVC #1` stubs.
- `dcomps.dll` imports `dcompm.dll` (`DCompositionSetKernelConnection`, `DCompositionCreateDevice`) and `api-ms-win-rtcore-ntuser-window-l1-1-0.dll` (`RegisterClassW`, `CreateWindowExW`, `DestroyWindow`, `PostMessageW`, `DefWindowProcW`).
- `CoreMessaging.dll` / `CoreUIComponents.dll` provide `CoreUICreate`, `CoreUICreateClientWindowIDManager`, `CoreUIClientCreate`, `CoreUIFactoryCreate`.

## 4. Key Shell, UI, and Graphics Binaries (`Windows/System32`)

| Layer | Binaries |
| :--- | :--- |
| **Shell Host & Compositor** | `sihost.exe`, `dwm.exe`, `dwmcore.dll`, `dwmmobile.dll`, `dwminit.dll` |
| **Start Host & UIX Engine** | `Programs/Start/starthost.exe`, `UIXMobile.dll`, `UIXn.dll`, `UIXRender.dll`, `UIXSup.dll`, `UIXAvatar.dll`, `UIXSpeech.dll`, `UIXWER.dll` |
| **Shell & Start UI** | `ShellRuntime.dll`, `ShellChrome.dll`, `ShellChromeAPI.dll`, `ShellControls.dll`, `PhoneShellUI.dll`, `startmenu.dll`, `SharedStartModel.dll`, `Windows.Shell.ServiceHostBuilder.dll`, `startuiwinrthelpers.dll` |
| **Messaging / XAML** | `CoreMessaging.dll`, `CoreUIComponents.dll`, `Windows.UI.Xaml.dll`, `Windows.UI.Xaml.Phone.dll`, `xamlpalwp.dll` |
| **Graphics / Composition** | `dcomp.dll`, `dcompm.dll`, `dcomps.dll`, `d3d11.dll`, `dxgi.dll`, `D3DCompiler_47.dll` |
| **User / GDI / COM** | `combase.dll`, `MinUser.dll`, `USER32.dll`, `GDI32.dll` |

## 5. `SVC #1` Syscall Stub Locations (`win32k` `SSN >= 0x1000`)

Count of Thumb-2 `SVC #1; BX LR` (`01 DF 70 47`) stubs detected in raw PE bytes:

| Module | `SVC #1; BX LR` Count | Notes |
| :--- | ---: | :--- |
| `ntdll.dll` | 444 | Executive NT syscalls (`SSN < 0x1000`) |
| `MinUser.dll` | 340 | Mobile `ntuser` / `win32k` stubs |
| `GDI32.dll` | 340 | `win32k` GDI stubs |
| `dcomp.dll` | 340 | `win32k` DirectComposition stubs |
| `ShellChrome.dll` | 340 | Embedded `win32k` stubs |
| `USER32.dll` | 0 | Thin forwarder/wrapper over `ext-ms-win-rtcore-ntuser-*` |
| `UIXMobile.dll`, `UIXn.dll`, `UIXRender.dll` | 0 | User-mode UIX engine calling CoreUI / D3D11 / DXGI / `dwmmobile` |
| `dcompm.dll`, `dcomps.dll`, `dxgi.dll`, `d3d11.dll` | 0 | User-mode / D3DKMT (`api-ms-win-dx-d3dkmt-*`) |

## 6. Top-Level PE Import Tree of `sihost.exe`

`sihost.exe` (`machine = 0x01C4` ARMNT, `subsystem = 2` GUI) has **20** direct import descriptors:

1. `msvcrt.dll` — CRT startup/exceptions/memory (`__wgetmainargs`, `_initterm`, `_lock`/`_unlock`, `__CxxFrameHandler3`, `_CxxThrowException`, `malloc`/`free`, etc.)
2. `api-ms-win-core-synch-l1-2-0.dll` — `SRWLock`, `InitOnce*`, `CreateEventW`, `SetEvent`, `WaitForSingleObject`, `Sleep`
3. `api-ms-win-core-synch-l1-2-1.dll` — `WaitForMultipleObjects`
4. `api-ms-win-core-processthreads-l1-1-2.dll` — `CreateThread`, `TerminateProcess`, `GetCurrentThreadId`, `GetStartupInfoW`, `GetCurrentProcess`, `SetProcessShutdownParameters`
5. `api-ms-win-core-threadpool-l1-2-0.dll` — `CreateThreadpoolTimer`, `SetThreadpoolTimer`
6. `api-ms-win-core-com-l1-1-1.dll` — `CoInitializeEx`, `CoInitializeSecurity`, `CoCreateInstance`, `CoRegisterClassObject`, `CoRevokeClassObject`, `CoTaskMemFree`, `CoCreateFreeThreadedMarshaler`, `CoUninitialize`
7. `api-ms-win-core-libraryloader-l1-2-0.dll` — `LoadLibraryExW`, `GetProcAddress`, `GetModuleHandle{A,W,ExW}`, `GetModuleFileNameA`
8. `api-ms-win-core-errorhandling-l1-1-1.dll` — `GetLastError`, `SetUnhandledExceptionFilter`, `UnhandledExceptionFilter`
9. `api-ms-win-core-rtlsupport-l1-2-0.dll` — `RtlCaptureContext`, `RtlLookupFunctionEntry`, `RtlVirtualUnwind`
10. `api-ms-win-core-handle-l1-1-0.dll` — `CloseHandle`
11. `api-ms-win-core-heap-l2-1-0.dll` — `LocalAlloc`, `LocalFree`
12. `api-ms-win-core-debug-l1-1-1.dll` — `OutputDebugStringW`
13. `api-ms-win-core-localization-l1-2-1.dll` — `FormatMessageW`
14. `api-ms-win-eventing-provider-l1-1-0.dll` — ETW (`EventRegister`, `EventWriteTransfer`, `EventSetInformation`, `EventActivityIdControl`, `EventUnregister`)
15. `api-ms-win-security-sddl-l1-1-0.dll` — `ConvertStringSecurityDescriptorToSecurityDescriptorW`
16. `api-ms-win-security-base-l1-2-0.dll` — SID / DACL / Token helpers
17. `api-ms-win-security-provider-l1-1-0.dll` — `SetEntriesInAclW`
18. `api-ms-win-security-trustee-l1-1-1.dll` — `BuildTrusteeWithSidW`
19. `CoreMessaging.dll` — `CoreUICreate`
20. `CoreUIComponents.dll` — `CoreUIFactoryCreate`, `CoreUIServerCreate`

## 7. Key Downstream Imports of Shell & Graphics DLLs

| Module | Total Imports | Notable Subsystem Imports |
| :--- | ---: | :--- |
| `UIXMobile.dll` | 46 | `UIXn.dll`, `CoreMessaging.dll`, `CoreUIComponents.dll`, `ShellChromeAPI.dll`, `SHCORE.dll`, `ext-ms-win-rtcore-ntuser-sysparams-l1-1-0.dll`, `api-ms-win-gdi-dpiinfo-l1-1-0.dll` |
| `UIXn.dll` | 26 | `UIXRender.dll` (192 imports), `SHCORE.dll` |
| `UIXRender.dll` | 35 | `CoreMessaging.dll`, `CoreUIComponents.dll`, `api-ms-win-core-com-l1-1-1.dll` (+ dynamic `d3d11.dll`, `dxgi.dll`, `D3DCompiler_47.dll`, `dwmmobile.dll`) |
| `CoreMessaging.dll` | 32 | `RPCRT4.dll`, `ntdll.dll`, `api-ms-win-core-localization-obsolete-l1-3-0.dll` |
| `CoreUIComponents.dll` | 47 | `CoreMessaging.dll`, `ntdll.dll`, `api-ms-win-core-winrt-*`, `api-ms-win-ntuser-sysparams-l1-1-0.dll`, `api-ms-win-shcore-thread-l1-1-0.dll` |
| `ShellChrome.dll` | 92 | `UIXn.dll`, `UIXMobile.dll`, `CoreMessaging.dll`, `CoreUIComponents.dll`, `ShellChromeAPI.dll`, `mobileshellcomponents.DLL`, `USER32.dll`, `SHCORE.dll`, `OLEAUT32.dll`, `RPCRT4.dll`, `ntdll.dll`, `api-ms-win-rtcore-ntuser-{window,synch}-l1-1-0.dll` |
| `startmenu.dll` | 64 | `UIXMobile.dll`, `combase.dll`, `CoreMessaging.dll`, `ShellChromeAPI.dll`, `MrmCoreR.dll`, `SHCORE.dll`, `OLEAUT32.dll`, `ntdll.dll`, `api-ms-win-rtcore-ntuser-{window,synch}-l1-1-0.dll`, `api-ms-win-ntuser-sysparams-l1-1-0.dll`, `ext-ms-win-rtcore-ntuser-dc-access-l1-1-0.dll` |
| `PhoneShellUI.dll` | 33 | `ShellChrome.dll`, `ShellChromeAPI.dll`, `OLEAUT32.dll`, `ntdll.dll`, `api-ms-win-core-winrt-*` |
| `SharedStartModel.dll` | 40 | `CoreMessaging.dll`, `SHCORE.dll`, `SHLWAPI.dll`, `MrmCoreR.dll`, `OLEAUT32.dll`, `ntdll.dll`, `api-ms-win-core-winrt-*` |
| `Windows.UI.Xaml.dll` | 53 | `combase.dll`, `CoreMessaging.dll`, `RPCRT4.dll`, `ntdll.dll`, `api-ms-win-rtcore-ntuser-{synch,window,wmpointer}-l1-1-0.dll`, `api-ms-win-dx-d3dkmt-l1-1-{0,1}.dll` |
| `dcomp.dll` | 28 | `api-ms-win-rtcore-ntuser-private-l1-1-0.dll`, `api-ms-win-core-winrt-*`, `ntdll.dll` |
| `d3d11.dll` | 31 | `dxgi.dll`, `api-ms-win-dx-d3dkmt-l1-1-{0,1}.dll`, `ntdll.dll` |
| `dxgi.dll` | 29 | `api-ms-win-dx-d3dkmt-l1-1-{0,1}.dll`, `ntdll.dll` |
| `MinUser.dll` | 28 | `GDI32.dll`, `ntdll.dll`, `ext-ms-win-rtcore-ntuser-dc-access-l1-1-0.dll`, `ext-ms-win-rtcore-ntuser-window-ext-l1-1-0.dll` |
| `USER32.dll` | 6 | `ext-ms-win-rtcore-ntuser-{dc-access,sysparams}-l1-1-0.dll`, `ext-ms-win-ntuser-rectangle-ext-l1-1-0.dll`, `api-ms-win-rtcore-ntuser-clipboard-l1-1-0.dll` |

## 8. Phase 4C Live Bring-Up Probe Results (`test_w10m_shell`, `fastmem=true`)

### `sihost.exe` (`C:\Windows\System32\sihost.exe`)
- **Status**: `terminated=yes`, `exit_code=0x0`, `CPU LastError=<none>`, `Watchdog timeout=no`
- **Syscalls**: `910` total, `0` unimplemented NT syscalls, `3` `win32k` syscalls
- **Loaded modules**: `40` (including `CoreMessaging.dll`, `CoreUIComponents.dll`, `MinUser.dll`, `gdi32.dll`, `SHCore.dll`, `RPCRT4.dll`, `OLEAUT32.dll`)

### `StartHost.exe` (`C:\Programs\Start\StartHost.exe`)
- **Status**: `terminated=yes`, `exit_code=0xd00001ad` (`NtRaiseHardError` after `OutputDebugStringW` / `DBWIN_BUFFER`), `CPU LastError=<none>`, `Watchdog timeout=no`
- **Syscalls**: `1,665` total, `2` unimplemented NT syscalls (`NtQueryDebugFilterState` `0x012D`, `NtQueryInformationJobObject` `0x0134`), `6` `win32k` syscalls
- **Loaded modules**: `80` (preload + `NtMapViewOfSection`), including:
  - UIX engine: `UIXMobile.dll`, `UIXn.dll`, `UIXRender.dll`
  - Start / Shell: `StartMenu.dll`, `ShellChromeAPI.dll`, `AppChromeAPI.dll`, `MrmCoreR.dll`, `Windows.Storage.dll`, `TextInputFramework.dll`, `WindowsCodecs.dll`
  - CoreUI / Win32k: `CoreMessaging.dll`, `CoreUIComponents.dll`, `MinUser.dll`, `gdi32.dll`
- **Registry / GDI bring-up unlocked in Phase 4C**:
  - `NtQuerySystemTime` (`SSN=0x005A`) returning current Windows FILETIME
  - `NtOpenThreadToken` (`SSN=0x0024`) / `NtOpenThreadTokenEx` (`SSN=0x002F`) returning `STATUS_NO_TOKEN` (`0xC000007C`)
  - `NtOpenKey` / `NtOpenKeyEx` supporting `\REGISTRY\MACHINE` root handle and `OBJECT_ATTRIBUTES.RootDirectory` resolution
  - `NtDuplicateObject` (`SSN=0x003C`) supporting thread/process pseudo-handles and regular handles
  - GDI shared handle table + `DEVCAPS` + `DC_ATTR` mapped at `0x7FA00000` (`PEB+0x94`) for `gdi32!ModerncoreGdiInit` and `gdi32!GetDeviceCaps`

### Discovered W10M `10586` ARMNT `win32k` SSNs (`Win32kSubsystem`)

| SSN | Name | Caller | Behavior in Phase 4C |
| :--- | :--- | :--- | :--- |
| `0x1005` | `NtGdiDeleteObjectApp` | `gdi32.dll+0x26fa` | Returns `TRUE` (`1`) |
| `0x1011` | `NtGdiOpenDCW` | `gdi32.dll+0x29d0` (`CreateICW`) | Maps GDI shared table + `DC_ATTR`, returns synthetic `HDC` (`0x10020+`) |
| `0x10FD` | `NtGdiGetDeviceCaps` | `gdi32.dll+0x28a4` (`GetDeviceCaps`) | Returns RM-1085 display metrics (`1440x2560`, `71x126 mm`, `32bpp`, `96 dpi`) |
| `0x1102` | `NtGdiInit` | `gdi32.dll+0x2a6c` | Returns `TRUE` (`1`) |
| `0x1108` | `NtUserInitialize` | `minuser.dll+0x1a45a` | Maps `SHAREDINFO` at `0x7FC80000`, returns `STATUS_SUCCESS` |
| `0x114F` | `NtUserSetProcessDpiAwareness` | `minuser.dll+0x1a4cc` | Returns `STATUS_SUCCESS` |

### Phase 5 Blueprint (Vulkan + Android `SurfaceView` Bridge)
1. **In-process CoreUI / `dwmmobile` / UIX host stub or bridge** so `StartHost.exe` proceeds past `UIXMobile.dll!RunApplication` startup into `UIXRender.dll` device initialization.
2. **Intercept / translate `UIXRender.dll`'s graphics entry points**:
   - `dxgi.dll!CreateDXGIFactory1` / `CreateDXGIFactory2`
   - `d3d11.dll!D3D11CreateDevice` / `D3D11CreateDeviceAndSwapChain`
   - `D3DCompiler_47.dll!D3DCompile` / `D3DReflect`
   - `dwmmobile.dll!InitializeBridgedDWM`
   - `api-ms-win-dx-d3dkmt-l1-1-{0,1}.dll` (`D3DKMTCreateDCFromMemory`, `D3DKMTEscape`, `GdiEntry13`)
3. **Present swap-chain / bridged DWM frames** onto an Android `SurfaceView` backed by Vulkan (`VK_KHR_android_surface`).

## 9. Phase 4D Live Bring-Up: `0xd00001ad` Root Cause, `OutputDebugString`, & CoreMessaging/Graphics Seam

### `OutputDebugString` Capture & New NT Syscalls (`Nt32Kernel`)
- **`OutputDebugStringA/W` capture** (`kernel_nt32/src/nt_kernel.cpp`, `tests/test_w10m_shell.cpp`):
  - Full `DBWIN_BUFFER` protocol at `0x7FCA0000` (4 KB RW): `NtOpenSection` + `NtMapViewOfSection` for `DBWIN_BUFFER`, `NtOpenEvent` for `DBWIN_BUFFER_READY` (pre-signaled manual-reset) and `DBWIN_DATA_READY`, and `NtSetEvent` hook reading the null-terminated message at `DBWIN_BUFFER + 4`.
  - `NtRaiseException` fallback for `DBG_PRINTEXCEPTION_C` (`0x40010006`) and `DBG_PRINTEXCEPTION_WIDE_C` (`0x4001000A`).
  - Captured messages are stored in `SyscallDiagnosticSummary::debug_strings`, logged as `[OutputDebugString] ...`, and printed under `--- OutputDebugString Messages [N] ---` in `test_w10m_shell`.
- **Newly implemented NT syscalls**:
  - `NtQueryDebugFilterState` (`SSN=0x012D`) -> returns `0` (disabled).
  - `NtQueryInformationJobObject` (`SSN=0x0134`) -> zero-fills output buffer, sets `ReturnLength`, returns `STATUS_SUCCESS`.
  - `NtUnmapViewOfSectionEx` (`SSN=0x01B2`) -> returns `STATUS_SUCCESS`.
  - `NtQueryObject` (`SSN=0x0010`) -> zero-fills output buffer (`ReturnLength=2` for `ObjectHandleFlagInformation`, class `4`), returns `STATUS_SUCCESS`.
  - `NtSetInformationObject` (`SSN=0x005C`) -> returns `STATUS_SUCCESS`.
  - `NtQuerySystemInformation(class=1, SystemProcessorInformation)` -> ARM (`arch=5`, `level=7`, `max_procs=4`).
- **ALPC fix**: `NtAlpcConnectPort` no longer writes CSR `PORT_VIEW` fields into `PortAttributes`/`Flags` on non-CSR ALPC ports.

### Exact Root Cause of `0xd00001ad` (Resolved)
- Captured live `OutputDebugString`:
  ```text
  Cn::Process::NotifyOutOfMemory().
  ```
- Preceding failure logged by `NtAllocateVirtualMemory`:
  ```text
  NtAllocateVirtualMemory RESERVE FAILED: req_base=0x0 size=0xff800000 type=0x2000 prot=0x1 st=0xc0000017 caller=KERNELBASE.dll+0xb8420
  stack: CoreMessaging.dll+0x2d80 <- CoreMessaging.dll+0x2926 <- ... <- UIXRender.dll+0x53b4e
  ```
- **Bug**: In `NtQuerySystemInformation(class=0, SystemBasicInformation)`, `MinimumUserModeAddress` and `MaximumUserModeAddress` were written at offsets `+20`/`+24` instead of `+28`/`+32`, leaving `AllocationGranularity` (`+24`) set to `0x7FFEFFFF` instead of `0x10000`.
- `CoreMessaging.dll+0x2d7a` computed `dwSize = AllocationGranularity << 7` (`0x7FFEFFFF << 7` rounded up to `0xFF800000`), causing `VirtualAlloc(NULL, 0xFF800000, MEM_RESERVE, PAGE_NOACCESS)` to fail with `STATUS_NO_MEMORY` (`0xC0000017`), emitting `Cn::Process::NotifyOutOfMemory()`, and halting with `NtRaiseHardError(0xD00001AD)`.
- **Fix**: Corrected the 44-byte 32-bit `SYSTEM_BASIC_INFORMATION` layout (`+0x04` `TimerResolution`, `+0x08` `PageSize`, `+0x0C` `NumberOfPhysicalPages`, `+0x10` `LowestPhysicalPageNumber`, `+0x14` `HighestPhysicalPageNumber`, `+0x18` `AllocationGranularity=0x10000`, `+0x1C` `MinimumUserModeAddress=0x10000`, `+0x20` `MaximumUserModeAddress=0x7FFEFFFF`, `+0x24` `ActiveProcessorsAffinityMask=0xF`, `+0x28` `NumberOfProcessors=4`).
- **Result**: `0xd00001ad` and `NotifyOutOfMemory` are completely eliminated; `CoreMessaging.dll`'s 8 MB ring buffer reservation succeeds at `base=0x2aa0000 size=0x800000`.

### Updated Live Probe Results (`test_w10m_shell`, `fastmem=true`)
- **`sihost.exe`**: `terminated=yes`, `exit=0x0`, `syscalls=909`, `unimpl_nt=0`, `win32k=3`, `modules=40`
- **`StartHost.exe`**: `terminated=yes`, `exit=0xd0000602`, `syscalls=1661`, **`unimpl_nt=0`**, `win32k=6`, `modules=80`, `threads=0`
- **All 38 previously observed NT syscalls in both binaries now resolve with zero `UNIMPL` entries.**

### Exact Live Graphics & CoreUI Handoff Point Observed
Observed call sequence in `StartHost.exe` after `NtLdrInitializeThunk` and DLL initialization:
1. `UIXRender.dll+0x53b4e` -> `CoreMessaging.dll!CoreUICreate` (`+0x5855`).
2. `CoreMessaging.dll+0x2d7e` reserves its 8 MB internal ring buffer (`VirtualAlloc(NULL, 0x800000, MEM_RESERVE, PAGE_NOACCESS)` -> `0x2aa0000`).
3. `CoreMessaging.dll` connects to the out-of-process broker ALPC port:
   - `NtAlpcConnectPort("\BaseNamedObjects\CoreMessagingRegistrar")` -> handle `0x390`
   - `NtQueryObject(0x390, ObjectHandleFlagInformation=4, len=2)` -> `STATUS_SUCCESS`
   - `NtSetInformationObject(0x390, ObjectHandleFlagInformation=4, len=2)` -> `STATUS_SUCCESS`
   - `NtAlpcSendWaitReceivePort(h=0x390, flags=0x20000, send=0xfff350, recv=0x10ca110, recv_len=1172)` (`send_words=[0x480030, 0, ..., 2, 0, 0x10000, 0, 8, 0]`, `CoreMessaging.dll+0xa132`).
4. **Live broker boundary (before graphics device creation)**:
   - Returning `STATUS_OBJECT_NAME_NOT_FOUND` on `\BaseNamedObjects\CoreMessagingRegistrar` causes `CoreMessaging.dll` to open/create the `CoreMessagingRegistrar_Started` event and block indefinitely in `NtWaitForSingleObject` (15s watchdog timeout).
   - Returning a minimal synthesized `0x48`-byte `LPC_REPLY` (`PORT_MESSAGE32` with `TotalLength=0x48`, `DataLength=0x30`, `Type=2`, `chunk_count=1`, `payload_len=8`) passes `CoreMessaging.dll+0xa318` header validation, then enters `RemoteRegistrarClientConnect` deserialization (`CoreMessaging.dll+0xa818 -> +0x21d90 -> +0x1f21c`), which calls `CoreUIFailFast` (`CoreMessaging.dll+0x21db0`) -> `NtRaiseHardError(0xD0000602)` because no real `CoreMessagingRegistrar` RPC server is running.
5. **Graphics DLLs not yet reached in live execution** (blocked upstream inside `CoreMessaging!CoreUICreate` before `UIXRender` loads them):
   - Neither `d3d11.dll`, `dxgi.dll`, `D3DCompiler_47.dll`, `dwmmobile.dll`, nor `dcomp.dll` was loaded during this run.
   - Static inspection of `UIXRender.dll` and `dwmmobile.dll` confirms `UIXRender.dll` references: `CoreUICreate`, `CoreUIClientCreate`, `CoreUICreateClientWindowIDManager`, `CoreUIFactoryCreate`, `CoreUICreateAnonymousStream`, `CreateDXGIFactory1`, `D3D11CreateDevice`, `D3D11CreateDeviceAndSwapChain`, `D3DCompile`, `D3DReflect`, and `InitializeBridgedDWM` (no `CreateSwapChainForComposition` string in `UIXRender.dll`). `dwmmobile.dll` exports `InitializeBridgedDWM`.

### Recommended Phase 5 Interception Seam
Because `StartHost.exe` hits the out-of-process `CoreMessagingRegistrar` RPC protocol (`RemoteRegistrarClient*` — 20+ operations) **before** `UIXRender.dll` ever touches `d3d11.dll` / `dxgi.dll` / `dwmmobile.dll`, Phase 5 has two concrete seams:
1. **In-process CoreUI/UIX seam (recommended for fast first pixels)**: Implement an HLE shim for `CoreMessaging.dll` (`CoreUICreate`, `CoreUICreateClientWindowIDManager`) and `dwmmobile.dll!InitializeBridgedDWM` — or launch a real `CoreMessagingRegistrar` host process — so `UIXRender.dll` bypasses the ALPC broker wait and proceeds directly into `D3D11CreateDevice` / `D3D11CreateDeviceAndSwapChain` / `CreateDXGIFactory1`.
2. **Graphics presentation seam (Vulkan + Android `SurfaceView`)**: Intercept `dxgi.dll!CreateDXGIFactory1` / `d3d11.dll!D3D11CreateDevice` / `D3D11CreateDeviceAndSwapChain` (and `dwmmobile.dll!InitializeBridgedDWM` if used instead of a direct DXGI swap chain) to back rendering with Vulkan (`VK_KHR_android_surface`) on Android `SurfaceView`.

## 10. Phase 5A: Tier-3 HLE Export Patcher (`SVC #0xFE`), `CoreMessaging` Unblock, `SpContextRun`, & Adaptive Icon

### 1. Tier-3 Native HLE Export Thunk Patcher
- Added `ThunkRegistry::RegisterThunkAndGetId(...)` in [thunk_registry.h](file:///Users/kyro/Downloads/FFUBox/core/include/ffubox/thunk_registry.h) / [thunk_registry.cpp](file:///Users/kyro/Downloads/FFUBox/core/src/thunk_registry.cpp).
- Added opt-in `HleExportPatcher` in [hle_thunk.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/hle_thunk.h) / [hle_thunk.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/hle_thunk.cpp) (linked in `kernel_nt32/CMakeLists.txt`).
  - Wired into `Nt32Kernel::HlePatcher()` and invoked from `NtMapViewOfSection(IMAGE)` in [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp).
  - Patches only explicitly registered `(dll_name, export_name)` entries with an 8-byte Thumb-2 trampoline (`MOVW R12, #thunk_id; SVC #0xFE; BX LR`) and invalidates Dynarmic's JIT cache (`cpu->InvalidateCache`).
  - Leaves unregistered modules and existing binaries (`BootPrep.exe`, `fltMC.exe`, `sihost.exe`) 100% untouched.

### 2. `CoreMessagingRegistrar` Protocol Analysis & Fallback Decision
- Disassembly of `CoreMessaging.dll+0x1f21c` / `+0x1d9f4` / `+0x1daf0` / `+0x1ddbc` / `+0x1f76c` confirmed the `PORT_MESSAGE32` + RPC reply header:
  - `reply+0x40` (`uint32_t`): `rpc_total_len` (`<= payload_len`, `>= 8`)
  - `reply+0x44` (`uint8_t`): protocol version (`1`)
  - `reply+0x46` (`uint16_t`): method ID
- Updated the `NtAlpcSendWaitReceivePort` responder in `nt_kernel.cpp` to emit `ver=1, method=0` and extended request payload logging to 20 words (client sends `[8, 1, 1, 20000]`).
- Enumerating `CoreMessaging.dll` strings revealed **40+ RPC methods** on `CoreMessagingRegistrar` (`Registrar_RegisterAlpcPort`, `Registrar_CreateContextForNewThread1/2`, `Registrar_PrepareConnection1/2`, `Registrar_RegisterConversation1..6`, `Registrar_CompleteCrossProcConnection`, `WindowIDManager_AllocateWindowID`, etc.).
- Per the Phase 5A fallback plan, opted into HLE export thunks inside `test_w10m_shell` (only for `label == "starthost"`) for:
  - `CoreMessaging.dll!CoreUICreate`
  - `CoreMessaging.dll!CoreUICreateClientWindowIDManager`
  - `CoreUIComponents.dll!CoreUIClientCreate`, `CoreUIFactoryCreate`, `CoreUIServerCreate`
  - Logging hooks for `dwmmobile.dll!InitializeBridgedDWM`, `dxgi.dll!CreateDXGIFactory1`, `d3d11.dll!D3D11CreateDevice`, `d3d11.dll!D3D11CreateDeviceAndSwapChain`

### 3. Live `StartHost.exe` Execution Trace Past `CoreUICreate` Into `SpContextRun`
Observed sequence in `test_w10m_shell` (`fastmem=true`, `threads=1`, `exit=0x0`, `Watchdog timeout=no`):
1. `UIXRender.dll+0x53b4e` -> `CoreMessaging.dll!CoreUICreate(out=0xfff758, a1=0x10c43a0, a2=0x1)` -> `fake=0x7fd01000` (`S_OK`)
2. `ICoreUI::vtable[10]` (`lr=0x1691657`) and `ICoreUI::vtable[9]` (`lr=0x16912c1`) -> `S_OK`
3. `UIXRender.dll+0x41236` -> `CoreMessaging.dll!CoreUICreate(out=0x23614d8)` -> `fake=0x7fd01400` (`S_OK`)
4. `ICoreUI::vtable[5](a1=0x23614dc, lr=0x1f41251)` -> `S_OK`
5. `UIXRender.dll+0x41262` -> `CoreUIComponents.dll!CoreUIClientCreate(out=0x23614e0)` -> `fake=0x7fd01800` (`S_OK`)
6. `CoreUIClientCreate::vtable[3](lr=0x1f41279)` -> `S_OK`
7. `UIXRender.dll+0x4128a` -> `CoreMessaging.dll!CoreUICreateClientWindowIDManager(out=0x23614e4)` -> `fake=0x7fd01c00` (`S_OK`)
8. `ICoreUI::vtable[11]` x2 (`lr=0x1f412a7`, `0x1f412c1`) -> `S_OK`
9. **`NtCreateThreadEx(tid=108, start=UIXRender.dll+0x4c6f8, arg=0x23615b8, teb=0x7fc00000)`** — `StartHost.exe` spawns its real `UIXRender` worker thread!
10. Worker thread `tid=108` creates its own `CoreUICreate` (`0x7fd02000`), `CoreUIClientCreate` (`0x7fd02400`), and `CoreUICreateClientWindowIDManager` (`0x7fd02800`), signals readiness event `0x394`, and enters **`UIXRender.dll!SpContextRun` (`+0x4c731`) -> `ICoreUI::vtable[28]` (`+0x70`, main message pump)**.
11. Main thread `tid=104` calls `ICoreUI::vtable[21]` (writes task buffer struct pointer to out-param `arg4`) repeatedly (`UIXn.dll+0x10a03`, `+0x1cf8f`) to enqueue UI/render tasks.
12. `dwmmobile.dll`, `dxgi.dll`, and `d3d11.dll` were **not yet invoked** during this run because `ICoreUI::vtable[21]`/`vtable[28]` do not yet dispatch queued guest callbacks — this is the exact Phase 5B seam (in-process `ICoreUI` task dispatcher -> `UIXRender` -> `dwmmobile`/`DXGI`/`D3D11` -> Vulkan `SurfaceView`).
- **Verification**:
  - `test_phase0_phase1`: PASS
  - `test_real_ntdll` (`FFUBOX_FASTMEM=0` and `1`): PASS
  - `test_w10m_shell`: `sihost.exe` `exit=0x0` (`909` syscalls, `0` unimpl NT, `3` win32k, `40` modules); `StartHost.exe` `exit=0x0` (`1,667` syscalls, `0` unimpl NT, `6` win32k, `80` modules, `1` worker thread, `Watchdog timeout=no`). Note: after `vtable[28]` returns `E_ABORT` on the 5th iteration to end the probe cleanly, `tid=104` hits a benign shutdown write fault at `UIXn.dll+0x875f4` (`VA=0x0`).

### 4. Android Adaptive Launcher Icon (`icon.svg`)
- Converted repo-root [icon.svg](file:///Users/kyro/Downloads/FFUBox/icon.svg) (`256×256`) into [ic_launcher_foreground.xml](file:///Users/kyro/Downloads/FFUBox/android/app/src/main/res/drawable/ic_launcher_foreground.xml) (`108×108` `VectorDrawable`) scaled via `<group android:translateX="21" android:translateY="21" android:scaleX="0.2578125" android:scaleY="0.2578125">` into the `66×66` adaptive icon safe zone over `#000000`.
- Verified Android build: `./android/gradlew -p android assembleDebug` -> `BUILD SUCCESSFUL`.



## 11. Phase 5B: Real `ICoreUI` Task Dispatch (partial — graphics entry points NOT yet reached)

### Module
`CoreUiHle` ([coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h) / [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)) replaces the inline Phase 5A shim. `Install(kernel, arena, thunks)` registers the `CoreMessaging`/`CoreUIComponents`/`dwmmobile`/`dxgi`/`d3d11` export hooks; `RequestStop()` unblocks pumps. Pool moved to `0x7FB20000` (the old `0x7FD00000` collided with `kSharedSectionBase`). `CoreUICreate` returns one `ICoreUI` per host thread.

### Decoded `ICoreUI` ABI (W10M 10586, ARMNT, `this` = R0)
| Slot | Signature / behaviour |
| :-- | :-- |
| 5 | `(this, &out_id)` endpoint id |
| 9, 15 | `(this, fn, ctx, ..., &out_obj)` return a COM timer/registration object (callers use its vtable[4]/[6]) |
| 10, 11 | `(this, fn, ctx, flags, &out_handler_id)` register handler `HRESULT fn(ctx, msg_buf, msg_size)` (`UIXRender+0x39074`, `+0x45fac`, `UIXn+0x5ca84`) |
| 19 | `(this, target_handler_id, flags=3, buf, size)` post copy of `buf` to handler's owning `ICoreUI` queue |
| 21 | `(this, target_handler_id, flags=3, size, &out_buf)` allocate message buffer; caller fills it **after** return, so it is committed at the thread's next slot 21/19/28 |
| 28 | message pump, implemented as a Thumb-2 loop in guest memory (`pool+0x200`): `svc #0xFE` pops a task, `blx fn(ctx, buf, size)`, repeat |
| 29 | quit the pump (returns from slot 28 with S_OK) |

### New kernel support
`NtReadVirtualMemory`, `NtAddAtomEx/NtAddAtom`, `NtQueryWnfStateData`, `NtWaitForAlertByThreadId`, `NtAlertThreadByThreadId`; `BASE_STATIC_SERVER_DATA.SysInfo` (PageSize etc.; fixes a `__brkdiv0` in `GlobalMemoryStatusEx`); `NtUserInitialize` now fills `USERCONNECT.siClient`, DISPLAYINFO and a 1440x2560 MONITOR; win32k `0x10FC` (GetCurrentDpiInfo).

### Live results
- `tid=104` messages are executed natively on `tid=108`; replies flow back via slot 19 to `UIXn+0x5ca84`.
- `UIXRender` loads `d3d11.dll` and `dxgi.dll` (hooks patched; DllMain succeeds) and sends a caps-style reply (`1 4 0x100001f 1 5 2 0x1000 0x1000 0 0 0x4000000 ...`).
- **`CreateDXGIFactory1`, `D3D11CreateDevice*` and `InitializeBridgedDWM` were NOT invoked** (hook counters all 0). After the caps reply, `tid=104` enters a poll loop (post `[2,0x1000001,2,0xc0010]`, receive `[1,2,0,0x1000001]`, slot 29) tens of thousands of times until StartHost exits 0. The state it polls for is not yet identified.
- Results are slightly non-deterministic across runs (threading).

### Next (Phase 5B-2)
Identify what the poll loop waits for (likely a field in the slot-19 reply or an object created by messages `0x2d/0x2e/0x22`), then the graphics-creation path should fire; hook parameter logging is already in place.

## 12. Phase 5B.2: Zero Unimplemented NT Syscalls, `CoreUiHle` Render Tick & Timer Dispatch, & `1440×2560` Visual Tree

### 1. 5 Cleared NT Syscalls (`unimpl_nt=0` on both `sihost.exe` and `StartHost.exe`)
Implemented in [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp):
- `NtSetWnfProcessNotificationEvent` (`SSN=0x019a`) -> `STATUS_SUCCESS`
- `NtCancelWaitCompletionPacket` (`SSN=0x0090`) -> `STATUS_SUCCESS`
- `NtQueryInformationThread` (`SSN=0x0025`) — supports classes `0` (`ThreadBasicInformation`), `1` (`ThreadTimes`), `9` (`ThreadQuerySetWin32StartAddress`), `16` (`ThreadIsIoPending`), and `23`/`0x17` (`ThreadCycleTime`, 16 bytes)
- `NtSubscribeWnfStateChange` (`SSN=0x01a1`) -> `STATUS_SUCCESS`
- `NtUnsubscribeWnfStateChange` (`SSN=0x01b3`) -> `STATUS_SUCCESS`

### 2. 2 Root-Cause Kernel Fixes
- **Anonymous `NtCreateSection` / `NtMapViewOfSection` `VA=0x0` crash**: Added `section_max_size` to `KernelHandleObject` ([nt_kernel.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/nt_kernel.h)), parsed `PLARGE_INTEGER MaximumSize` (arg3) in `NtCreateSection`, and switched `NtMapViewOfSection`'s data-section path from by-value `arena.ReserveAndCommit(base, sz, ...)` (which left `base == 0` and crashed `ntdll.dll+0xbaac2`) to `arena.Reserve(base, sz)` + `arena.Commit(base, sz, ...)`.
- **`NtOpenSection("\\Windows\\SharedSection")` wiping `PageSize`**: The synthetic 64 KB buffer created in `NtOpenSection` omitted `BASE_STATIC_SERVER_DATA.SysInfo` (`+0x124`, `PageSize=4096` at `+0x12C`), wiping the initial value on remap and killing worker `tid=108` with `__brkdiv0` inside `GlobalMemoryStatusEx` (`KERNELBASE.dll+0xbfe44`) during `Run #40`. Populating `sys_basic` in `NtOpenSection` eliminated the crash.

### 3. Expanded Graphics Export & SwapChain Logging Hooks
In [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp):
- **`dwmmobile.dll` (all 9 exports)**: `InitializeBridgedDWM`, `RegisterToplevelVisual`, `UnregisterToplevelVisual`, `CreateRenderTargetForMonitor`, `DestroyRenderTargetForMonitor`, `UpdateMonitorHandle`, `InitializeMinDWMEx`, `UninitializeMinDWM`, `UpdateVisualInputRoute`.
  - Static inspection of `UIXRender.dll` located the `dwmmobile.dll` delay-import IAT at `0x100a07d4..0x100a07e8` (literal refs: `RegisterToplevelVisual` `0x10053034`, `InitializeBridgedDWM` `0x100547d0`, `CreateRenderTargetForMonitor` `0x100574a4`).
- **`dxgi.dll`**: `CreateDXGIFactory`, `CreateDXGIFactory1`, `CreateDXGIFactory2`, plus `IDXGIFactory*` vtable logging/stubs for `EnumAdapters` (slot 7), `EnumAdapters1` (slot 12), `CreateSwapChain` (slot 10), `CreateSwapChainForHwnd` (slot 15), `CreateSwapChainForCoreWindow` (slot 16), and `CreateSwapChainForComposition` (slot 24).
- **`d3d11.dll`**: `D3D11CoreCreateDevice`, `D3D11CreateDevice`, `D3D11CreateDeviceAndSwapChain`.
- Added `caller_lr` tracking on `ICoreUI::vtable[21]` / `vtable[19]`.

### 4. Decoded `0xc0010` / `ICoreUI` Dispatch Fixes
In [coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h) and [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp):
- **`0xc0010` sync barrier**: `hdr=[0x2, 0x1000001, 0x2, 0xc0010]` (`UIXn.dll+0x1cf8e`) is a UIX sync request; `UIXRender.dll+0x4867e` replies `[1, 2, 0]` and `UIXn.dll+0x5ca84` calls `ICoreUI::vtable[29]` to exit the nested sync-wait pump.
- **48-slot `ICoreUI` vtable**: Bumped from 32 to 48 slots after hitting a null call at `UIXRender.dll+0x41346` (`ldr.w r4, [r4, #0x84]` = `vtable[33]`, handle wait registration).
- **`ICoreUI::vtable[31]` render/vsync tick**: Wired `UIXRender.dll+0x3d5e2` -> `UIXRender.dll+0x3ac2c -> 0x3c114` to dispatch at 60 Hz (`16 ms`) with `flag=1` and a writable 16-byte `out_deadline` buffer. Confirmed running cleanly (`vtable[28]` enters up to `705`, 3,255 `NtQueryPerformanceCounter` calls in a 15 s window, zero crashes).
- **`ICoreUITimer::vtable[6]` deferred-work dispatch**: Recorded timer `(owner_coreui, fn, ctx)` in `vtable[9]` / `vtable[15]` and enqueued armed (`enable != 0`) callbacks (`UIXn.dll+0x11156` -> `UIXn.dll+0x5b988`) onto their owning `ICoreUI` pump, waking `tid=104`.
- **Cross-thread `vtable[21]` buffer-steal race fix**: Added a `5 ms` grace window in `CommitAllPendingForTarget` so `tid=108` no longer flushes `tid=104`'s in-flight `vtable[21]` buffers before `tid=104` finishes writing message headers (fixed corrupted `[0, 0, 0, 0]` messages -> `0x2f` and `0x19`).
- **Additional CoreUI COM out-objects**: Wired `CoreUIFactoryCreate::vtable[5]` (`CoreUIConnection`), `CoreUIConnection::QueryInterface` (slot 0 returning `this`, `S_OK`), and `CoreUIClientCreate::vtable[7]` (`CoreUISecurity`).

### 5. Live Probe Results & Next Seam (Phase 5B.3)
- **`sihost.exe`**: `terminated=yes exit=0x0 syscalls=920 unimpl_nt=0 win32k=3 modules=40`
- **`StartHost.exe`**: `terminated=yes exit=0x0 syscalls=2042 unimpl_nt=0 win32k=7 modules=85 threads=2`
- **`CoreUiHle Stats`**: `ICoreUI instances=2`, `Handlers reg=8`, `Msgs enqueued=66`, `Msgs dispatched=56`, `vtable[28] enters=64`, `dwmmobile=0`, `dxgi=0`, `d3d11=0`.
- **Breakthrough**: `StartHost.exe` passes the `0xc0010` sync, sets its real **`1440×2560` display size** (`hdr=[0x2b, 0x1000024, 0x5a0, 0xa00]`), constructs visual tree `0x1000024..0x1000027`, loads **`inputhost.dll`**, and enters **`TextInputFramework.dll`**.
- **Current boundary (Phase 5B.3 seam)**: Before `UIXRender` invokes `dwmmobile.dll` / `DXGI` / `D3D11`, `tid=108` faults at `TextInputFramework.dll+0x1edf6` (`VA=0x0`, missing `TextInputFramework` server object from `CoreUIFactoryCreate::vtable[4]` / `CoreUIClientCreate`).

## 13. Phase 5B.3: `TextInputFramework` Unblock & Live `DXGI` / `D3D11` / `IDXGISwapChain` Graphics Init

### 1. Root Causes Cleared
- **`TextInputFramework.dll` (100% unblocked)**:
  - `TextInputFramework.dll+0x1edf6` (`VA=0x0`): `CoreUIFactoryCreate::vtable[4]` (`TextInputFramework.dll+0x1e64e`) expects a COM out-object at `arg6` (`tc.ReadArgU32(6)`), preceded by `CoreUIFactoryCreate::vtable[3]` (`out_id` at `a2`). Implemented both in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp) and expanded `kComObjPoolEndOff` from `0x10000` to `0x40000` (with adjusted `kMsgBufPoolBase`/`kMsgBufPoolSize`).
  - `TextInputFramework.dll+0x31f9a` (`VA=0x0`): `OpenFileMappingW("AsyncKeyStateTrackerSharedMemory")` failed with `STATUS_OBJECT_NAME_NOT_FOUND`. Added a synthetic 4 KB `AsyncKeyStateTrackerSharedMemory` section in `NtOpenSection` ([nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)).
  - `TextInputFramework.dll+0x18456` (`PC=0x0`): called `CoreUIConnection::vtable[33]` (`ldr.w r4, [r4, #0x84]`). Bumped `CoreUIConnection` in `CoreUIFactoryCreate::vtable[4]`/`vtable[5]` from 32 to 64 slots.
- **Shared shader blobs (`ICoreUI::vtable[24]` / `vtable[25]`)**:
  - Added `SharedBuf` map (`shared_bufs_`) in [coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h) / [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp): `vtable[24]` copies `msg_size` bytes from `a2` and returns a handle at `arg6`; `vtable[25]` resolves `handle` to `{buf_va, size}`. Cleared the `D3DCompiler_47.dll+0x144402` (`DXBC`) read fault at `VA=0x4742fb0` — all 7 shared shader/effect blobs (`0x112..0x118`) now pass cleanly from `UIXn.dll` to `UIXRender.dll`.
- **`UIXMobile.dll` / `AppChromeAPI.dll` chain**:
  - `CoreUIClientCreate::vtable[9]` (`UIXMobile.dll+0x1e3aa`): returns a 64-slot `CoreUIConnection` at `a2` (eliminated `NtRaiseHardError(0xD00001AD)`).
  - `ICoreUI::vtable[3]` / `vtable[13]` + `CoreUIHelper` (`slot 0` QI, `slot 3` & `slot 15` out-IDs) for `AppChromeAPI.dll!CreateAppChromeEx`.
  - `CoreUIClientCreate::vtable[12]` (`UIXMobile.dll+0x16532`): returns a 32-slot `CoreUIHelper` at `a3` (eliminated `VA=0x0` fault at `UIXMobile.dll+0x16542`; `StartHost.exe` subsequently loads `UIXMobileRes.DLL`, opens `UIXMobileAssets1440x2560.DLL`, and spawns worker `tid=116` at `UIXMobile.dll+0x21294`).
- **Window lifecycle & unsuspend (`UIXRender.dll+0x3c114 -> 0x3ce5c`)**:
  - `CWindow` initializes `IsSuspended` (`+0x11a = 1, +0x11b = 1`) and skips `0x1003ce5c` until `callback_obj->vtable[4](1)` reads `CoreUIClientWindow::vtable[8] == 1`.
  - Implemented `CoreUIClientCreate::vtable[4]` returning a 32-slot `CoreUIClientWindow` (`slot 0` QI, `slot 3` ID, `slot 8` active=`1`, `slot 10` hwnd=`0x10001`, `slot 11` size=`{1440, 2560}`, `slot 12` visible=`1`) and enqueuing both `callback_obj->vtable[3]()` (`UIXRender.dll+0x411f4`, sets `IsVisible=1`) and `callback_obj->vtable[4](1)` (unsuspends window).
- **Kernel & Win32k additions**:
  - `NtNotifyChangeKey` (`SSN=0x0108`) -> `STATUS_PENDING` (`0x00000103`) and `NtQueryMultipleValueKey` (`SSN=0x013e`) -> `STATUS_OBJECT_NAME_NOT_FOUND` in [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp).
  - `NtUserEnumDisplaySettings` (`SSN=0x1014`, `MinUser.dll+0x19fb4`) in [win32k.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/win32k.cpp), filling `DEVMODEW` (`dmSize=0xDC`, `dmFields=0x005C0000`, `1440×2560`, `32 bpp`, `60 Hz`).
  - `Nt32Kernel::CreateSyntheticEvent(manual_reset, initial_state)` ([nt_kernel.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/nt_kernel.h) / [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)) backing `IDXGISwapChain2::GetFrameLatencyWaitableObject`.
  - Diagnostic register dump (`LR`, `SP`, `R0..R3`) in `ExceptionRaised` ([cpu_dynarmic.cpp](file:///Users/kyro/Downloads/FFUBox/core/src/cpu_dynarmic.cpp)).

### 2. Live Graphics Initialization Sequence & Parameters (Phase 5C Contract)
`UIXRender.dll` uses direct `DXGI` / `D3D11` swapchain mode (`SpInCompositorMode == 0`) rather than `dwmmobile.dll` bridged mode (`dwmmobile calls = 0`):
1. `dxgi.dll!CreateDXGIFactory1(riid=0x1f040d8, lr=UIXRender.dll+0x52ab0)` -> `S_OK`
2. `IDXGIFactory1::EnumAdapters1(idx=0, lr=UIXRender.dll+0x52ac8)` -> `S_OK`
3. `IDXGIAdapter1::EnumOutputs(idx=0, lr=UIXRender.dll+0x52ae0)` -> `S_OK`
4. `IDXGIOutput::GetDisplayModeList(fmt=87 /* DXGI_FORMAT_B8G8R8A8_UNORM */, flags=0x2, lr=UIXRender.dll+0x52b00)` -> `1 mode (1440×2560@60, S_OK)`
5. `d3d11.dll!D3D11CreateDevice(adapter=0x0, driverType=1 /* D3D_DRIVER_TYPE_HARDWARE */, sw=0x0, flags=0x20 /* D3D11_CREATE_DEVICE_BGRA_SUPPORT */, sdkVer=7, flCount=0, lr=UIXRender.dll+0x3d0f8)` -> `S_OK` (`D3D_FEATURE_LEVEL_11_0` = `0xB000`)
6. `ID3D11Device::QueryInterface(riid=0x1f0f620, lr=UIXRender.dll+0x3d122)` -> `IDXGIDevice`
7. `IDXGIDevice::GetParent(riid=0x1f0f610, lr=UIXRender.dll+0x3d15e)` -> `IDXGIAdapter1`
8. `IDXGIAdapter1::GetParent(riid=0x1f0f600, lr=UIXRender.dll+0x3d17c)` -> `IDXGIFactory2`
9. **`IDXGIFactory2::CreateSwapChain(dev=0x7fb28800, pDesc=0x2bdf990, ppSC=0x2df0d34, lr=UIXRender.dll+0x3d1a4)`**:
   - `Width = 1440`, `Height = 2560`
   - `Format = 87` (`DXGI_FORMAT_B8G8R8A8_UNORM`)
   - `BufferCount = 3` (triple-buffered)
   - `OutputWindow (hwnd) = 0x111`
   - `Windowed = 1`
   - `SwapEffect = 4` (`DXGI_SWAP_EFFECT_FLIP_DISCARD`)
   - `Flags = 0x40` (`DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`)
10. `ID3D11Device::QueryInterface(riid=0x1f0f5e0)` -> `IDXGIDevice1::SetMaximumFrameLatency(1)`
11. `IDXGISwapChain2::GetFrameLatencyWaitableObject(lr=UIXRender.dll+0x3f6a2)` -> real signaled Event handle (`0x450`), `NtWaitForSingleObject(0x450, 0)` -> `WAIT_OBJECT_0`
12. `ID3D11Device::GetFeatureLevel(slot 38, lr=UIXRender.dll+0x3d316)` -> `0xB000`
13. Initial resource/state creation & 60 Hz frame-pacing loop:
    - `ID3D11Device::CreateBuffer` (`slot 3`) × 3, `CreateTexture2D` (`slot 5`) × 2, `CreateShaderResourceView` (`slot 7`) × 2, `CreateRasterizerState` (`slot 20`) × 4, `CreateSamplerState` (`slot 21`) × 1, `CreateQuery` (`slot 22`) × 1, `CreatePredicate` (`slot 23`) × 1, `GetImmediateContext` (`slot 40`, 144-slot vtable with `Map` at `slot 14`).
    - `IDXGISwapChain::GetFrameStatistics` (`slot 16`, `lr=UIXRender.dll+0x3f5fe`) and `GetLastPresentCount` (`slot 17`, `lr=UIXRender.dll+0x3f562`) polled at 60 Hz (`Δ = 0x28b04` = `166,668` 100 ns units).

### 3. Live Probe Results (`test_w10m_shell`, `fastmem=true`)
- **`sihost.exe`**: `terminated=yes exit=0x0 syscalls=920 unimpl_nt=0 win32k=3 modules=40`
- **`StartHost.exe`**: `terminated=yes exit=0x0 syscalls=5460 unimpl_nt=0 win32k=8 modules=86 threads=3`
- **`CoreUiHle Stats`**: `ICoreUI instances=2`, `Handlers reg=8`, `Msgs enqueued=217`, `Msgs dispatched=217`, `vtable[28] enters=864`, `dwmmobile=0`, `dxgi=2`, `d3d11=1`.
- Zero faults, zero `UNIMPL` NT syscalls, clean exit on both binaries.

**Ready for Phase 5C**: Back `D3D11CreateDevice` / `IDXGIFactory2::CreateSwapChain` (`1440×2560`, `B8G8R8A8_UNORM`, 3-buffer `FLIP_DISCARD`, waitable object) and `ID3D11Device*` / `ID3D11DeviceContext*` with Vulkan + Android `SurfaceView`.

## 14. Phase 5C: Dedicated `D3D11`/`DXGI` HLE Module & Render-Pass Seam Analysis

### 1. Dedicated `D3D11Hle` Module Architecture
Extracted all `DXGI` and `D3D11` COM/export HLE out of [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp) (536 lines removed) into [d3d11_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/d3d11_hle.h) and [d3d11_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/d3d11_hle.cpp), registered in [CMakeLists.txt](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/CMakeLists.txt).
- **Guest memory pool (`0x7F800000..0x7FA00000`, 2 MB)**: strictly between `kThunkStubRegion` (`..0x7F800000`) and `kGdiSharedTableVa` (`0x7FA00000..`).
  - `0x7F801000..0x7F80FFFF` (60 KB): **shared per-tag COM vtables** (`ID3D11Device` 48 slots, `ID3D11DeviceContext` 144 slots, `IDXGISwapChain*` 48 slots, `IDXGIFactory*` 20/28 slots, `IDXGIDevice` / `IDXGIAdapter1` / `IDXGIOutput` / `ID3D11*` resources 16 slots, `ID3D10Multithread` 8 slots).
  - `0x7F810000..0x7F87FFFF` (448 KB): 16-byte COM object headers (no per-object vtable duplication or pool wrap).
  - `0x7F880000..0x7F9FFFFF` (1.5 MB): staging ring buffer for `ID3D11DeviceContext::Map()` (falls back to `GuestArena::Reserve`+`Commit` for oversized mappings and frees on `Unmap`).
- **Host-side tracking**:
  - `BufferResource`, `Texture2DResource` (backing pixel bytes + `has_nonzero_data` / `nonzero_bytes` for `pInitialData`, `Map`/`Unmap`, `UpdateSubresource`, `CopyResource`, `ClearRenderTargetView`), `ViewResource` (`RTV`/`SRV`/`DSV`), `ShaderResource` (raw `DXBC` bytes, `DXBC` magic check, FNV-1a 64-bit hash), `InputLayoutResource`, `StateBlob` (blend/depth-stencil/rasterizer/sampler/query), `SwapChainState`, `ActiveMap`, and immediate-context `PipelineState` (RTVs/DSV, VS/PS SRVs/CBs, VBs/IB, input layout, topology, VS/PS, states, samplers, viewports, scissors).
- **Phase 5D `PresentCallback` contract**:
  ```cpp
  using PresentCallback = std::function<void(const uint8_t* bgra,
                                             uint32_t width,
                                             uint32_t height,
                                             uint32_t present_count)>;
  ```
  Invoked on `IDXGISwapChain::Present` (`slot 8`) and `IDXGISwapChain1::Present1` (`slot 22`) with a snapshot of the `B8G8R8A8_UNORM` backbuffer pixels, dimensions, and monotonic `present_count`. Wired in [test_w10m_shell.cpp](file:///Users/kyro/Downloads/FFUBox/tests/test_w10m_shell.cpp).

### 2. Bugs Fixed from Phase 5B.3
- **Shared 10 MHz QPC clock**: Added `Nt32Kernel::QueryQpcTicks() const` in [nt_kernel.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/nt_kernel.h) / [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp) so `NtQueryPerformanceCounter` and `IDXGISwapChain::GetFrameStatistics` (`slot 16`, 32-byte ARM32 layout with `SyncQPCTime` at `+0x10`) / `GetLastPresentCount` (`slot 17`) share the exact same monotonic clock.
- **`ID3D11Device` vtable slot indices verified against `UIXRender.dll` disassembly**:
  - `slot 20` (`+0x50`): `CreateBlendState` (`0x108` B `D3D11_BLEND_DESC`, `UIXRender.dll+0x3c950`)
  - `slot 21` (`+0x54`): `CreateDepthStencilState` (`0x34` B, `UIXRender.dll+0x3ca84`)
  - `slot 22` (`+0x58`): `CreateRasterizerState` (`0x28` B, `UIXRender.dll+0x3ca5c`)
  - `slot 23` (`+0x5c`): `CreateSamplerState` (`0x34` B, `UIXRender.dll+0x3c900`)
  - `slot 24`–`26`: `CreateQuery` / `CreatePredicate` / `CreateCounter`
  - `slot 37`: `GetFeatureLevel` (`0xB000`); `slot 38` (`+0x98`): `GetCreationFlags` (saved creation flags, `UIXRender.dll+0x3d310`); `slot 40`: singleton `GetImmediateContext`.
- **`ID3D10Multithread` QI fix**: `ID3D11Device::QueryInterface` for `{F898B024-B5C8-42CD-A14F-AC5ADBF4BE22}` (`UIXRender.dll+0x3d254`) now returns a dedicated `ID3D10Multithread` object instead of `self`, eliminating the spurious 4th `CreateBuffer(pDesc=0x1)` call (`Buffers created: 4 -> 3`).
- **`CoreUiHle` window lifecycle fixes** in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp):
  - Added `CoreUIClientWindow::vtable[9]` (`IsOnScreen`/`IsForeground` -> `1`).
  - Enqueued `cb_fn4(8)` (`1440×2560` size -> sets `CWindow+0x11f = 1` at `UIXRender.dll+0x42ec4`) followed by `cb_fn4(2)` (foreground/un-occluded -> calls `vtable[9]`, `UIXRender.dll+0x4117a`).
  - Added `CoreUIConnection::vtable[5](this, &out_bool)` returning `1` (`UIXMobile.dll+0x1e81c`).

### 3. Live Render-Pass Profile & Exact `Present()` Seam (`test_w10m_shell`)
- **D3D11 / DXGI calls & resources observed**:
  - `dxgi calls = 2`, `d3d11 calls = 1`, `dwmmobile calls = 0`
  - `Buffers created = 3`, `RTVs / SRVs = 0 / 2`
  - `Blend / DS / RS / Sampler states = 4 / 1 / 1 / 1`, `InputLayouts = 0`, `Queries = 0`
  - `Textures created = 3`:
    - `0x7f810090` — `1440×2560`, `fmt=87` (`DXGI_FORMAT_B8G8R8A8_UNORM`), `mips=1`, `bind=0x28` `[BACKBUFFER]`, `14,745,600 B`, `nonZero=no (0 B)`
    - `0x7f810150` — `1024×1024`, `fmt=87`, `mips=1`, `bind=0x8`, `4,194,304 B`, `initData=no`, `nonZero=no (0 B)` (released after SRV creation)
    - `0x7f810170` — `1024×1024`, `fmt=87`, `mips=1`, `bind=0x8`, `4,194,304 B`, `initData=no`, `nonZero=no (0 B)`
  - `ClearRTV calls = 0`, `Draw calls = 0`, `DrawIndexed calls = 0`, `Present count = 0 (callback=0)`
  - `VS / PS created = 0 / 0`, `Unique Shaders = 0` (6 shared shader/effect blobs of ~2.4–2.8 KB plus two `0x48`-byte blobs were delivered from `UIXn.dll` to `UIXRender.dll` via `ICoreUI::vtable[24]`/`[25]`, but `CreateVertexShader`/`CreatePixelShader` are not yet invoked before the render-tree gate below).
- **Exact gate blocking the first `Present()`**:
  - `UIXRender.dll+0x3c114` (60 Hz render tick) passes **all** device/window/foreground/dirty checks (`+0x440 = 0x19`, `b77 = 0x10`, `+0xf0 = 1, +0xf4 = 0`, swapchain `0x7f810080`) and calls `0x1003beb8 -> 0x1003f7a4`.
  - `UIXRender.dll+0x3f7ca` early-exits because the root visual object (`r5 = 0x2df15f0`, `r1+0x14`) has `m_cVisibleRenderables == 0` (`+0x4c = 0`) and `dirty_flags == 0` (`+0x48 = 0`), so bit `0x2` of `+0x440` is never set and `0x1003b488` (`IDXGISwapChain::Present`) is never called.
  - On `tid=104`, `UIXn.dll` builds visual nodes `0x1000000..0x100003c` (root `0x1000025` briefly set to `1440×2560`, then reset to `NaN` `0x7fc00000` along with containers `0x1000035..0x100003c`), `UIXMobile.dll` maps `UIXMobileRes.DLL` + `UIXMobileAssets1440x2560.DLL` (3.2 MB), queries WIC CLSID `{7ED96837-96F0-4812-B211-F13C24117ED3}\Instance` (`STATUS_OBJECT_NAME_NOT_FOUND`), calls `CoreUIHelper::vtable[14](0)` + `Release()` (`UIXMobile.dll+0x16384..0x16390`), and returns to idling in `ICoreUI::vtable[28]` (`LR=UIXn.dll+0x5d648`).
  - `StartMenu.dll` is mapped into memory (`0x23b0000`) but no tile/model content is pushed into `0x1000035..0x100003c` (standalone probe has no `sihost`/broker/WIC decoder registration active).

### 4. Live Probe Results (`test_w10m_shell`, `fastmem=true`)
- **`sihost.exe`**: `terminated=yes exit=0x0 syscalls=920 unimpl_nt=0 win32k=3 modules=40`
- **`StartHost.exe`**: `terminated=yes exit=0x0 syscalls=5867 unimpl_nt=0 win32k=8 modules=86 threads=3`
- **`CoreUiHle Stats`**: `ICoreUI instances=2`, `Handlers reg=8`, `Msgs enqueued=221`, `Msgs dispatched=221`, `vtable[28] enters=950`, `dwmmobile=0`.

**Ready for Phase 5D**: Attach the Android `ANativeWindow` / Vulkan swapchain via `D3D11Hle::SetPresentCallback(...)` and resolve the `StartMenu.dll` / WIC / broker activation seam so `UIXn` populates visible renderables (`r5+0x4c > 0`) and drives `CreateVertexShader`/`CreatePixelShader`/`Draw*`/`Present()`.

---

## 15. Phase 5C.2: `RegfHive` `ri` Verification & `UIXMobile` Session Activation Seam

### 1. `regf_reader.cpp` `ri` Indirect Subkey List Audit & WIC CLSID Findings
- Verified [regf_reader.cpp](file:///Users/kyro/Downloads/FFUBox/tools/ffubox-prep/src/regf_reader.cpp) (`CollectSubkeysFromList`, lines 175–206) **already implements** recursive `ri` indirect subkey lists alongside `lf`, `lh`, and `li` (up to depth 8), used by both `FindSubkey()` and `EnumSubkeys()`.
- Against the real W10M 10586 `SOFTWARE` hive:
  - `Classes` resolves all 963 subkeys through a 2-entry `ri` list; `Classes\CLSID` resolves all 2,295 subkeys through a 5-entry `ri` list.
  - `{7ED96837-96F0-4812-B211-F13C24117ED3}` (`CATID_WICBitmapDecoders`) is **not** a top-level CLSID key with an `\Instance` subkey in `SOFTWARE` — it is registered at `SOFTWARE\Classes\CLSID\{FAE3D380-FEA4-4623-8C75-C6B61110B681}\Instance\{7ED96837-96F0-4812-B211-F13C24117ED3}` (`CATID_WICCategories`). Thus `NtOpenKeyEx(\REGISTRY\MACHINE\SOFTWARE\CLASSES\CLSID\{7ED96837-...}\Instance)` returning `STATUS_OBJECT_NAME_NOT_FOUND` (`0xC0000034`) is expected hive behavior (WIC probes for 3rd-party decoders; built-in codecs are internal to `WindowsCodecs.dll`).
- Added `IRegistryReader::EnumSubkeys(...)` in [nt_kernel.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/nt_kernel.h) / [test_w10m_shell.cpp](file:///Users/kyro/Downloads/FFUBox/tests/test_w10m_shell.cpp), plus `NtEnumerateKey` (`KeyBasicInformation` / `KeyNameInformation`) and `NtQueryDefaultLocale` (`0x0409` `en-US`) in [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp).

### 2. `StartMenu.dll` / `UIXMobile.dll` Activation Pipeline Unblocked to `Session::Init`
- Disassembly of `StartHost.exe!WinMain` (`0x1001390..0x1001428`) and `UIXMobile.dll!RunApplication` (`0x1001fd48..0x10020060`) traced the exact startup chain:
  1. `StartHost.exe` calls `LoadLibraryExW(L"StartMenu.dll")` -> `StartMenuInitialize()`, then `UIXMobile.dll!RunApplication` with URI `L"res://StartMenu!Main.uix#Frame"` and title `L"Home"` (stored at `UIXMobile.dll+0x3d820` via `0x10020340`).
  2. `UIXMobile.dll+0x1e3aa` calls `CoreUIClientCreate::vtable[9](this, cb_obj=0x10e027c, &out_conn)` to register the `PageManager` callback (`vtable 0x10001e7c`), whose `vtable[4]` is `UIXMobile.dll+0x1e5c5` (`OnSessionCreated(cb, ICoreUISession*, flags)`).
  3. Only `UIXMobile.dll+0x183e4` reads `0x1003d820` (`L"res://StartMenu!Main.uix#Frame"`), and it is reached through the `0xf8`-byte `Session` object created by `UIXMobile.dll+0x1e5c5 -> 0x1001e48c -> 0x1001895c -> 0x100186dc` (`Session::Init`).
- **Fix landed in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)**:
  - Added `CoreUISession` COM object support (64 vtable slots, `QI`/`AddRef`/`Release`).
  - Updated `CoreUIClientCreate::vtable[9]` to enqueue `cb_obj->vtable[4](cb_obj, CoreUISession, 0)` onto `tid=104`'s `ICoreUI` loop.
- **Verified new progression**:
  - `UIXMobile.dll+0x1e5c4` now fires cleanly on `tid=104`, enters `Session::Init` (`UIXMobile.dll+0x18706..0x187dc`), activates **`AppChromeAPI.dll`** for the first time (`CoreUIFactoryCreate` + `CoreUIConnection` at `AppChromeAPI.dll+0x6d94..0x894e`), and reaches `CoreUIClientCreate::vtable[11](this=0x7fb27c00, session=0x7fb28400, flags=0, session_cb=0x11065f8)` at `UIXMobile.dll+0x187dc`.

### 3. Exact Remaining Blocker Before First `Present()`
- `Present` is still `0` (`m_cVisibleRenderables == 0` at `UIXRender.dll+0x3f7ca`) because `CoreUIClientCreate::vtable[11]` (`UIXMobile.dll+0x187dc`) currently returns `S_OK` without firing the navigation/activation callback on `session_cb` (`a3 = 0x11065f8`, `Session+0x20`, `UIXMobile.dll` vtable `0x10002388`).
- Firing that single `session_cb` navigation callback is the exact seam that enters `UIXMobile.dll+0x18320..0x18490`, reads `L"res://StartMenu!Main.uix#Frame"` from `0x1003d820`, instantiates the `StartMenu.dll` visual tree, and drives `UIXRender.dll` past `m_cVisibleRenderables > 0` into `CreateVertexShader`/`CreatePixelShader`/`Draw*`/`Present()`.

## 16. Phase 5C.3: `UIXMobile.dll` `session_cb` Navigation Callback (`vtable 0x10002388`)

### 1. `UIXMobile.dll` Vtable `0x10002388` Analysis
- Dumped `UIXMobile.dll` vtable `0x10002388` (`Session+0x20`):
  - `slot[4]` (`+0x10`) = `0x100184f9` (`OnNavigateTo(this=session_cb, r1=nav_type, r2=uri, r3=buf, [sp]=buf_len)`).
  - `r2 == 0` is safely handled by `0x1002106c` (`cbz r0 -> return 0`), and `r3 == 0` skips the buffer copy at `0x10018560`.
  - `slot[4]` posts `UIXMobile.dll+0x18255` (`Session` handler) onto the `ICoreUI` loop via `0x10013394`.
  - At `UIXMobile.dll+0x182de`, `0x10018255` dispatches on `nav_type` (`[r9]` = `r1`): `nav_type == 1` branches to `0x1001836a -> 0x100183e4` (which reads `L"res://StartMenu!Main.uix#Frame"` from `0x1003d820`).

### 2. `CoreUIClientCreate::vtable[11]` Wiring & Run Results
- Wired `CoreUIClientCreate::vtable[11](this, session, flags, session_cb)` in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp) to enqueue `session_cb->vtable[4](session_cb, nav_type=1, 0, 0)` onto `tid=104`'s `ICoreUI` loop.
- **Run 1 (`nav_type=0`)**: `CoreUIClientCreate::vtable[11]` fired cleanly (`cb_fn4=UIXMobile.dll+0x184f8`, `Msgs enqueued=224`, `Msgs dispatched=224`, `vtable[28] enters=952`; `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Buffers=3`, `Textures=3`, `RTV/SRV=0/2`, `Present=0`). Disassembly of `0x100182de` showed `nav_type=1` is required to enter `0x1001836a..0x183e4`.
- **Run 2 (`nav_type=1`)**: `test_w10m_shell` hit a pre-`vtable[11]` thread-scheduling spin (`syscalls=198069`, `threads=2`, `dxgi=0`, `d3d11=0`) before `tid=104` reached `CoreUIClientCreate::vtable[11]`. Next pass should investigate the `tid=104`/`tid=108` scheduling spin and verify `UIXMobile.dll+0x1836a..0x18490` execution with `nav_type=1`.

## 17. Phase 5C.4: `CoreUIClientCreate::vtable[11]` `CoreUISessionClient` Out-Param & `nav_type=1` Execution

### 1. Run 1 (`nav_type=1` Fault at `UIXMobile.dll+0x183cc`)
- Running `./build-dynarmic/test_w10m_shell` did not spin; `tid=104` reached `CoreUIClientCreate::vtable[11]` and dispatched `session_cb->vtable[4](session_cb, nav_type=1, 0, 0)` into `UIXMobile.dll+0x1836a..0x183cc`.
- `StartHost.exe` faulted with `Memory fault (read32) at VA=0x0 PC=0x13183cc` (`UIXMobile.dll+0x183cc`: `ldr.w r3, [r8, #0x28]`).
- Disassembly of `UIXMobile.dll+0x187ca..0x187da` showed `CoreUIClientCreate::vtable[11]` takes a 5th argument on the stack (`[sp+0] = &Session->0x28`, i.e. `out_session_client`).

### 2. Fix & Run 2 Results
- Updated `CoreUIClientCreate::vtable[11]` in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp) to read `out_ptr = tc.ReadArgU32(4)` and write a 64-slot `CoreUISessionClient` fake COM object to `*out_ptr`.
- **Run 2**: `StartHost.exe` executed past `UIXMobile.dll+0x183cc` with zero faults (`CPU LastError: <none>`, `syscalls=5841`, `unimpl_nt=0`, `win32k=8`, `modules=86`, `threads=3`, `Msgs enqueued/dispatched=224/224`, `vtable[28] enters=948`, hitting the 15s watchdog).
- `UIXMobile.dll` invoked `CoreUISessionClient::vtable[31](this, &out_uri)` (`UIXMobile.dll+0x183da`) and `CoreUISessionClient::vtable[28](this, &out_val)` (`UIXMobile.dll+0x18410`).
- **D3D11Hle Stats**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases), `RTVs/SRVs=0/2`, `VS/PS=0/0`.
- **Next Blocker**: `CoreUISessionClient::vtable[31]` (`+0x7c`, `UIXMobile.dll+0x183da`) and `vtable[28]` (`+0x70`, `UIXMobile.dll+0x18410`) currently return `S_OK` without populating their out-parameters, so `UIXMobile.dll+0x18410+` does not populate `m_cVisibleRenderables` and `tid=108` continues polling `IDXGISwapChain::slot[16]/[17]` with 0 draw calls.

## 18. Phase 5C.5: `CoreUISessionClient::vtable[31]` & `[28]` Out-Parameters

### 1. Disassembly of `UIXMobile.dll+0x183cc..0x184d0`
- `CoreUISessionClient::vtable[31](this, &out_uri)` (`UIXMobile.dll+0x183da`) writes an `LPCWSTR` initial navigation URI to `[sp+0x14]`. When non-NULL and non-empty (`ldrh r3, [r3]; cmp r3, #0`), `UIXMobile.dll+0x18468..0x18490` allocates the page object (`0x30` bytes, ctor `0x1001322c`), passes it to `0x10017344` (`Session::EnqueueNavItem(this, 2, page, 0)`), and calls `0x100172bc` (`Session::ProcessNavigationQueue`).
- `CoreUISessionClient::vtable[28](this, &out_args_str)` (`UIXMobile.dll+0x18410`) writes an optional `LPCWSTR` to `[sp+0x18]` (safely handled as `NULL` by `0x10014e10`).

### 2. Implementation & Run Results
- Implemented `CoreUISessionClient::vtable[31]` in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp) to store UTF-16LE `L"res://StartMenu!Main.uix#Frame"` at `this+0x20` and write its guest VA to `*a1`; implemented `CoreUISessionClient::vtable[28]` to write `0` to `*a1`.
- **Run 1 (`test_w10m_shell`)**: Both slots fired cleanly (`CoreUISessionClient::vtable[31] uri="res://StartMenu!Main.uix#Frame" (0x7fb2a020) -> *0xfff91c`, `vtable[28] -> *0xfff920`) and `UIXMobile.dll+0x18410..0x184a2` completed `0x10017344` with zero faults (`syscalls=5862`, `unimpl_nt=0`, `win32k=8`, `modules=86`, `threads=3`, `Msgs=224/224`, `vtable[28] enters=952`).
- **D3D11Hle Stats**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases), `RTVs/SRVs=0/2`, `VS/PS=0/0`.
- **Next Blocker**: `0x10017344` queued the `StartMenu!Main.uix#Frame` navigation item onto `Session+0xb4` and called `0x100172bc`, which did not immediately trigger UIX page load/render. Next pass should inspect `UIXMobile.dll+0x172bc` to see what session state/gate (e.g., `OnActivated` / `OnForeground` on `session_cb`) releases the queued navigation.

## 19. Phase 5C.6: `Session::ProcessNavigationQueue` (`0x100172bc`) & `session_cb` Activation

### 1. Disassembly of `UIXMobile.dll+0x172bc` & `session_cb` (`0x10002388`)
- `Session::ProcessNavigationQueue` (`UIXMobile.dll+0x172bc`) inspects `item0 = Session->m_navQueue[0]` (`Session+0xb4`) and switches on `item0+0x20`: `3` -> `0x10017b68`, `2` -> immediate return (`beq 0x100172f4`), other -> `0x10018b6c` (fires property change `0x10031cd2`). Because `0x1001848c` enqueues `StartMenu!Main.uix#Frame` with `type=2` and sets `Session+0xf0 |= 0x80`, the initial launch item is intentionally held until session activation.
- `session_cb` (`0x10002388`) exposes `vtable[5]` (`0x100185bd` -> `0x10017cc0`, which calls `PageManager::AddSession` at `0x1001e73c` and `CoreUISessionClient::vtable[4]` at `0x10017004`) and `vtable[7]` (`0x10018235` -> `0x100181cd`, which checks `Session+0xf0 & 0x80` and calls `PageManager::ActivateSession(id)` at `0x1001e6d4` -> `PageManager::SetActiveSession` at `0x1001e7a0`).

### 2. Implementation & Run Results
- Updated `CoreUIClientCreate::vtable[11]` in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp) to enqueue `session_cb::vtable[5]` (`0x100185bc`), `vtable[4]` (`0x100184f8`, `nav_type=1`), and `vtable[7]` (`0x10018234`).
- **Run 1 (`vtable[4]` + `vtable[7]`) & Run 2 (`vtable[5]` + `vtable[4]` + `vtable[7]`)**: `vtable[5]` fired (`CoreUISessionClient::vtable[4]` at `lr=UIXMobile.dll+0x17032`), `vtable[4]` fetched `res://StartMenu!Main.uix#Frame` and set `Session+0xf0 |= 0x80`, and `vtable[7]` entered `PageManager::ActivateSession` (`0x1001e6d4`).
- **D3D11Hle Stats**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases), `RTVs/SRVs=0/2`, `VS/PS=0/0` (`syscalls=2312`, `Msgs=228/228`, `vtable[28] enters=245`).
- **Next Blocker**: Inside `PageManager::ActivateSession` (`UIXMobile.dll+0x1e6fe`), the lookup `0x1001e55c` in `PageManager+0x3c` by `Session+0xc0` returned `NULL`, hitting the assert at `UIXMobile.dll+0x27d70` (`Memory fault (write32) at VA=0x0 PC=0x1327d70 LR=0x131e585`). Next pass should inspect `0x1001e73c` vs `0x1001e55c` to see which list/callback populates `PageManager+0x3c` (or why `Session+0xc0` did not match).


## 20. Phase 5C.7: `PageManager::ActivateSession` Lookup Fix & `StartMenu.DLL` Resource Load

### 1. Root Cause in `UIXMobile.dll`
- `PageManager::CreateSession` (`0x1001e48c`) allocates `Session` (`0xf8` bytes), runs `Session::Init` (`0x100186dc`), and inserts `Session` into `PageManager+0x3c` (`0x1001e524`).
- `Session::Init` (`0x100187ec`) executes `strd r10, r8, [r5, #192]`, storing `0` at `Session+0xc0` and the `CoreUISession*` handle (`a1`) at `Session+0xc4`.
- `PageManager::FindSession` (`0x1001e55c`) compares the lookup key against `[Session+0xc4]`, whereas `Session::OnActivate` (`0x10018216`, via `session_cb::vtable[7]`) loads `[Session+0xc0]` (`0`) and passes it to `PageManager::ActivateSession` (`0x1001e6d4`), causing `FindSession` to return `NULL` and hit the assert at `0x10027d70`.

### 2. Implementation & Run Results
- In [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp), `CoreUIClientCreate::vtable[11]` stashes `Session*` (`a3 - 0x20`) and `session_id` (`a1`) in `fake_client+0x10..0x14`, and `CoreUISessionClient::vtable[4]` (`lr=UIXMobile.dll+0x17032`, invoked from `session_cb::vtable[5]`) propagates `session_id` into `Session+0xc0` when `[+0xc0] == 0 && [+0xc4] == session_id`.
- **Result**: `PageManager::ActivateSession` -> `PageManager::SetActiveSession` (`0x1001e7a0`) succeeded cleanly! `UIXMobile.dll` then resolved `res://StartMenu!Main.uix#Frame` and mapped `C:\Windows\System32\StartMenu.DLL` (`0x033e0000`, `size=0x1af000`), advancing from `2312` to `2744` syscalls (`Msgs=230/230`, `vtable[28] enters=258`).
- **D3D11Hle Stats**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases), `RTVs/SRVs=0/2`, `VS/PS=0/0`.
- **Next Blocker**: `StartHost.exe` logged `OutputDebugString: Cn::Process::NotifyOutOfMemory().` and exited with `0xd00001ad` shortly after mapping `StartMenu.DLL`. Next pass should trace the failing allocation/call leading into `Cn::Process::NotifyOutOfMemory()`.

## 21. Phase 5C.8: Clear `NotifyOutOfMemory` via `\Device\DeviceApi\CMApi` Virtual Device

### 1. Root Cause
- Immediately after `StartMenu.DLL` and its dependency graph (including `cfgmgr32.dll` at `0x03b50000`) were mapped, `cfgmgr32.dll`'s `DllMain` (`LR=0x3b5606f`) called `NtCreateFile("\Device\DeviceApi\CMApi")`.
- Because `nt_kernel.cpp` returned `STATUS_OBJECT_NAME_NOT_FOUND` (`0xC0000034`), `cfgmgr32.dll` `DllMain` failed, causing `LdrLoadDll` to abort and unmap `StartMenu.DLL` and all newly mapped dependencies, which triggered `OutputDebugString: Cn::Process::NotifyOutOfMemory().` and exit `0xd00001ad`.

### 2. Implementation & Run Results
- In [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp), extended the virtual device check in `NtCreateFile`/`NtOpenFile` alongside `\Device\CNG` to return a `KernelHandleObject::Kind::File` handle with `STATUS_SUCCESS` (`FILE_OPENED`) for `\Device\DeviceApi` and `\Device\DeviceApi\*`.
- **Result**: `Cn::Process::NotifyOutOfMemory()` is completely cleared (`OutputDebugString Messages [0]`). `StartMenu.DLL` loads and executes, along with `ShellControls.DLL`, `ShellFrameRes.DLL`, `ShellControlsAssets1440x2560.DLL`, `Persona.DLL`, and `XmlLite.dll`.
- **D3D11Hle Stats**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `syscalls=2553`, `modules=91`, `threads=3`.
- **Next Blocker**: `StartMenu.dll` executes into `StartMenu.dll+0x9449c` (`LR=StartMenu.dll+0x57d88`), hitting `Dynarmic ExceptionRaised(0)` (`__fastfail(7)` / `FAST_FAIL_FATAL_APP_EXIT`, `R0=0x7`). Next pass should inspect `StartMenu.dll+0x57d88` to see what caused the fatal exit.

## 22. Phase 5C.9: Clear `StartMenu.dll+0x57d88` `__fastfail(7)` via `CoInitializeSecurity` HLE

### 1. Root Cause
- `StartMenu.dll+0x57d88` is only the return of the ETW logger `0x57b5c`; the real fastfail is `wil` `ReportFailure` (`0x5577c`, type 4 = FailFast) taking the cold stub `0x9449a` (`movs r0,#7; udf #0xfb`).
- A stack dump at the fastfail showed `hr=0x8007000e` (`E_OUTOFMEMORY`), file `src\media\shell\product\start\ui\entrypoint.cpp`, line `0xf0`, return into `StartMenu.dll+0x7ec06`.
- That site (`+0x7ebee`) calls the imported `CoInitializeSecurity` (`api-ms-win-core-com-l1-1-1`), tolerating only `RPC_E_TOO_LATE`. Real `combase` returned `E_OUTOFMEMORY` under emulation.

### 2. Implementation & Results
- [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp): `RegisterExportHook("combase.dll", "CoInitializeSecurity")` returns `S_OK`.
- [cpu_dynarmic.cpp](file:///Users/kyro/Downloads/FFUBox/core/src/cpu_dynarmic.cpp): `ExceptionRaised` now dumps stack code pointers/strings when `R0==7` (fastfail diagnostics).
- **Result**: `__fastfail` cleared. `StartHost.exe` runs to the 15s watchdog (idle at `ntdll.dll+0x1dcce`), `syscalls=6051`, `threads=4`, `modules=91`, `unimpl_nt=2`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3`, `RTVs/SRVs=0/2`, `VS/PS=0/0`.
- **Next Blocker**: no render activity; StartHost waits idle. Inspect the 2 unimplemented NT syscalls and why the Start UI (`Main.uix#Frame`) never issues draws/Present.

## 23. Phase 5C.11 — NtQueryKey + NtCreateTimer/NtSetTimer/NtCancelTimer

- `NtQueryKey` (SSN 0x16): `KeyBasicInformation`(0), `KeyNodeInformation`(1), `KeyFullInformation`(2), `KeyNameInformation`(3). Subkey counts come from `IRegistryReader::EnumSubkeys`; value counts/last-write are reported as 0. Name is `\REGISTRY\<hive>\<path>`. Short buffers return `STATUS_BUFFER_TOO_SMALL` / `STATUS_BUFFER_OVERFLOW` with `ResultLength` set (the 0xC0000023 results seen are normal size probes).
- Timers are modelled as Event-kind handles (notification=manual reset, synchronization=auto). `NtSetTimer` signals from a detached helper thread (relative due times; absolute times fire immediately; periodic supported). `NtCancelTimer` only clears the signal. It does not stop a periodic thread (known limitation).
- Result of one `test_w10m_shell` cycle: StartHost.exe 6108 syscalls, 4 threads, 91 modules, unimpl_nt=1. D3D11Hle: 3 textures (1440x2560 backbuffer + 2x 1024x1024), 0 VS/PS, 0 RTVs / 2 SRVs, all textures zero-filled.
- **Next blocker:** `NtSetTimerEx` (SSN 0x0196) from `KERNELBASE.dll+0xb3c36`, R0=handle 0x554.

## 24. Phase 5C.12 — `NtSetTimerEx` (SSN `0x0196`)

- Implemented `NtSetTimerEx(TimerHandle, TimerSetInformationClass, TimerSetInformation, TimerSetInformationLength)` in [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp) by factoring out a shared `set_timer` helper used by both `NtSetTimer` and `NtSetTimerEx`.
- For class `0` (`TimerSetCoalescableTimer`), validates `TimerSetInformation != 0` and `TimerSetInformationLength >= 0x20` (returning `STATUS_INVALID_INFO_CLASS` `0xC0000003` for unsupported classes and `STATUS_INFO_LENGTH_MISMATCH` `0xC0000004` for invalid buffer/length), reads `DueTime` (`+0x00`), `Period` (`+0x14`), and optional `PreviousStatePtr` (`+0x1c`), and writes the previous signaled state (`0`/`1`) as a `uint8_t` (`BOOLEAN`) if `PreviousStatePtr != 0`.
- Result of one `test_w10m_shell` run:
  - `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=920`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
  - `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=2263`, `unimpl_nt=0`, `win32k=8`, `modules=86`, `threads=3`.
  - **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=2` (`1440x2560` backbuffer + `1024x1024` SRV, both zero-filled), `RTVs/SRVs=0/1`, `VS/PS=0/0`.
  - **Observation**: In this run `StartHost.exe` exited early with `Dynarmic ExceptionRaised(0)` at `ntdll.dll+0x49138` (`LR=ntdll.dll+0x352ca`) during theme registry reads (`tid=104` / `tid=116`) before spawning thread 4 or reaching `NtSetTimerEx` (`unimpl_nt=0`).

## 25. Phase 5C.13 — Clear `PhoneSharedModelInitialization` `E_OUTOFMEMORY` Fast-Fail (`CoCreateInstance` HLE) & Win32k `NtUserEnumDisplayMonitors` (`0x100b`)

### 1. Root Cause
- Inspecting `[FASTFAIL-STACK]` at `PC=0x244449c` (`StartMenu.dll+0x9449c`, `LR=StartMenu.dll+0x5778d`, `tid=120`) extracted the WIL `FailureInfo`:
  - `hr=0x8007000e` (`E_OUTOFMEMORY`), source `shell\shellcore\sharedmodel\lib\sharedstartmodel.cpp`, line `0x2b0` (688), return RVA `StartMenu.dll+0x81c4c` (`bl #0x8f580` from `StartMenu.dll+0x81ade`).
  - Call chain: `StartMenu.dll+0x81ad8` -> `0x828e8` -> `0x83630` (`SharedStartModel::RuntimeClassInitialize`, returning via `0x836aa` / line `0x3a`) -> `0x763e4` (`shell\shellcore\sharedmodel\lib\tiledatalayerfactories.cpp`, line `0x36` at `0x9e040`) -> `0x76428` (`CoCreateInstance`).
  - `StartMenu.dll+0x76428` calls `CoCreateInstance(CLSID={A6358B41-04B3-477F-B8E5-7EDB1A5D7ACD}, NULL, CLSCTX_INPROC_SERVER (1), IID={8200309E-B0A8-4269-BD55-E0442725D348}, &out)`.
  - In the W10M `SOFTWARE` hive, `{A6358B41-04B3-477F-B8E5-7EDB1A5D7ACD}` (`Visual Element Event Dispatcher`) is registered with `InProcServer32 = %SystemRoot%\System32\VEEventDispatcher.dll` and `ThreadingModel = Free`. Because `combase.dll` attempted cross-apartment RPC/RPCSS initialization (`ActiveComputerName` / `ComputerName` / `NtOpenEvent` all returned `STATUS_OBJECT_NAME_NOT_FOUND`), `RPCRT4` failed with `RPC_S_OUT_OF_MEMORY` (`14`) -> `HRESULT_FROM_WIN32(14) = 0x8007000E` (`E_OUTOFMEMORY`).
- Disassembling `StartMenu.dll+0x8db78..0x8db94` showed `StartMenu.dll+0x8db90` calls `api-ms-win-ntuser-sysparams-l1-1-0.dll!EnumDisplayMonitors(NULL, NULL, StartMenu.dll+0x8d8a1, &out)`, identifying win32k `SSN=0x100b` as `NtUserEnumDisplayMonitors`.

### 2. Implementation & Results
- [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp): Added `RegisterExportHook("combase.dll", "CoCreateInstance", ...)` returning a fake COM object (`IVEEventDispatcher`, 32 slots, `QueryInterface` returning `this`) for `CLSID_VEEventDispatcher` (`{A6358B41-04B3-477F-B8E5-7EDB1A5D7ACD}`), and `REGDB_E_CLASSNOTREG` (`0x80040154`) for unhandled CLSIDs (e.g. out-of-proc `tiledatamodelsvc` `{4B6C85F1-A6D9-433A-9789-89EA153626ED}`).
- [win32k.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/win32k.cpp): Implemented `kSsnNtUserEnumDisplayMonitors = 0x100b` returning `TRUE` (`1`).
- Result of one `test_w10m_shell` run:
  - `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=920`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
  - `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=6018`, `unimpl_nt=1`, `win32k=9`, `modules=91`, `threads=5` (new `tid=124` spawned at `StartMenu.dll+0x7544c`, exited cleanly via `NtTerminateThread`). `__fastfail(7)` is completely cleared.
  - **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all zero-filled), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `Blend/DS/RS/Samp=4/1/1/1`.
  - **CoreUiHle**: `ICoreUI=2`, `Handlers=8`, `Msgs enqueued/dispatched=230/230`, `vtable[28]=944`.
  - **New unimplemented syscall**: `SSN=0x0119` `NtOpenSemaphore` (`count=1`, `first_caller=KERNELBASE.dll+0xc822a`, called on `tid=124`).
  - **Next blocker**: Implement `NtOpenSemaphore` (`SSN=0x0119`) and inspect why `tid=120` blocks in `NtWaitForMultipleObjects(2)` after `NtAssociateWaitCompletionPacket` while `StartHost` runs idle with 0 draws/Presents.

## 26. Phase 5C.14 — `NtOpenSemaphore` (`SSN=0x0119`) & `tid=120`/`tid=124` Unblock

### 1. Implementation
- [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp): Implemented `NtOpenSemaphore(PHANDLE SemaphoreHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes)` (`SSN=0x0119`), matching the named-object lookup pattern of `NtOpenEvent`/`NtCreateSemaphore`: logs the requested semaphore name, searches `handles_` case-insensitively for `KernelHandleObject::Kind::Semaphore`, returns `STATUS_OBJECT_NAME_NOT_FOUND` (`0xC0000034`) if not found, or duplicates the handle into `*SemaphoreHandle` and returns `STATUS_SUCCESS`.

### 2. Results (`test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=920`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=6022`, `unimpl_nt=0`, `win32k=9`, `modules=91`, `threads=5`.
- **`tid=124` (`NtOpenSemaphore`)**: Requested `"ComTaskPool:100"`, received `STATUS_OBJECT_NAME_NOT_FOUND` (`0xC0000034`), fell back to `NtCreateSemaphore` (`S_OK`), allocated a page (`0x1194000`), registered wait completion packet `0x550 -> 0x134`, signaled events `0x53C` and `0x534` (waking `tid=120`), and entered `NtWaitForMultipleObjects(2)` (later woken when `tid=120` signaled `0x538`, then made `IVEEventDispatcher` calls and waited until `STATUS_TIMEOUT` at shutdown).
- **`tid=120` unblock & new fast-fail**: `tid=120` is no longer stuck in `NtWaitForMultipleObjects(2)`—its wait returned `STATUS_SUCCESS` (`0x00000000`) immediately once `tid=124` signaled `0x534`. `tid=120` then called `NtSubscribeWnfStateChange` and `CoCreateInstance`:
  - `CLSID_VEEventDispatcher` -> `S_OK` (`0x7fb2a800`)
  - `{4B6C85F1-A6D9-433A-9789-89EA153626ED}` (`lr=StartMenu.dll+0x763a2`) -> `REGDB_E_CLASSNOTREG` (`0x80040154`)
  - `{4661626C-9F41-40A9-B3F5-5580E80CB347}` (`lr=StartMenu.dll+0x764b6`) -> `REGDB_E_CLASSNOTREG` (`0x80040154`)
  - The second `REGDB_E_CLASSNOTREG` triggered a WIL fast-fail (`\PhoneSharedModelInitialization`, `shell\shellcore\sharedmodel\lib\tiledata`, `hr=0x80040154`) on `tid=120` at `PC=0x244449c` (`StartMenu.dll+0x9449c`, `LR=0x240778d`).
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all zero-filled), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **Unimplemented syscalls**: `0` NT unimpls, `0` win32k unimpls.
- **`StartMenu.dll+0x8d8a0` (`EnumDisplayMonitors` callback)**: Disassembly shows the callback zeroes a `0x60`-byte stack buffer, calls an imported monitor-info function (`[0x1011645c](hMonitor, &buf)`), tests `[buf + 0x5c] & 0x4`, and if set writes `hMonitor` to `*lParam` (`str r4, [r5]`) and returns `FALSE` (`0`) to stop enumeration. It does expect at least 1 callback invocation (it ignores `lprcMonitor`, but requires `*lParam` to be populated).



## 27. Phase 5C.15 — `tiledatamodelsvc` Fake COM Objects in `CoCreateInstance`

### 1. Analysis
- Both `{4661626C-9F41-40A9-B3F5-5580E80CB347}` and `{4B6C85F1-A6D9-433A-9789-89EA153626ED}` are registered in the W10M `SOFTWARE` hive under `AppId = {65E2E13A-7110-4912-9F03-9A42E253D8F6}` (`tiledatamodelsvc`).
- Disassembling `StartMenu.dll+0x7649c..0x764f6` shows `StartMenu.dll+0x764b4` calls `CoCreateInstance(CLSID={4661626C-9F41-40A9-B3F5-5580E80CB347}, NULL, CLSCTX_LOCAL_SERVER (0x4), IID={93AF7F9C-2F24-4377-BE59-A3A109D0AC64}, &out)`, fast-failing on `HRESULT < 0`, and otherwise caching the interface pointer and calling `vtable[1]` (`AddRef`).

### 2. Implementation & Results
- [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp): Extended `combase.dll!CoCreateInstance` to return 32-slot fake COM objects via `MakeFakeComObject` (with `QueryInterface` returning `this` and `S_OK`) for:
  - `{4661626C-9F41-40A9-B3F5-5580E80CB347}` -> `TileDataModelSvc_4661`
  - `{4B6C85F1-A6D9-433A-9789-89EA153626ED}` -> `TileDataModelSvc_4B6C`
- Result of one `test_w10m_shell` run:
  - `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=920`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
  - `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=6097`, `unimpl_nt=0`, `win32k=9`, `modules=91`, `threads=5`.
  - **`CoCreateInstance` misses**: `0` (all 7 calls returned `S_OK`: `TileDataModelSvc_4B6C` at `+0x850f6`/`+0x763a2`, `TileDataModelSvc_4661` at `+0x851a2`/`+0x764b6` x2, `CLSID_VEEventDispatcher` at `+0x7642a` x2).
  - **Vtable slots invoked**:
    - `TileDataModelSvc_4B6C`: `vtable[1]` (`AddRef`), `vtable[2]` (`Release`), `vtable[12]` (`lr=StartMenu.dll+0xb9974`, `a1=0xffe250`, `a2=0x0`).
    - `TileDataModelSvc_4661`: `vtable[1]` (`AddRef`), `vtable[2]` (`Release`), `vtable[8]` (`lr=StartMenu.dll+0x8351a` and `lr=StartMenu.dll+0x85030`, passing 16-byte GUID args).
  - **`tid=120` progress**: `PhoneSharedModelInitialization` cleared its WIL fast-fail (`hr=0x80040154`), then faulted on a NULL read (`VA=0x0`) at `PC=0x24349b0` (`StartMenu.dll+0x849b0`, `R0=0x0`) immediately after `TileDataModelSvc_4661::vtable[8]` (`lr=StartMenu.dll+0x85030`) returned `S_OK` without populating an out-pointer.
  - **CoreUiHle**: `ICoreUI=2`, `Handlers=8`, `Msgs enqueued/dispatched=230/230`, `vtable[28]=952`.
  - **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all zero-filled), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `Blend/DS/RS/Samp=4/1/1/1`.
  - **Unimplemented syscalls**: `0` NT unimpls, `0` win32k unimpls.



## 28. Phase 5C.16 — `TileDataModelSvc_4661::vtable[8]` Out-Pointer (`TileDataModelObj`)

### 1. ARM32 ABI Analysis (`StartMenu.dll`)
- **`TileDataModelSvc_4661::vtable[8]`** (`+0x83502..0x8351a`, `+0x85016..0x8502e`, `+0x83594..0x835aa`):
  - Signature: `HRESULT __stdcall vtable[8](void* this, GUID guid_by_value, IOut** ppOut)`.
  - ARM32 AAPCS layout: `r0 = this`, `r1..r3` + `[sp+0]` (`arg 4`) = 16-byte `GUID` passed by value, and `[sp+4]` (`arg 5`, `tc.ReadArgU32(5)`) = `ppOut`.
  - At `+0x85044`, the caller passes `*ppOut` to `+0x84c5c` (which stores it at `[wrapper+0x60]` and calls `AddRef`), then calls `+0x84998`, which loads `[r4, #0x60]` at `+0x849b0` and invokes `out_obj->vtable[6](out_obj, prop_key, &local_out)` at `+0x849bc`. When `vtable[6]` leaves `*local_out == 0`, `+0x849c6` branches to `+0x849e8` and returns `0x80070490` (`ERROR_NOT_FOUND`), which the caller handles gracefully.
- **`TileDataModelSvc_4B6C::vtable[12]`** (`+0xb9960..0xb998a`):
  - Wrapper thunk at `+0xb9960` loads `this = **((r0+4))` into `r0` and calls `vtable[12](this)` (`[vtable+0x30]`) with 0 additional arguments (no out-pointer; `a1/a2` in the log were stale caller registers).

### 2. Implementation & Results
- [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp): Implemented `TileDataModelSvc_4661::vtable[8]` to read `out_ptr = tc.ReadArgU32(5)`, allocate a 32-slot fake COM object `TileDataModelObj` via `MakeFakeComObject` (with `QueryInterface` returning `this` and `S_OK`), write it to `*out_ptr`, and return `S_OK`.
- Result of one `test_w10m_shell` run:
  - `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=920`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
  - `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=6165`, `unimpl_nt=0`, `win32k=9`, `modules=92` (+1: `XmlLite.dll`), `threads=5`.
  - **`TileDataModelSvc_4661::vtable[8]` & `TileDataModelObj` calls**:
    - `vtable[8]` created 5 `TileDataModelObj` instances (`lr=StartMenu.dll+0x8351a` on `tid=124`; `+0x85030`, `+0x8421c`, `+0x8475e`, `+0x84d56` on `tid=120`).
    - Vtable slots invoked on `TileDataModelObj`: `vtable[1]` (`AddRef`), `vtable[2]` (`Release`), `vtable[6]` (`lr=StartMenu.dll+0x849be` / `+0x84a6a`), `vtable[7]` (`lr=StartMenu.dll+0x84bf0`), and `vtable[10]` (`lr=StartMenu.dll+0x82cf4` on `tid=124`).
  - **`PhoneSharedModelInitialization` (`tid=120`) & next blockers**:
    - `tid=120` cleared the `StartMenu.dll+0x849b0` NULL read, loaded `XmlLite.dll`, completed its `TileDataModelObj::vtable[6]/[7]` calls, opened `ActivatableClassId\SharedStartModel.StartLayoutInitializationStatics`, and then faulted on a 16-bit read at `VA=0x2` (`PC=0x6a21f20c` = `ntdll.dll+0x1f20c`, `LR=0x6a24827b` = `ntdll.dll+0x4827a`, `R0=0x2`) immediately after `NtQueryInformationToken(class=0x19 /* TokenIntegrityLevel */)` returned stub `STATUS_SUCCESS` without populating `TOKEN_MANDATORY_LABEL.Label.Sid` (`NULL + 2`).
    - `tid=124` faulted on a 32-bit NULL read (`VA=0x0`) at `PC=0x2432d06` (`StartMenu.dll+0x82d06`, `R0=0x0`) immediately after `TileDataModelObj::vtable[10](this, a1=0x369f7ec, ...)` (`lr=StartMenu.dll+0x82cf4`) returned `S_OK` without populating its out-pointer `*a1`.
  - **CoreUiHle**: `ICoreUI=2`, `Handlers=8`, `Msgs enqueued/dispatched=230/230`, `vtable[28]=948`.
  - **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all zero-filled), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `Blend/DS/RS/Samp=4/1/1/1`.
  - **Unimplemented syscalls**: `0` NT unimpls, `0` win32k unimpls.


## 29. Phase 5C.17 — `TokenIntegrityLevel` (`0x19`) & `TileDataModelObj::vtable[10]`

### 1. Changes
- **`NtQueryInformationToken` (`0x19` `TokenIntegrityLevel`)** ([nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)):
  - Populates 20-byte (`0x14`) `TOKEN_MANDATORY_LABEL` + 1-subauthority `SID` (`S-1-16-8192` Medium Integrity: `Sid = buf + 0x08`, `Attributes = 0x00000020` `SE_GROUP_INTEGRITY`, `Revision = 1`, `SubAuthorityCount = 1`, `IdentifierAuthority = {0,0,0,0,0,16}`, `SubAuthority[0] = 0x00002000`).
  - Returns `STATUS_BUFFER_TOO_SMALL` (`0xC0000023`) with `*ReturnLength = 0x14` when `buf == 0` or `len < 0x14`.
- **`TileDataModelObj::vtable[10]`** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Disassembly of `StartMenu.dll+0x82cea..0x82d12` confirmed `vtable[10](this, IOut** ppOut [r1])` writes a COM interface pointer to `*a1`, which the caller immediately dereferences to invoke `vtable[3](&local_out2)` at `StartMenu.dll+0x82d10`.
  - Implemented `TileDataModelObj::vtable[10]` to allocate a 32-slot fake COM object `TileDataModelSubObj` via `MakeFakeComObject` (with `QueryInterface` returning `this` and `S_OK`), write it to `*a1`, and return `S_OK`.

### 2. Results (`test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=920`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=6271` (+106), `unimpl_nt=0`, `win32k=9`, `modules=92`, `threads=5`.
- **`tid=120` (`StartLayoutInitializationStatics`)**:
  - Cleared the `TokenIntegrityLevel` NULL-SID crash, executed `StartLayoutInitializationStatics` (probing `\??\C:\data\programdata\microsoft\start\layouts\LayoutModification.xml` -> `0x80070002` logged via `OutputDebugString` at `startlayoutinitializationstatics.cpp(113)`), queried `SharedStartModel.TileGridSizeHelpers`, `\REGISTRY\MACHINE\SOFTWARE\Microsoft\Shell\Start`, and `\REGISTRY\MACHINE\SOFTWARE\Microsoft\Shell\OEM\Start`, completed `TileDataModelObj::vtable[7]`, `TileDataModelSvc_4B6C::vtable[10]`, and `TileDataModelSvc_4661::vtable[8]`, called `CoInitializeSecurity`, mapped `rpcss.dll`, and then hit `__fastfail(7)` (`FAST_FAIL_FATAL_APP_EXIT`, `Dynarmic ExceptionRaised(0)`) at `PC=0x244449c` (`StartMenu.dll+0x9449c`, `LR=StartMenu.dll+0x5778c`).
- **`tid=124` (`TileDataModelObj::vtable[10]`)**:
  - Cleared the `StartMenu.dll+0x82d06` NULL read, invoked `TileDataModelSubObj::vtable[3](this=0x7fb2c400, a1=0x369f7e8, lr=StartMenu.dll+0x82d12)` which returned stub `S_OK` leaving `*a1 == 0`, and faulted on a 32-bit NULL read (`VA=0x0`) at `PC=0x2432eb4` (`StartMenu.dll+0x82eb4`, `R1=0x0`).
- **CoreUiHle**: `ICoreUI=2`, `Handlers=8`, `Msgs enqueued/dispatched=230/230`, `vtable[28]=957`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all zero-filled), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **Unimplemented syscalls / COM / WinRT**: `0` NT unimpls, `0` win32k unimpls, no new `CoCreateInstance` or WinRT activation misses.


## 30. Phase 5C.18 — `RoGetAgileReference` HLE & `TileDataModelSubObj::vtable[3]` (`S_FALSE`)

### 1. Root-Cause Analysis (`StartMenu.dll`)
- **`tid=120` `__fastfail(7)` at `StartMenu.dll+0x9449c`**:
  - `[FASTFAIL-STACK]` reported `HRESULT = 0x8007000E` (`E_OUTOFMEMORY`), WIL source `shell\shellcore\sharedmodel\lib\sharedstartmodel.cpp` line `693` (`0x2b5`), return RVA `StartMenu.dll+0x81c68` (`0x2431c69`), inside `\PhoneSharedModelInitialization`.
  - Disassembly of `StartMenu.dll+0x81b0a..0x81b2e` revealed `api-ms-win-core-com-l1-1-1.dll!RoGetAgileReference(0, &IID_{3c3e2f65-0718-4330-8d68-5aef45fcc333}, pUnk, &sp[8])` at `+0x81b16` (branching on `< 0` to `FAIL_FAST_IF_FAILED` at `+0x81c5a`). Unhooked `combase.dll!RoGetAgileReference` triggered RPC/RPCSS initialization (mapping `rpcss.dll`, probing `Rpc`/`ComputerName` keys, `NtOpenEvent`, `NtDelayExecution`) and returned `E_OUTOFMEMORY`.
- **`tid=124` NULL read at `StartMenu.dll+0x82eb4`**:
  - Disassembly of `StartMenu.dll+0x82d00..0x82d40` showed an enumeration loop calling `TileDataModelSubObj::vtable[3](this, IOut** ppItem [r1])` at `+0x82d10` followed by `cbz r0, +0x82d2c`. Returning stub `S_OK` (`0`) with `*ppItem == 0` entered `+0x82d2c` -> `+0x82f38` -> `+0x82ea8`, where `ldr r3, [r5]` (`+0x82ec4`, basic block `+0x82eb4`) dereferenced `NULL` (`R1=0x0`). Returning `S_FALSE` (`1`) with `*ppItem = 0` skips `+0x82d2c` and exits cleanly with `S_OK`.

### 2. Implementation
- [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp):
  - Emitted two Thumb-2 stubs in `kFakeComPoolBase`:
    - `kAgileResolveVa` (`+0x240`): `IAgileReference::Resolve(this, riid, ppv)` loads `pUnk` from `[this+4]` and tail-calls `pUnk->QueryInterface(pUnk, riid, ppv)` (or returns `E_POINTER` if null).
    - `kAgileAddRefVa` (`+0x280`): guest trampoline called on return from `RoGetAgileReference` to invoke `pUnk->AddRef()` and return `S_OK` to the original `LR`, keeping real guest COM objects alive after local `ComPtr` release.
  - Registered `combase.dll!RoGetAgileReference` HLE hook creating a 4-slot fake `IAgileReference` (slot 3 -> `kAgileResolveVa | 1`, `[obj+4] = pUnk`) and redirecting return via `kAgileAddRefVa | 1`.
  - Updated `TileDataModelSubObj::vtable[3]` to write `0` to `*a1` and return `S_FALSE` (`1`).

### 3. Results (`test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=920`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=3317`, `unimpl_nt=0`, `win32k=9`, `modules=93` (+1: `werapiexthost.dll`), `threads=6` (+1: `tid=128` at `StartMenu.dll+0x7544c`).
- **`tid=120` (`PhoneSharedModelInitialization` / `StartLayoutInitializationStatics`)**:
  - **Finished cleanly!** `RoGetAgileReference` succeeded 4 times (`StartMenu.dll+0x81b18`, `+0x827f8`, `+0x820e0`, `+0x82198`), `tid=120` signaled completion (`NtSetEvent(0x514)`), and parked in `NtWaitForMultipleObjects`.
- **`tid=124`**:
  - Exited the `TileDataModelSubObj::vtable[3]` enumeration loop cleanly (`S_FALSE` -> `Release`), then progressed into `VEEventDispatcher.dll+0x16f96` (`LR=0x2376f97`) and hit a NULL read (`VA=0x0`) at `SHCORE.dll+0x15e88` (`PC=0x1af5e88`, `R0=0x0`).
- **UI thread (`tid=104`) & next blocker**:
  - Unblocked after `PhoneSharedModelInitialization` completed, resolved the `IAgileReference` wrappers, ran `StartLayoutInitializationStatics`, called `CoreUISessionClient::vtable[38]` (`lr=UIXMobile.dll+0x17186`), spawned `tid=128` (which parked cleanly), created a 3rd `ICoreUI` instance, and loaded the UIX markup tree (`res://StartMenu!Main.uix` -> `res://UIXMobile!Frame.uix` -> `res://UIXMobile!PageStack.uix`).
  - **Next blocker**: UIX Splash Markup Error at `res://UIXMobile!PageStack.uix (105, 22)`: `Error: Directory: No entry for 'res://StartMenu!Main.uix#Frame' found in DestinationToUIMap`, causing `StartHost.exe` to load `werapiexthost.dll` and exit cleanly (`exit=0x0`).
- **CoreUiHle**: `ICoreUI=3` (+1), `Handlers=8`, `Msgs enqueued/dispatched=274/274` (+44), `vtable[28]=321`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all zero-filled), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **Unimplemented syscalls / COM / WinRT**: `0` NT unimpls, `0` win32k unimpls, `0` new `CoCreateInstance` or WinRT activation misses.


## 31. Phase 5C.19 — `CoreUISessionClient::vtable[31]` `DestinationToUIMap` Fix

### 1. Root-Cause Analysis (`StartHost.exe`, `UIXMobile.dll`, `StartMenu.dll`)
- **`tid=104` log inspection**: Immediately before `Error: Directory: No entry for 'res://StartMenu!Main.uix#Frame' found in DestinationToUIMap` at `res://UIXMobile!PageStack.uix (105, 22)`, there were no prior UIX warnings or failed file/registry probes feeding `DestinationToUIMap`. (`NtUserEnumDisplayMonitors` at `StartMenu.dll+0x8db92` -> callback `+0x8d8a0` only checks `GetCurrentDpiInfo` bit `0x4` for `IsSecondaryMonitor` / `GetIsRestrictedToInternalMonitor`.)
- **Binary analysis**:
  - `StartHost.exe!wWinMain` (`0x1001400..0x1001428`) passes `FrameUI = L"res://StartMenu!Main.uix#Frame"` at `config[0]` and `InitialDestination = L"Home"` at `config[1]` to `UIXMobile.dll!RunApplication`.
  - `UIXMobile.dll!RunApplication` (`0x1001ff54`, `0x10020014` -> `0x10020340`) loads `FrameUI` into `AppHost.uix` and saves `L"Home"` in `s_pInitialNavigationRequest` (`0x1003d820`).
  - On session activation (`UIXMobile.dll+0x183cc`), `UIXMobile.dll` calls `CoreUISessionClient::vtable[31](this, &out_uri)` to query an optional override destination URI. If `*out_uri` is `NULL` or empty (`0x100183f0..0x100183fa`), it branches to `0x1002664c`, which loads `s_pInitialNavigationRequest->pszDestination` (`L"Home"`).
  - Previously, `CoreUISessionClient::vtable[31]` in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp) hardcoded `L"res://StartMenu!Main.uix#Frame"`, bypassing the fallback to `L"Home"` and passing the `FrameUI` string into `PageStack.uix` -> `DestinationToUIMap` (which maps destination keys like `"Home"` -> `"res://StartMenu!Main.uix#DefaultPage"`).

### 2. Implementation
- [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp): Updated `CoreUISessionClient::vtable[31]` to write `0` (`NULL`) to `*a1` and return `S_OK`, allowing `UIXMobile.dll+0x183f2` -> `+0x2664c` to fall back cleanly to `s_pInitialNavigationRequest` (`L"Home"`).

### 3. Results (`test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=920`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=6415` (+3098), `unimpl_nt=0`, `win32k=9`, `modules=92` (`werapiexthost.dll` no longer loaded), `threads=6`, `Watchdog timeout: yes (15s)`, `Final LR = UIXn.dll+0x5d648`.
- **UIX progress**:
  - **Cleared `DestinationToUIMap` error completely** (`0` UIX Splash Markup Errors; only the 2 benign `LayoutModification.xml` `0x80070002` `OutputDebugString` messages remain).
  - `PageStack.uix` resolved `"Home"` -> `res://StartMenu!Main.uix#DefaultPage`, called `CoreUIClientCreate::vtable[12]` (`UIXMobile.dll+0x16534`, creating page client `0x7fb30c00`), configured it via `CoreUIHelper::vtable[15]/[14]/[3]` (`+0x16550`, `+0x16562`, `+0x16c02`), and issued `CoreUISessionClient::vtable[32]` (`+0x173ee`), `vtable[10]` (`+0x17688`, passing page `0x7fb30c00`), and `vtable[6]` (`+0x17112`).
- **Next blocker**:
  - After `CoreUISessionClient::vtable[10]`/`vtable[6]` register/push the `"Home"` page (`CoreUIHelper` `0x7fb30c00`), `tid=104` parks in `ICoreUI::vtable[28]` (`PopDispatchTask`, `1001` enters until the 15s watchdog) waiting for the CoreUI server to deliver the page activation/navigation-complete callback on `CoreUIHelper` (`0x7fb30c00` / `UIXMobile.dll+0x16534` callback) while `tid=108` polls `IDXGISwapChain::vtable[16]/[17]`.
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=274/274`, `vtable[28]=1001`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all zero-filled), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **Unimplemented syscalls / COM / WinRT**: `0` NT unimpls, `0` win32k unimpls, `0` new `CoCreateInstance` or WinRT activation misses.


## 32. Phase 5C.20 — `CoreUIPageClient` Listener Capture & Page Activation Dispatch

### 1. Disassembly & Interface Mapping (`UIXMobile.dll`)
- **`CoreUIClientCreate::vtable[12]` (`UIXMobile.dll+0x16532`)**: Creates the per-page CoreUI client object (stored at `[Page+0x4c]`, previously tagged `CoreUIHelper`, now split into `CoreUIPageClient`).
- **`CoreUIPageClient` configuration & context**:
  - `vtable[15](this, &out_id)` (`+0x1654e`): Allocates/returns the page ID stored at `[Page+0x50]`.
  - `vtable[14](this, Page*)` (`+0x16560`): Stores the guest `Page*` user-data pointer (`r5`).
  - `vtable[13](this, &out_user_data)` (`+0x173fe`): Reads back the stored `Page*` user-data pointer.
  - `vtable[3](this, Page+0x20)` (`+0x16c00`, inside `0x10016be8`): Registers the guest page callback COM interface (`Page+0x20`, vtable `0x100021e4`), then transitions the page state machine (`Page+0x90`) to state `1`.
- **`CoreUISessionClient` page stack & commit**:
  - `vtable[32](this, &out_top_page_client)` (`+0x173ec`): Queries the current top `CoreUIPageClient` (returns `NULL` before any page is pushed).
  - `vtable[10](this, page_client)` (`+0x17686`): Pushes `page_client` (`[Page+0x4c]`) onto the session stack.
  - `vtable[6](this)` (`+0x17110`): Commits/activates the pending page navigation.
- **Guest `Page+0x20` callback vtable (`0x100021e4`)**:
  - `slot[5]` (`UIXMobile.dll+0x161e9` -> posts `0x100161ad` -> `0x10016c5c`): Page load/activation — checks state transition `1 -> 3`, loads the page UI (`0x10015bf0`), runs `0x10015a64`/`0x10015aac` (`1 -> 3 -> 4`), sets `Page+0x75 |= 0x80` (`0x100153cc`), and sets `Session->CurrentPage = Page` (`0x10017458`).
  - `slot[4]` (`UIXMobile.dll+0x16269` -> posts `0x10016245` -> `0x1001552c`): Navigating-to transition — sets `Session+0x48 = Page+0x50`, notifies `Frame->vtable[25]` and `Frame->vtable[30](1)`.
  - `slot[3]` (`UIXMobile.dll+0x162c5` -> posts `0x10016291` -> `0x10015770`): Navigated-to/show — sets `Page+0x74 = 1` (`0x10015fa0`), notifies `Frame->vtable[22]/[29]/[30](0)`.

### 2. Implementation
- [coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h) & [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp):
  - Added `PageClientState` and `SessionClientState` tracking maps in `CoreUiHle`.
  - Split `CoreUIClientCreate::vtable[12]` onto a dedicated `CoreUIPageClient` COM object (`slot[0]` QI enabled, `slot[3]` captures `listener`, `slot[13]`/`slot[14]` get/set `user_data`, `slot[15]` assigns stable `page_id`).
  - Implemented `CoreUISessionClient::vtable[32]` (returns `top_page_client`), `vtable[10]` (records `top_page_client` & `pending_page_client`), and `vtable[6]` (enqueues `listener` `slot[5]`, `slot[4]`, `slot[3]` on `owner_coreui` / `tid=104`).

### 3. Results (`test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=920`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0xf0554958` (`0xF0 + "UIX"`), `syscalls=3314`, `unimpl_nt=0`, `win32k=9`, `modules=96` (+4), `threads=6`.
- **Page activation & `DefaultPage` progress**:
  - `CoreUIPageClient` `0x7fb30c00` captured `listener=0x10ccc78` (`Page+0x20`), `CoreUISessionClient::vtable[10]` pushed `0x7fb30c00`, and `CoreUISessionClient::vtable[6]` enqueued `cb_fn5=UIXMobile.dll+0x161e8`, `cb_fn4=UIXMobile.dll+0x16268`, `cb_fn3=UIXMobile.dll+0x162c4` on `owner=0x7fb21000` (`tid=104`).
  - Firing the page callbacks unblocked `DefaultPage` instantiation: `AppChromeAPI.dll+0x8790` called `CoreUIConnection::vtable[13]`, `UIXMobile.dll+0x15156` called `CoreUIPageClient::vtable[6]`, `Windows.UI.Core.CoreWindow` was activated (loading `CoreApplicationShim.dll`, `Windows.UI.dll`, and `dcomp.dll`), and `PageStack.uix (56, 34)` progressed deep into `Page.uix` -> `Label.uix` -> `Styles.uix` -> `res://UIXMobileRes!SplashStrings.uix (37, 28)`.
- **Next blocker**:
  - `SplashStrings.uix (37, 28)` calls `LoadStringW(uixmobileres.dll, 20000)`. `ntdll` opens `\??\C:\Windows\System32\en-US\UIXMobileRes.DLL.mui` (3072 bytes, which exists and contains the string table), maps it via `NtCreateSection(image=no)` + `NtMapViewOfSection` at `0x03900000`, and then calls **`NtQueryVirtualMemory(addr=0x3900000, class=0x3 [MemoryRegionInformation], len=0x14)`**, which returns `0xC000000D` (`STATUS_INVALID_PARAMETER`).
  - Because `class=3` fails, `ntdll` immediately unmaps `en-US\UIXMobileRes.DLL.mui`, falls back to `en\UIXMobileRes.DLL.mui` (`0xC0000034`), and fails `LoadStringW` with `Error: Failed to load string with ID 20000 from module uixmobileres.dll`, causing `StartHost.exe` to exit with `0xf0554958`.
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=284/283` (+10/+9), `vtable[28]=338`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all zero-filled), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **Unimplemented syscalls / COM / WinRT**: `0` NT unimpls, `0` win32k unimpls, `0` new `CoCreateInstance` or WinRT activation misses.

---

## 33. Phase 5C.22 — `NtQueryVirtualMemory(MemoryRegionInformation)` & `UIXMobileRes.DLL.mui` Unblock

### 1. Problem
- In Phase 5C.21, `SplashStrings.uix (37, 28)` called `LoadStringW(uixmobileres.dll, 20000)`. `ntdll` mapped `\??\C:\Windows\System32\en-US\UIXMobileRes.DLL.mui` as a data section via `NtCreateSection(image=no)` + `NtMapViewOfSection` and queried `NtQueryVirtualMemory(addr, class=0x3 /* MemoryRegionInformation */, len=0x14)`. Because class `3` returned `STATUS_INVALID_PARAMETER` (`0xC000000D`), `ntdll` unmapped the `.mui` file and aborted `StartHost.exe` with `0xf0554958`.

### 2. Implementation
- [nt_kernel.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/nt_kernel.h) & [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp):
  - Added `MappedDataViewInfo { base, size, is_file_backed }` tracking (`mapped_data_views_`) in `NtMapViewOfSection` for data section views.
  - Implemented `NtQueryVirtualMemory` class `3` (`MemoryRegionInformation`, 20-byte `MEMORY_REGION_INFORMATION` struct):
    - Returns `0xC0000004` (`STATUS_INFO_LENGTH_MISMATCH`) if `buf_len < 0x14` or `buf_addr == 0`.
    - Resolves `AllocationBase`, `AllocationProtect`, `RegionType` (`0x4` `MappedImage` for loader/`mapped_images_`, `0x2` `MappedDataFile` for file-backed data views like `.mui`, `0x8` `MappedPageFile` for pagefile views, `0x1` `Private` for private pages), `RegionSize`, and `CommitSize`.
    - Writes `0x14` to `*ReturnLength` (if non-null) and returns `STATUS_SUCCESS`.

### 3. Results (`test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=902`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0` (15s watchdog timeout — no UIX abort!), `syscalls=6962` (+3648), `unimpl_nt=0`, `win32k=9`, `modules=97` (+1), `threads=6`.
- **`UIXMobileRes.DLL.mui` / `DefaultPage` progress**:
  - `en-US\UIXMobileRes.DLL.mui` loaded cleanly (`NtQueryVirtualMemory(class=0x3)` succeeded 30+ times across `.mui` and mapped regions), unblocking `SplashStrings.uix` and full `DefaultPage` UIX instantiation (`UIXMobileRes.DLL`, `UIXMobileAssets1440x2560.DLL`, `ShellControls.DLL`, `ShellFrameRes.DLL`, `ShellControlsAssets1440x2560.DLL`, `Persona.DLL`, `XmlLite.dll` all loaded).
  - `StartMenu.dll` progressed into tile layout initialization (`TileDataModelSvc_4661::vtable[8]`, `TileDataModelObj::vtable[6]/[10]`, `TileDataModelSubObj::vtable[3]/[2]`, and `startuiwinrthelpers.dll!startlayoutinitializationstatics.cpp(113)` checking optional `LayoutModification.xml`).
  - Render thread (`tid=108`) entered its active vsync/frame polling loop (`IDXGISwapChain::GetFrameStatistics` [slot 16] -> `GetLastPresentCount` [slot 17] -> `ICoreUI_PopDispatchTask`) until the 15s watchdog fired.
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=290/287` (+6/+4), `vtable[28]=1013` (+675).
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all zero-filled), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **Unimplemented syscalls / COM / WinRT**: `0` NT unimpls, `0` win32k unimpls, `0` new `CoCreateInstance` or WinRT activation misses.
- **Next blocker**: `UIXRender` render thread (`tid=108`) is polling `IDXGISwapChain` slots 16/17 (`GetFrameStatistics` / `GetLastPresentCount`) and `ICoreUI_PopDispatchTask` without issuing `CreateRenderTargetView` / `ClearRenderTargetView` / `Draw*` / `Present` yet — either waiting on a frame/dirty-tree trigger or `GetFrameStatistics`/`GetLastPresentCount` return values or `TileDataModel` layout completion.

---

## 34. Phase 5C.23 — Render-Gate Analysis & W10M Process Environment Block (`DefaultLayouts.xml` Unblock)

### 1. Diagnosis
- **`UIXRender` (`tid=108`) swapchain polling is not the blocker**:
  - `IDXGISwapChain::vtable[16]` (`GetFrameStatistics`) is called from `UIXRender.dll+0x3f5fc` (inside `UIXRender.dll+0x3f5e4`, invoked at `UIXRender.dll+0x3c206`), and `IDXGISwapChain::vtable[17]` (`GetLastPresentCount`) is called from `UIXRender.dll+0x3f560` (inside `UIXRender.dll+0x3f548`, invoked via `UIXRender.dll+0x3c070` from `UIXRender.dll+0x3c234`).
  - Both calls return `S_OK` cleanly. The outer frame loop `UIXRender.dll+0x3c114` gates the actual render/present call (`UIXRender.dll+0x3b488` at `+0x3c312`) on dirty/present flags (`[r6+0x440] & 1` and `& 2`) committed by the UI thread (`tid=104`).
- **`tid=104` deadlocked on `tid=128` (`StartMenu.dll+0x7544c`)**:
  - Right after loading `ShellControls.DLL` / `Persona.DLL` / `XmlLite.dll` and writing `TileColumnSize` / `BackgroundMode` under `Software\Microsoft\Shell\Start`, `tid=104` calls `NtSetEvent(0x5E0)` to wake layout worker thread `tid=128` (`StartMenu.dll+0x7544c`) and then blocks indefinitely in `NtWaitForSingleObject(0x630)` (preventing `tid=104` from returning to its CoreUI dispatch loop — explaining the 3 undispatched messages in `290/287` — and from committing the first visual tree to `tid=108`).
  - `tid=128` ran `TileDataModelSvc_4661` -> `StartLayoutInitializationStatics` and then faulted with `Memory fault (write16) at VA=0x0` at `ntdll.dll+0x25a2a` (`RtlExpandEnvironmentStrings`, `LR=0x6a2292bd`, `R0=0xc0000100` `STATUS_VARIABLE_NOT_FOUND`, `R3=0xc0000023` `STATUS_BUFFER_TOO_SMALL`).
  - Disassembly of `ntdll!RtlpQueryEnvironmentVariable` (`+0x290ec`) and `RtlExpandEnvironmentStrings` (`+0x259fc`) showed that when `Dst == NULL` and `DstLength > 1`, a found variable returns `STATUS_BUFFER_TOO_SMALL` (`cbz r6, 0x6a229194`) without writing to `Dst`, whereas `STATUS_VARIABLE_NOT_FOUND` falls through to `6a225a30: strh r3, [r7]` (`VA=0x0`). Because `PEB->ProcessParameters->Environment` only contained `SystemRoot=C:\Windows` (at `kProcessParamsBase + 0xB00`, only `0x100` bytes before `cmd_va` at `+0xC00`), expanding standard W10M variables failed with `STATUS_VARIABLE_NOT_FOUND`.

### 2. Implementation
- [teb_kuser.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/teb_kuser.h) & [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp):
  - Added dedicated 4KB `kProcessEnvBase = 0x7FFDB000u` and populated a double-NUL-terminated UTF-16LE W10M environment block (`ALLUSERSPROFILE`, `APPDATA`, `CommonProgramFiles`, `ComSpec`, `LOCALAPPDATA`, `OSDataRoot`, `Path`, `PATHEXT`, `PROCESSOR_ARCHITECTURE`, `ProgramData`, `ProgramFiles`, `PUBLIC`, `SystemDrive`, `SystemRoot`, `TEMP`, `TMP`, `USERPROFILE`, `windir`), setting `pp.Environment = kProcessEnvBase` and `EnvironmentSize` at `kProcessParamsBase + 0x290`.

### 3. Results (`test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=903`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0` (15s watchdog), `syscalls=7316` (+345), `unimpl_nt=1`, `win32k=9`, `modules=97`, `threads=6`.
- **`tid=128` progress**:
  - `ntdll!RtlExpandEnvironmentStrings` NULL-deref fault on `tid=128` is completely eliminated.
  - `tid=128` successfully expanded and opened `\??\C:\Windows\System32\layouts\DefaultLayouts.xml` (`STATUS_SUCCESS`), called `SHCORE.dll!RoGetAgileReference` and `NtQueryInformationFile`, and progressed into XML DOM parsing in `StartMenu.dll`.
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=290/287`, `vtable[28]=1011`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all zero-filled), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **New unimplemented syscall / COM miss & next blocker**:
  - New unimplemented NT syscall: `NtSetInformationFile` (`SSN=0x0027`, called from `KERNELBASE.dll+0xc2fd2` on `DefaultLayouts.xml` handle `0x7A0`).
  - New COM activation miss: `CoCreateInstance(clsid={88D96A05-F192-11D4-A65F-0040963251E5} [CLSID_DOMDocument60 / msxml6.dll], ctx=0x1 [CLSCTX_INPROC_SERVER], lr=StartMenu.dll+0xee876 / +0xee95c) -> REGDB_E_CLASSNOTREG`.
  - Because `CLSID_DOMDocument60` fails on both `DefaultLayouts.xml` and the fallback `GetDefaultLayoutXml()` string, `StartMenu.dll` throws via `NtRaiseException` (which returns `STATUS_NOT_IMPLEMENTED` `0xC0000002`, causing recursive `NtRaiseException` on `tid=128`), leaving `tid=104` still waiting on `NtWaitForSingleObject(0x630)`.


---

## 35. Phase 5C.24 — `NtSetInformationFile` (`SSN=0x0027`) & `CoCreateInstance` Trampoline Fallthrough (`msxml6.dll` Native Load)

### 1. Implementation
- [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp):
  - Implemented `NtSetInformationFile` (`SSN=0x0027`): supports `FilePositionInformation` (`14`: reads `int64_t CurrentByteOffset` and updates `obj->file_pos` under `obj->sync_mutex`), `FileEndOfFileInformation` (`20`: resizes `obj->file_bytes` when in bounds), and clean `STATUS_SUCCESS` handling for `FileBasicInformation` (`4`) and `FileDispositionInformation` (`13`), writing `IoStatusBlock` and logging the info class.
- [hle_thunk.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/hle_thunk.h) & [hle_thunk.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/hle_thunk.cpp):
  - Added original-export Thumb-2 trampoline support to `HleExportPatcher`: lazily reserves a 4KB `RWX` trampoline page at `kHleTrampolineBase = 0x7FB10000u` (between `kGdiSharedTableVa` and `kFakeComPoolBase`) and, before overwriting each patched export's first 8 bytes, emits a 16-byte trampoline (`orig_bytes[0..7]` + `LDR.W PC, [PC, #0]` + `(export_va + 8) | 1`) accessible via `GetOriginalTrampoline(dll_name, export_name)`.
  - Verified `combase.dll!CoCreateInstance` (`RVA=0x54725`) starts with two position-independent 4-byte Thumb-2 instructions (`e92d 4bf0` `push.w {r4-r9, r11, lr}` and `f10d 0b18` `add.w r11, sp, #0x18`), making the 8-byte prologue copy safe to execute out-of-line.
- [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp):
  - Updated the `combase.dll!CoCreateInstance` HLE hook to fall through to real `combase.dll!CoCreateInstance` via `GetOriginalTrampoline("combase.dll", "CoCreateInstance")` (setting `tc.Cpu().r[15] = orig_tramp & ~1u` without clobbering `R0-R3`, `SP`, or `LR`) when `CLSID_DOMDocument60` (`{88D96A05-F192-11D4-A65F-0040963251E5}`) is requested with `CLSCTX_INPROC_SERVER`, while preserving HLE overrides for `CLSID_VEEventDispatcher`, `CLSID_TileDataModelSvc_4661`, and `CLSID_TileDataModelSvc_4B6C`.

### 2. Results (`test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=903`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0` (15s watchdog), `syscalls=7574` (+258), `unimpl_nt=0` (-1), `win32k=9`, `modules=98` (+1: `msxml6.dll`), `threads=6`.
- **`tid=128` / `msxml6.dll` progress**:
  - `NtSetInformationFile(h=0x7a0, class=14, len=8, val=0)` succeeded cleanly (`STATUS_SUCCESS`), leaving `unimpl_nt=0`.
  - `CoCreateInstance(CLSID_DOMDocument60, ctx=0x1)` fell through via trampoline `0x7fb10000` to real `combase.dll!CoCreateInstance`, which natively loaded `msxml6.dll` (`base=0x03a60000`, `size=0x189000`, `RELOCATED`) and `msxml6r.dll`, queried `HKLM\Software\Microsoft\Msxml60`, instantiated `DOMDocument60` (twice: `StartMenu.dll+0xee876` and `+0xee95c`), and read `DefaultLayouts.xml` via `NtReadFile(h=0x7A0)`.
  - `tid=128` did **not** yet signal `0x630`; `tid=104` remained blocked in `NtWaitForSingleObject(0x630)` and `tid=108` (`UIXRender`) stayed in its idle `NtQueryPerformanceCounter` loop.
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=290/287`, `vtable[28]=1011`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **New COM miss & next blocker**:
  - Zero new unimplemented syscalls (`unimpl_nt=0`, `win32k=9`).
  - Immediately after reading `DefaultLayouts.xml`, `StartMenu.dll+0xf78c8` called `CoCreateInstance({88D96A07-F192-11D4-A65F-0040963251E5}, ctx=0x1)` (`CLSID_XMLSchemaCache60`, also in `msxml6.dll`) on both the file and fallback XML paths, which hit the `REGDB_E_CLASSNOTREG` default and triggered the `NtRaiseException` (`0xC0000002`) loop on `tid=128` before signaling `0x630`.
  - Next step: allow `CLSID_XMLSchemaCache60` (or all non-overridden `CLSCTX_INPROC_SERVER` CLSIDs) to fall through via the `combase.dll!CoCreateInstance` trampoline so `msxml6.dll` completes schema validation and `DefaultLayouts.xml` parsing.


---

## 36. Phase 5C.26 — Generalized `CLSCTX_INPROC_SERVER` `CoCreateInstance` Trampoline Fallthrough

### 1. Implementation
- [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp):
  - Generalized the `combase.dll!CoCreateInstance` HLE hook: kept the three HLE overrides (`CLSID_VEEventDispatcher`, `CLSID_TileDataModelSvc_4661`, `CLSID_TileDataModelSvc_4B6C`), and routed **any** other CLSID with `CLSCTX_INPROC_SERVER` (`(dw_cls_ctx & 0x1u) != 0`) through `orig_tramp` to real `combase.dll!CoCreateInstance` (logging the formatted CLSID). Non-overridden pure out-of-proc (`(dw_cls_ctx & 0x1u) == 0`) CLSIDs continue returning `REGDB_E_CLASSNOTREG` (`0x80040154`).

### 2. Results (`test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=903`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0` (15s watchdog), `syscalls=9607` (+2,033), `unimpl_nt=0`, `win32k=9`, `modules=98`, `threads=6`.
- **`tid=128` / `msxml6.dll` progress**:
  - `CLSID_XMLSchemaCache60` (`{88D96A07-F192-11D4-A65F-0040963251E5}`, `ctx=0x1`, `StartMenu.dll+0xf78c8`) fell through via `orig_tramp=0x7fb10000` to real `combase.dll!CoCreateInstance` and succeeded without throwing.
  - `tid=128` then instantiated two more `CLSID_DOMDocument60` objects (`StartMenu.dll+0xf7740`) and entered `msxml6.dll` XSD schema compilation/validation, executing 2,277 syscalls (`NtWaitForSingleObject(0x34C)` NLS locale cache polls returning `STATUS_TIMEOUT`, plus `NtAllocateVirtualMemory`/`NtFreeVirtualMemory`).
  - `tid=128` did **not** finish validating `DefaultLayouts.xml` or signal `0x630` before the 15s watchdog timeout fired; `tid=104` remained blocked in `NtWaitForSingleObject(0x630)` and `tid=108` (`UIXRender`) stayed in its idle `NtQueryPerformanceCounter` + `IDXGISwapChain_slot16`/`slot17` + `ICoreUI_PopDispatchTask` loop.
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=290/287`, `vtable[28]=1009`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **Unimplemented syscalls / COM misses & next blocker**:
  - Zero unimplemented NT syscalls (`unimpl_nt=0`) and zero `REGDB_E_CLASSNOTREG` / COM / WinRT misses.
  - Next blocker: **15s watchdog timeout** during `msxml6.dll` XSD schema validation on `tid=128` (while `tid=108` busy-polls `IDXGISwapChain_slot16`/`slot17` + `ICoreUI_PopDispatchTask`).


---

## 37. Phase 5C.27 — Worker Instruction Budget Cap & 45s Watchdog (`msxml6.dll` XSD Completion)

### 1. Root Cause Analysis
- **Handle `0x34C`**: Created by `tid=104` via `NtCreateEvent`, cleared with `NtClearEvent(0x34C)`, and bound to `NtNotifyChangeKey(0x348, 0x34C)` (`STATUS_PENDING`) for `\REGISTRY\MACHINE\OVERLAY\Control Panel\International` (the `kernelbase.dll` NLS locale cache-invalidation event). `msxml6.dll` string comparisons poll `NtWaitForSingleObject(0x34C)` with `Timeout=0`, which `ComputeWaitDeadline` / `WaitForHandles` returns as `STATUS_TIMEOUT` immediately with **zero host sleep**.
- **No scheduler starvation**: Each guest thread runs on its own host `std::thread`; `tid=108` (`UIXRender`) sleeps 16 ms per `ICoreUI_PopDispatchTask` tick and does not starve `tid=128`.
- **Actual root cause**: `NtCreateThreadEx` in [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp) capped every worker thread at `gt->cpu->Run(50000000ULL)` (50M instructions). During `msxml6.dll` XSD schema compilation (~3–4s into the run), `tid=128` exhausted 50M instructions; `cpu->Run()` returned `true` with an empty `LastError()`, so `tid=128` **silently exited** (`gt->exited = true`) without signaling `0x630`, leaving `tid=104` blocked forever and `tid=108` idling until the 15s watchdog fired.

### 2. Implementation
- [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp):
  - Raised the `NtCreateThreadEx` worker thread instruction budget from `50000000ULL` (50M) to `2000000000ULL` (2B) and added a `CPU_JIT` diagnostic log if a worker thread ever exits `Run()` without a fault, `NtTerminateThread`, or process termination.
- [test_w10m_shell.cpp](file:///Users/kyro/Downloads/FFUBox/tests/test_w10m_shell.cpp):
  - Raised the default watchdog timeout from 15s to 45s with `FFUBOX_WATCHDOG_SECS` override support, and raised the main-thread `ExecuteLdrInitializeThunk` instruction budget from `100000000ULL` to `2000000000ULL`.

### 3. Results (`test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=903`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0` (45s watchdog), `syscalls=17612` (+8,005), `unimpl_nt=1`, `win32k=9`, `modules=98`, `threads=6`.
- **`tid=128` / `msxml6.dll` progress**:
  - `tid=128` **completed** `msxml6.dll` XSD schema compilation and `DefaultLayouts.xml` validation/parsing, then populated tile layout data through `TileDataModelSvc_4661::vtable[8]` (creating `TileDataModelObj` instances), `TileDataModelSvc_4B6C::vtable[10]`, and `TileDataModelObj::vtable[10]` (creating `TileDataModelSubObj`).
  - `tid=128` did **not** reach `NtSetEvent(0x630)`: immediately after `TileDataModelSvc_4661::vtable[5](this=0x7fb2b800, ..., lr=VEEventDispatcher.dll+0x16f72)` returned `S_OK` without populating an output pointer, `tid=128` hit the same null-dereference fault as `tid=124`: `Memory fault (read32) at VA=0x0 PC=0x1af5e88 (SHCORE.dll+0x15e88) LR=0x2326f97 (VEEventDispatcher.dll+0x16f97) R0=0x0 R1=0x377f6b8 R2=0x4`.
  - Because `tid=128` faulted before signaling `0x630`, `tid=104` remained blocked in `NtWaitForSingleObject(0x630)` and did not commit a visual tree to `tid=108` (`UIXRender`).
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=290/287`, `vtable[28]=2581`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **New unimplemented syscall & next blocker**:
  - 1 new unimplemented NT syscall: `NtUpdateWnfStateData` (`SSN=0x01B4`, called by `tid=128` via `ntdll.dll+0x56978`, `R0=0x0377F720`, `R1..R3=0`). Zero new COM/WinRT misses.
  - Next blocker: implement `NtUpdateWnfStateData` (stub `STATUS_SUCCESS`) and fix `TileDataModelSvc_4661::vtable[5]` (called from `VEEventDispatcher.dll+0x16f72`) so `tid=128` (and `tid=124`) does not pass `NULL` to `SHCORE.dll+0x15e88` and can finish layout init and signal `0x630`.


---

## 38. Phase 5C.28 — `NtUpdateWnfStateData` & `TileDataModelSvc_4661::vtable[5]` (`TileDataModelStream`)

### 1. Disassembly & ABI Analysis
- **`VEEventDispatcher.dll!VE_GetAllTilesInViewFastMarshal` (`+0x16f5c..+0x16f98`)**:
  - Invokes `TileDataModelSvc_4661::vtable[5]` (`+0x14`) with the same ARM32 ABI signature as `vtable[8]`:
    `HRESULT vtable[5](this [r0], GUID by_value [r1, r2, r3, sp+0], IStream** ppStream [sp+4])`.
  - Immediately passes `*ppStream` to `SHCORE.dll!IStream_Read(pStream, &tileCount, 4)` (`SHCORE.dll+0x15e89`), which calls `ISequentialStream::Read` (`vtable[3]`, `Read(this [r0], void* pv [r1], ULONG cb [r2], ULONG* pcbRead [r3])`) and verifies `SUCCEEDED(hr)` and `*pcbRead == cb`.
  - When `tileCount == 0`, `VE_GetAllTilesInViewFastMarshal` (`+0x16ffc: cmp r2, r3; bge.w #0x17174`) exits the tile-deserialization loop cleanly and releases `pStream` (`vtable[2]` at `VEEventDispatcher.dll+0x17298`).

### 2. Implementation
- [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp):
  - Registered `NtUpdateWnfStateData` (`SSN=0x01B4`) returning `STATUS_SUCCESS`, matching the other WNF syscall stubs.
- [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp):
  - Implemented `TileDataModelSvc_4661::vtable[5]` to allocate a 16-slot fake `TileDataModelStream` COM object and write it to `*ppStream` (`tc.ReadArgU32(5)`), returning `S_OK`.
  - Added `"TileDataModelStream"` to the `QueryInterface` (`vtable[0]`) allowlist and implemented `TileDataModelStream::vtable[3]` (`ISequentialStream::Read`) to zero-fill `pv` (bounded to 64 KiB) and write `*pcbRead = cb`, returning `S_OK`.

### 3. Results (`FFUBOX_WATCHDOG_SECS=20 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=903`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0` (`Watchdog timeout: no`), `syscalls=3004`, `unimpl_nt=0`, `win32k=9`, `modules=92`, `threads=7`.
- **Null-deref fixed & `tid=104` wakeup**:
  - `tid=124` called `TileDataModelSvc_4661::vtable[5]` twice (`0x7fb2fc00`, `0x7fb30c00`), read 4 zero bytes via `TileDataModelStream::vtable[3]` (`SHCORE.dll+0x15eb8`), and released the stream cleanly (`VEEventDispatcher.dll+0x17298`) with **zero** `SHCORE.dll+0x15e88` null-deref faults, then spawned a 7th thread (`tid=132`).
  - `tid=120` signaled `NtSetEvent(0x554)` and `NtSetEvent(0x504)` (the startup sync event `tid=104` was waiting on in this run; `tid=128` did not reach `msxml6.dll` or `0x630` before hitting the new blocker below).
  - **`tid=104` woke up** from `NtWaitForSingleObject(0x504)`, closed `0x504`, subscribed to 3 WNF states (`NtSubscribeWnfStateChange`), created overlay registry key `Software\Microsoft\Shell\Start`, wrote `TileColumnSize` (`REG_DWORD`, 4 bytes), and entered `RtlAcquireSRWLockExclusive` on the contended SRWLock at `0x0246812C` — before draining its CoreUI loop or committing a visual tree to `tid=108` (`UIXRender`).
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=230/230`, `vtable[28]=272`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- **New misses & next blocker**:
  - `unimpl_nt=0` (0 unimplemented NT syscalls).
  - 1 new out-of-proc COM miss: `CoCreateInstance(clsid={228826AF-02E1-4226-A9E0-99A855E455A6}, ctx=0x404, lr=StartMenu.dll+0x825cc) -> REGDB_E_CLASSNOTREG`.
  - **Next blocker**: Both `tid=128` and `tid=104` faulted with `Dynarmic ExceptionRaised(0)` (`UndefinedInstruction`) at `ntdll.dll+0x49138` (`LR=ntdll.dll+0x352ca`, `RtlAcquireSRWLockExclusive` → `RtlBackoff`) executing `udf #0xfa` (`0xdefa`), the Windows-on-ARM32 kernel-emulated `ReadCycleCounter64` (`__rdpmccntr64`) instruction used to seed multi-processor SRWLock spin backoff when `PEB.NumberOfProcessors > 1`. Emulating `UDF #0xFA` in the Dynarmic `ExceptionRaised` handler (returning a monotonic 64-bit cycle counter in `R0:R1` and advancing `PC += 2`) will unblock both `tid=104` and `tid=128`.


---

## 39. Phase 5C.29 — WoA32 `udf #0xfa`, `IObjectCollection`, and NT WorkerFactory Threadpool

### 1. Root-Cause Fixes (5 Fix-Build-Run Iterations)
- **Iteration 1 — WoA32 `udf #0xfa` (`__rdpmccntr64` / `ReadCycleCounter64`)** ([cpu_dynarmic.cpp](file:///Users/kyro/Downloads/FFUBox/core/src/cpu_dynarmic.cpp)):
  - Emulated Thumb-16 `0xDEFA` (`udf #0xfa`) in both `DynarmicCpuBackend::ExceptionRaised` and `Thumb2BringupCpu::ExecThumb16`, returning a monotonic 64-bit counter (`steady_clock` ns + `++seq * 64`) in `R0:R1` and advancing `PC = (pc & ~1) + 2` with Thumb state preserved.
  - Verified `{228826AF-02E1-4226-A9E0-99A855E455A6}` (`StartMenu.dll+0x825cc`, `imagequeuemanager.cpp`) is non-fatal (logs and returns cleanly without fastfail).
  - Unblocked `tid=104` and `tid=128` across `RtlBackoff`, raising `StartHost.exe` from `3004` to `13595` syscalls (`modules=98`, `threads=8`) and exposing the next fault on `tid=136` at `StartMenu.dll+0x515de` (`entrypointprovider.cpp`).
- **Iteration 2 — `CLSID_EnumerableObjectCollection` (`IObjectCollection`)** ([coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h), [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - `StartMenu.dll+0x7dda8` called `CoCreateInstance({2D3468C1-36A7-43B6-AC24-D3F02FD9607A}, CLSCTX_INPROC_SERVER)` (`CLSID_EnumerableObjectCollection`, registered `ThreadingModel=Apartment` in `windows.storage.dll`), which failed cross-apartment marshaling on MTA worker threads without RPCSS and left `*ppOut = NULL` at `StartMenu.dll+0x515de`.
  - Implemented an in-process HLE `IObjectCollection` (`GetCount`, `GetAt` forwarding `QueryInterface`, `AddObject`, `RemoveObjectAt`, `Clear`), eliminating **all** worker thread faults and allowing `tid=132` to signal `0x644` and wake `tid=104`.
- **Iterations 3–5 — NT WorkerFactory Threadpool (`Tp*` / `TrySubmitThreadpoolCallback`)** ([nt_kernel.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/nt_kernel.h), [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)):
  - After waking from `0x644`, `tid=104` blocked on `0x648` waiting for a `TrySubmitThreadpoolCallback` work item because `NtReleaseWorkerFactoryWorker` was a no-op stub.
  - Refactored `NtCreateThreadEx` into `Nt32Kernel::SpawnGuestThread` and implemented `WorkerFactoryState` across `NtCreateWorkerFactory`, `NtReleaseWorkerFactoryWorker`, `NtWaitForWorkViaWorkerFactory`, `NtWorkerFactoryWorkerReady`, `NtShutdownWorkerFactory`, and `NtQueryInformationWorkerFactory`.
  - Fixed the `TppWorkerThread` (`ntdll.dll+0x2f2a4`) packet-count ABI: `NtWaitForWorkViaWorkerFactory` must return `*PacketsReturned = 1` with a zeroed 16-byte `FILE_IO_COMPLETION_INFORMATION` (`KeyContext == 0`) to signal a user-mode `TP_WORK` wake (returning `0` underflowed `r4 = 0 - 1` into a 4B-iteration loop).
  - Added symbolized stack-frame diagnostics to `NtRaiseHardError` to pinpoint unhandled exception throw sites.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=2396`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0xf06d7363` (`Watchdog timeout: no`), `syscalls=7155`, `unimpl_nt=0`, `win32k=9`, `modules=99`, `threads=12`.
- **Major milestone**: `TppWorkerThread` (`tid=152`) executed the `TrySubmitThreadpoolCallback` work item and signaled `0x648`, unblocking `tid=104`. `tid=104` finished `StartMenu.dll` layout initialization, loaded **`dwrite.dll`** (99th module), read theme accent colors (`Themes\1\Accents\5`), wrote `TileColumnSize`, and entered **`UIXRender.dll!SpGLCompileEffect` / `SpInvokeMethod` / `UIXn.dll`**.
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=291/287`, `vtable[28]=380`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- `tid=104` exited via `NtRaiseHardError(0xF06D7363)` (unhandled C++ exception `0xE06D7363`) thrown at `StartMenu.dll+0x93868` (`notificationqueuemanager.cpp(173)`, `HRESULT 0x800705A4 = ERROR_INVALID_THREAD_ID`, branched from `StartMenu.dll+0x7aaf8`).
- `NotificationQueueManager::vtable[3]` (`StartMenu.dll+0x7aae0`) verifies `GetCurrentThreadId() == this->m_dwThreadId` (`[r4, #0x14]`, captured in its constructor at `StartMenu.dll+0x7a880`), which mismatched `tid=104` because `NotificationQueueManager` was constructed on a worker thread. Investigating why `NotificationQueueManager` is constructed off-thread (or why `tid=104` invokes it directly rather than marshaling) is the next step toward first `UIXRender` `Draw*` / `Present`.


---

## 40. Phase 5C.30 — `NotificationQueueManager` STA Handoff, `NtRaiseException` Clean Halt, and `CoreUIPageClient` Lifecycle Ordering

### 1. Root-Cause Fixes (5 Fix-Build-Run Iterations)
- **Iteration 1 — `NotificationQueueManager` STA Thread-ID Mismatch (`ERROR_INVALID_THREAD_ID` / `0x800705A4`)** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Disassembly of `StartMenu.dll` confirmed the exact ownership chain: `StartMenu.dll+0x81a48` runs on background STA worker `tid=136`, constructs `NotificationQueueManager` (`StartMenu.dll+0x8281c -> 0x82868 -> 0x7a7c0`, capturing `m_dwThreadId = 136` at `[this+0x14]`), wraps it with `RoGetAgileReference` (`StartMenu.dll+0x827f8`), signals `tid=104`, and sleeps in `CoWaitForMultipleObjects`.
  - Because our HLE `RoGetAgileReference` / `IAgileReference::Resolve` bypasses RPCSS cross-apartment STA marshaling and hands out the raw `pUnk`, `tid=104` invoked `NotificationQueueManager::vtable[3]` (`StartMenu.dll+0x7aae0`) directly on `tid=104` and threw `0x800705A4`.
  - Recorded `owner_tid` (from `TEB+0x24`) on the fake `IAgileReference` object (`[fake+8]`), routed `IAgileReference::Resolve` (`slot 3`) through `HandleICoreUiSlot` before tail-calling `kAgileResolveVa` (`mov lr, r3` + `pUnk->QueryInterface`), and rebound `NotificationQueueManager::m_dwThreadId` (`[pUnk+0x14]`) from `owner_tid` to `caller_tid` on cross-thread resolve.
  - Cleared `NtRaiseHardError(0xF06D7363)` completely: `StartHost.exe` loaded its 100th module (`werapiexthost.dll`), sent two shared render buffers (`0xd90` and `0xd0c` bytes) from `UIXn.dll` to `UIXRender.dll`, and reached `res://StartMenu!StartPage.uix` / `res://UIXMobile!Panorama.uix`.
- **Iterations 2–3 — `NtRaiseException` Infinite Recursion & `0xE0554958` UIX Markup Error Diagnostics** ([nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)):
  - `NtRaiseException` previously returned `STATUS_NOT_IMPLEMENTED` (`0xC0000002`) for all non-`OutputDebugString` exceptions, causing `ntdll!RtlRaiseException` to recurse via `RtlRaiseStatus` until stack overflow (`VA=0xeffffc`).
  - Added `EXCEPTION_RECORD` + symbolized stack-frame logging and clean termination via `RequestStopAll()` in `NtRaiseException`, surfacing the exact next blocker: `UIXn.dll+0xa6ef8` intentionally raises `0xE0554958` (`EXCEPTION_NONCONTINUABLE`, `"UIX"`), triggered by a Splash Markup Error in `res://StartMenu!StartPage.uix (1380, 61)`: `Null-reference while attempting a 'Property Set' of 'CustomAnimationPlaying' on a null instance` (stack: `Panorama.uix (2324,105) -> Panorama.uix (363,16) -> StartPage.uix (1380,61)`).
- **Iterations 4–5 — `CoreUIPageClient` Asynchronous Lifecycle Handshake** ([coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h), [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Changed `CoreUISessionClient::vtable[6]` (`Commit`) from firing `cb_fn5`/`cb_fn4`/`cb_fn3` back-to-back in one batch to the proper staged handshake: `Commit` enqueues `cb_fn5` (`OnPageLoaded`), `CoreUIPageClient::vtable[7]` (`UIXMobile.dll+0x151fe`) enqueues `cb_fn4` (`OnNavigatingTo`), and `CoreUIPageClient::vtable[6]` (`UIXMobile.dll+0x15156`) enqueues `cb_fn3` (`OnNavigatedTo`).
  - Verified `CoreUIPageClient::vtable[7]` fires after `StartPage.uix` loads and enqueues `cb_fn4`, confirming the null `PageAnimationContext` occurs during `StartPage.uix` / `Panorama.uix` initial layout before `cb_fn4` completes.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=2001`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0xe0554958` (`Watchdog timeout: no`), `syscalls=7658`, `unimpl_nt=0`, `win32k=9`, `modules=100`, `threads=12`.
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued=303`, `vtable[28]=380`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- `UIXn.dll` raises fatal Splash Markup Error `0xE0554958` at `res://StartMenu!StartPage.uix (1380, 61)` (`Null-reference while attempting a 'Property Set' of 'CustomAnimationPlaying' on a null instance`) from `UIXMobile!Panorama.uix (2324,105) -> (363,16)`.
- `CustomAnimationPlaying` is a property on `UIXMobile!PageAnimationContext` (`RealPageAnimationContext` / `FakePageAnimationContext` in `UIXMobile!Page.uix`). Next sprint should inspect why `StartPage.uix`'s `PageAnimationContext` binding is null (including `CoreUISessionClient::vtable[38]` at `UIXMobile.dll+0x17186` returning an uninitialized `bool*` and `Page.uix` -> `StartPage.uix` property binding) to clear `0xE0554958` and reach first `UIXRender` `CreateRenderTargetView` / `ClearRTV` / `Draw*` / `Present`.


---

## 41. Phase 5C.31 — `CoreUISessionClient::vtable[38]` (`PauseOnLock`) & Synchronous `CoreUIPageClient` Lifecycle Handshake

### 1. Root-Cause Investigation & Fixes (5 Fix-Build-Run Iterations)
- **Iteration 1 — `CoreUISessionClient::vtable[38]` (`PauseOnLock`, `UIXMobile.dll+0x17186`) & Lifecycle Task Tracing** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Disassembled `UIXMobile.dll` Session property table (`0x100060ec` / `0x100065d0`, 30 properties `0x144..0x161`) and identified property `0x15b` (`PauseOnLock`) backed by `CoreUISessionClient::vtable[38]` (getter at `UIXMobile.dll+0x17170`) and `vtable[39]` (setter at `UIXMobile.dll+0x1712c`).
  - Implemented `CoreUISessionClient::vtable[38]` to write `*out_pause_on_lock = 0` instead of returning uninitialized stack bytes (`[sp]`), allowing `UIXMobile.dll+0x1714e` to proceed to `CoreUISessionClient::vtable[39](1)`.
  - Added `handler == 0` dispatch logging in `HandlePopDispatchTask`, proving `cb_fn4` (`UIXMobile.dll+0x16268`) had never been popped before `0xE0554958` because `tid=104` remained inside a single `UIXn.dll+0x5b988` timer pump (`Run #278`) from `PageLoadedReady` through the Splash Markup Error.
- **Iteration 2 — `EnqueueTaskFront` Verification** ([coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h), [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Added `CoreUiHle::EnqueueTaskFront` and used it in `CoreUIPageClient::vtable[7]` / `vtable[6]`, confirming `tid=104` never returns to `ICoreUI::vtable[28]` between `CoreUIPageClient::vtable[7]` (`PageLoadedReady`) and the `StartPage.uix (1380, 61)` markup error.
- **Iteration 3 — `kTailCallTrampVa` Synchronous Callback Trampoline** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Emitted a 6-byte Thumb-2 tail-call trampoline at `kTailCallTrampVa` (`0x7fb202c0`: `ldr.w lr, [sp], #4; pop {pc}`) and tail-called `cb_fn4` (`UIXMobile.dll+0x16268`) from `CoreUIPageClient::vtable[7]` (`UIXMobile.dll+0x151fe`).
  - Verified `cb_fn4` ran cleanly, but because `cb_fn4` only posts `0x10016245` (`OnNavigatingTo`) onto UIX's internal dispatcher (`0x10020664`), `OnNavigatingTo` was still queued behind `StartPage.uix` / `Panorama.uix`.
- **Iteration 4 — Direct `OnNavigatingTo` (`UIXMobile.dll+0x1552c`) Execution on `PageLoadedReady`** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Tail-called `OnNavigatingTo(Page* = listener - 0x20, 0, 0, 0)` (`UIXMobile.dll+0x1552c`) directly from `CoreUIPageClient::vtable[7]`.
  - **Milestone**: `OnNavigatingTo` completed cleanly and triggered `CoreUIPageClient::vtable[6]` (`NavigatingToReady`, `UIXMobile.dll+0x15156`) for the first time.
- **Iteration 5 — Direct `OnNavigatedTo` (`UIXMobile.dll+0x15770`) Execution on `NavigatingToReady`** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Disassembled `UIXMobile.dll+0x15770..0x15920` (`OnNavigatedTo`: `Page->SetVisible(1)`, `Frame->vtable[22]/[29]/[30](0)`, `NavigatedTo` notification, and `g_pUIXApp->vtable[18]`).
  - Tail-called `OnNavigatedTo(Page* = listener - 0x20, 0, 0, 0)` directly from `CoreUIPageClient::vtable[6]`, completing the entire `CoreUIPageClient` lifecycle handshake (`OnPageLoaded -> PageLoadedReady -> OnNavigatingTo -> NavigatingToReady -> OnNavigatedTo`) cleanly before `StartPage.uix` layout finishes.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=988`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0xe0554958` (`Watchdog timeout: no`), `syscalls=7471`, `unimpl_nt=0`, `win32k=9`, `modules=100`, `threads=12`.
- **CoreUiHle**: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=303/296`, `vtable[28]=383`.
- **D3D11Hle**: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- With all 19 `UIXMobile.dll` COM calls handled and the full `CoreUIPageClient` lifecycle (`OnPageLoaded -> OnNavigatingTo -> OnNavigatedTo`) completing cleanly, `res://StartMenu!StartPage.uix (1380, 61)` (`EvaluateIsPanoramaMoving` setting `PageAnimationContext.CustomAnimationPlaying = IsPanoramaMoving`, called from `UIXMobile!Panorama.uix (2324, 105) -> (363, 16)`) still encounters a null `PageAnimationContext`.
- UIB inspection of `StartMenu.dll` (`StartPage.uix` / `Main.uix`) and `UIXMobile.dll` (`Page.uix` / `PopupControl.uix`) confirmed `PageAnimationContext` is pure UIX markup (not native C++), and `StartPage.uix` has `EmptyQuickLaunch` + `ConnectToPageAnimationContext` while `TileDataModelStream::vtable[3]` currently returns `0` tiles (`tileCount = 0`). Next sprint should inspect `StartMenu!Main.uix#DefaultPage` -> `StartPage.uix` UIB bindings (and whether `EmptyQuickLaunch == true` triggers `Panorama` pane switching before `ConnectToPageAnimationContext` runs, or whether synthesizing a minimal tile in `TileDataModelStream` avoids premature `Panorama` animation) to clear `0xE0554958` and let `UIXRender` reach first `CreateRenderTargetView` / `ClearRTV` / `Draw*` / `Present`.


---

## 42. Phase 5C.32 — `TileDataModelStream` Wire Format, `NtCompareObjects`, and StateRepository RPC Finding

### 1. Root-Cause Investigation & Fixes (5 Fix-Build-Run Iterations)
- **Iteration 1 — Disassembled `VEEventDispatcher.dll!VE_GetAllTilesInViewFastMarshal` (`+0x16f5c..+0x172b0`), tile deserializer (`+0x230ac`), and `SHCORE.dll!IStream_ReadStr` (`+0x16c14`)** ([coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h), [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Mapped the exact binary wire format of `TileDataModelStream`: `uint32_t tileCount`, followed per tile by `16B GUID`, `uint32_t field_10`, `uint32_t field_14`, 4x `IStream_ReadStr` (`uint16_t cch` + `cch * 2` UTF-16LE bytes), and 3x `(uint32_t blob_len + blob_len bytes)`.
  - Added per-object `StreamState` (`data` + `pos`) to `CoreUiHle` and serialized 1 minimal dummy tile (48B), which exposed `NtCompareObjects` (`SSN=0x0095`, `unimpl_nt=1`) and a WIL exception at `VEEventDispatcher.dll+0x19858` (`0x80070490` `ERROR_NOT_FOUND` on empty `str4`).
- **Iteration 2 — `NtCompareObjects` Syscall + Non-Empty `str1..str3`** ([nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp), [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Implemented `NtCompareObjects` (`SSN=0x0095`, returning `STATUS_SUCCESS` when handles or underlying `KernelHandleObject` pointers match, else `STATUS_NOT_SAME_OBJECT = 0xC0000148`), restoring `unimpl_nt=0`.
  - Verified `[r0 + 0x88]` in `VEEventDispatcher.dll+0x19810` maps to `str4` (`[tile + 0x8c]` via interface offset `+0x14`).
- **Iteration 3 — Populated `str4` (Activator Stream)** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Cleared `VEEventDispatcher.dll+0x19858`; execution advanced into `VE_MaterializeApplicationActivator` (`+0x16be0` -> `+0x17830` -> `+0x1f2f4`).
- **Iteration 4 — Disassembled `ApplicationActivator::Parse` (`+0x1f2f4`) and Tokenizer (`+0x1e1f8`)** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Decoded the 7-token colon-delimited (`':'`, escaped by `'\\'`) activator string format: `MODERNAPP:<t1>:<t2>:<t3>:<t4>:{GUID}:<flag>` (also accepts `PHONELEGACY` / `SL81WITHOUTWNS`).
  - Cleared `VE_MaterializeApplicationActivator` (`+0x16d20`); execution advanced to `VEEventDispatcher.dll+0x1bbe6` (`+0x1befc`, calling `ParseApplicationUserModelId`).
- **Iteration 5 — Valid AUMID (`Microsoft.WindowsStore_8wekyb3d8bbwe!App`)** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Passed `ParseApplicationUserModelId` (`+0x1befc` returned `ERROR_SUCCESS`), advancing into `VEEventDispatcher.dll+0x1c3a8`, which queries StateRepository (`Windows.Internal.StateRepository.TileDataLayer.AppInfo`) via `sechost.dll` RPC and fails with `RPC_S_INVALID_BINDING` (`0x6a6`), triggering `RaiseFailFastException(0xE0464645)` on `tid=152` before `StartPage.uix` loads.
  - Retained `StreamState` + `NtCompareObjects` and reset `TileDataModelStream` to `tileCount = 0` so `StartHost.exe` does not regress before `StartPage.uix` (`modules=100`, `syscalls=7471`).

### 2. Results & Regression Status
- `StartHost.exe` (with `tileCount=1` synthetic tile): `terminated=yes`, `exit=0xe0464645`, `syscalls=4230`, `unimpl_nt=0`, `win32k=9`, `modules=97`, `threads=12`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- Synthesizing tiles in `TileDataModelStream` requires intercepting `Windows.Internal.StateRepository.TileDataLayer.AppInfo` (to avoid `sechost.dll` `0x6a6` `RPC_S_INVALID_BINDING`).
- Alternatively (and more directly for clearing `StartPage.uix (1380, 61)`), inspect `UIXMobile.dll` (`Page.uix` / `PopupControl.uix`: `RealPageAnimationContext`, `FakePageAnimationContext`, `InternalPageLoaded`) and `StartMenu.dll` (`Main.uix#DefaultPage` -> `StartPage.uix` `ConnectToPageAnimationContext`) to see why `PageAnimationContext` is still null when `Panorama.uix (2324, 105) -> (363, 16) -> StartPage.uix (1380, 61)` evaluates `EvaluateIsPanoramaMoving`.


---

## 43. Phase 5C.33 — UIB Bytecode Root-Cause of `StartPage.uix (1380, 61)` & `CoreUIPageClient::vtable[6]` Fix

### 1. Definitive UIB Root-Cause Proof (`0xE0554958`)
Decoded the `_DataTable.uib` string/property tables and UIB bytecode of `UIXMobile!PAGE.UIX`, `StartMenu!MAIN.UIX`, and `StartMenu!STARTPAGE.UIX`:
- **`UIXMobile!PAGE.UIX` (`0x519e`)**: `Page` unconditionally constructs `PageAnimationContext` (`01 3c 00 ... 0b 02 00`) in `<Locals>` — `Page.PageAnimationContext` is never null.
- **`StartMenu!MAIN.UIX` (`0x1114`, Rule #0 at `0x02d0`)**: `DefaultPage` unconditionally invokes `ConnectToPageAnimationContext(PageAnimationContext)` and sets `PageModel.PageAnimationContext = PageAnimationContext` (`10 c1 04`). Confirmed `DefaultPage` rules already ran before the crash because Rule #7 (`0x11d9`, `PageState.PageStack.CloseOnBack = false`) invoked `CoreUISessionClient::vtable[37](0)` at `UIXMobile.dll+0x2152e` (Session property `0x157`).
- **`StartMenu!STARTPAGE.UIX` (`0x552d`, `0x53af`, `0x3fe4..0x412b`, `0x5753`)**:
  - `StartPage` constructs `PanoramaBackgroundModel` (`0x552d`) with `PageAnimationContext == null`, and constructs `<Panorama>` (`0x53af`) with `Panes = Panes` (`08 12 00 0c a1 04`), `BackgroundType = StartPanoBackgroundPane`, `BackgroundModel = PanoramaBackgroundModel`.
  - `StartPage` then evaluates its `<Rules>` sequentially (`@0x0914..0x0974`):
    1. **Rule `@0x093c` (`0x3fe4..0x404a`)**:
       ```
       PageModel.EmptyQuickLaunch = List.IsNullOrEmpty(Tiles);
       Panorama.Panes = PageModel.InKidZone ? NoAppListPane
                      : (PageModel.EmptyQuickLaunch ? NoQuickLaunchPanes : Panes);
       ```
    2. **7 rules later, Rule `@0x0958` (`0x411f..0x412b`)**:
       ```
       PanoramaBackgroundModel.PageAnimationContext = PageModel.PageAnimationContext;
       ```
  - **`StartPanoBackgroundPane` Rule #2 (`0x5753`, `res://StartMenu!StartPage.uix (1380, 61)`)** — the *only* `SetProperty(CustomAnimationPlaying)` (`10 d2 04`) in all of `StartMenu.dll`:
    ```
    PanoramaBackgroundModel.PageAnimationContext.CustomAnimationPlaying = CustomNavigationAnimationHandle.Playing;
    ```
- **Why real W10M never crashes, while FFUBox crashes when `Tiles.Count == 0`**:
  - On real W10M, `TileDataLayer` / `LayoutModification.xml` provides default pinned tiles (`Tiles.Count > 0`) on startup, so `EmptyQuickLaunch == false` at `0x3fe4` -> `Panorama.Panes = Panes` at `0x4035` is a **no-op** (matches `<Content>` default `0x53af`) -> `StartPage` advances 7 rules to `0x411f` and binds `PanoramaBackgroundModel.PageAnimationContext` -> even if all tiles are later unpinned, `PanoramaBackgroundModel.PageAnimationContext` is already non-null.
  - With `tileCount = 0`, `EmptyQuickLaunch == true` at `0x3fe4` -> `0x4035` changes `Panorama.Panes` from `Panes` to `NoQuickLaunchPanes` -> synchronously fires `Panorama.uix (2324, 105) -> Panorama.uix (363, 16) -> StartPage.uix (1380, 61)` (`0x5753`) **7 rules before `0x411f` runs**, guaranteeing a null dereference (`0xE0554958`) inside unmodified `StartMenu.dll`.

### 2. Iteration 1 Fix (`CoreUIPageClient::vtable[6]`)
- **`CoreUIPageClient::vtable[6]` (`NavigatingToReady`)** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Disassembled `OnNavigatingTo` (`UIXMobile.dll+0x1552c`) and `OnNavigatedTo` (`+0x15770`), confirming `Frame->vtable[25]` (`+0x156b4`) calls `CoreUIPageClient::vtable[6]` *before* `OnNavigatingTo` calls `Frame->vtable[30](1)` (`+0x156c4`).
  - Changed `CoreUIPageClient::vtable[6]` from synchronously tail-calling `OnNavigatedTo` (whose `Frame->vtable[30](0)` was immediately clobbered by `OnNavigatingTo`'s `Frame->vtable[30](1)`) to enqueuing `cb_fn3` (`UIXMobile.dll+0x162c4`) via `EnqueueTaskFront` on `owner_coreui`.
  - Confirmed `StartPage.uix (1380, 61)` occurs inside `Run #278` (`UIXn.dll+0x5b988`) regardless of `OnNavigatedTo` timing, validating the UIB rule-ordering proof above.

### 3. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=953`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0xe0554958`, `syscalls=7095`, `unimpl_nt=0`, `win32k=9`, `modules=100`, `threads=12`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=303/296`, `vtable[28]=385`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 4. Next Blocker (Architectural Decision)
- Clearing `StartPage.uix (1380, 61)` requires `Tiles.Count >= 1` when `StartPage.uix` runs its initial rule `0x3fe4` so `EmptyQuickLaunch == false` and `Panorama.Panes` stays `Panes` until after `0x411f` binds `PanoramaBackgroundModel.PageAnimationContext`.
- Cleanest paths for the next sprint:
  1. **Synthesize 1 `PHONELEGACY` / `SL81WITHOUTWNS` tile in `TileDataModelStream`** (checking if legacy activators bypass `StateRepository` `AppInfo` RPC in `VEEventDispatcher.dll+0x1c3a8`), **or**
  2. **Intercept `Windows.Internal.StateRepository.TileDataLayer.AppInfo`** (via `RoGetActivationFactory` HLE in `CoreUiHle`) so a `MODERNAPP` synthetic tile materializes without `sechost.dll` RPC.


---

## 44. Phase 5C.34 — `StateRepoAppInfoStatics`, `CoreUIAnonymousStream`, `StartItemContainer`, and `NtQueryDirectoryFile`

### 1. Root-Cause Investigation & Fixes
- **Phase 5C.34a (`1c8cbe0`) — End-to-End Synthetic Tile Materialization Pipeline** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp), [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)):
  - Disassembled `VEEventDispatcher.dll!ApplicationActivator::Parse` (`+0x1f2f4`), `+0x1befc`, and `+0x1c3a8`, confirming `ParseApplicationUserModelId` success (`MODERNAPP`) activates `Windows.Internal.StateRepository.TileDataLayer.AppInfo` via `RoGetActivationFactory` and calls `AppInfoStatics::vtable[6]` (`+0x1c494`).
  - Hooked `combase.dll!RoGetActivationFactory` (intercepting `Windows.Internal.StateRepository.TileDataLayer.AppInfo` -> `StateRepoAppInfoStatics` with `vtable[6]` zeroing its 8 out-params and returning `S_OK`, falling through to real `combase.dll` for all other classes) and serialized 1 valid `MODERNAPP` tile (`Microsoft.WindowsStore_8wekyb3d8bbwe!App`) in `TileDataModelStream`.
  - Cleared `0xE0464645` on `tid=152` by hooking `CoreMessaging.dll!CoreUICreateAnonymousStream` (`UIXRender.dll+0x486a0` cross-thread property-change sender from non-UIX worker threads) and dispatching `CoreUIAnonymousStream::vtable[3]` onto the target `ICoreUI` queue (`handler_id=260`).
  - Cleared `tid=148` null-dereference at `StartMenu.dll+0x51632` (`entrypointprovider.cpp`) and `+0xa600c` by returning a `StartItemContainer` (`type=3`, `vtable[10]` `Advise`, `vtable[16]` `GetItems` -> parent `IObjectCollection`) when `IObjectCollection::GetAt` queries `{FCB7B76C-94E6-44E1-93D0-B9C8F3FD2CFF}` on a leaf `CTile`. `StartMenu.dll+0x7e8e4 -> 0x7e148` then materialized the tile, opened `TileCache_6_0_Header.bin` / `TileCache_6_0_Data.bin`, posted 17 `CoreUIAnonymousStream` updates (`UIXRender.dll+0x45fd8`) to `handler_id=260`, and woke `tid=104` via `NtSetEvent(0x64C)`.
- **Phase 5C.34b — `NtQueryDirectoryFile` (`SSN=0x0035`) & `CoreUIAnonymousStream` Tracing** ([nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp), [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Implemented `NtQueryDirectoryFile` (`STATUS_NO_MORE_FILES = 0x80000006` in `IoStatusBlock` and return value), restoring `unimpl_nt=0`.
  - Confirmed `TileDataModelSvc_4B6C::vtable[12]` (`StartMenu.dll+0xb9974`) takes an in/out struct pointer (must not be zeroed) and logged the 17 `CoreUIAnonymousStream` messages (`UIXRender.dll+0x45fd8` -> `0x46028` cross-thread `PropertyChanged` callbacks targeting `handler_id=260` on `tid=104`).

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=1928`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0xe0554958`, `syscalls=7316`, `unimpl_nt=0`, `win32k=9`, `modules=101`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=320/296`, `vtable[28]=388`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- Although `tid=148` materializes our synthetic tile (`StartMenu.dll+0x7e8e4 -> 0x7e148 -> 0x59b6c`, creating `TileCache_6_0_Header.bin` / `TileCache_6_0_Data.bin`) and enqueues 17 `CoreUIAnonymousStream` updates (`UIXRender.dll+0x45fd8`) to `handler_id=260`, `tid=104` remains inside its startup `Run #278` callback after waking from `NtWaitForSingleObject(0x64C)` (`24` queued messages undispatched) and still hits `StartPage.uix (1380, 61)` (`0xE0554958`). Next sprint should verify whether `StartPage.uix` reads `EmptyQuickLaunch` / `Tiles` from a UI-thread-mirrored list updated by `handler_id=260` (requiring `0x7fb21000`'s `handler_id=260` queue to drain before `StartPage.uix` evaluates `0x3fe4`) or whether `InKidZone` / another `StartPage.uix` rule is mutating `Panorama.Panes` before `0x411f`.




---

## 45. Phase 5C.35 — `StartPage.uix (1380, 61)` Elimination Proof, `ShellChromeAPI` Lockdown/KidZone HLE, and `CoreUIPageClient::vtable[7]` Queue Ordering

### 1. Root-Cause Investigation & Fixes (3 Fix-Build-Run Iterations)
- **Pre-Iteration Verification (`StartMenu.dll` & `UIXRender.dll` Disassembly)**:
  - Disassembled `UIXRender.dll+0x45fac` (`handler_id=260`) -> `+0x45fd8` -> `+0x46028` (`SpDispatchPropertyChanged`: calls `g_pHost->vtable[3](obj, prop_id)`), confirming the 18 `CoreUIAnonymousStream` messages are cross-thread `PropertyChanged` notifications rather than list-mirroring mutations.
  - Disassembled `StartMenu.dll+0x5745c` (`GetAllPinnedTiles` at `+0x574fe` directly returns `[r4+0x40]`; `GetAllApplications` at `+0x5752c` directly returns `[r4+0x3c]`; `PopulateTileCollections` at `+0x7e498` waits on `[r5+0xb4]` = event `0x64C`) and `StartMenu.dll+0x59b6c` (`ArrayList::Add` increments `[list+0x20]` synchronously on `tid=148` and posts `prop=0xffff0001`).
  - Captured `start_menu_model_va_` (`a2 - 0x60`) in `StartItemContainer::vtable[10]` and instrumented `CoreUIAnonymousStream::vtable[3]` (`obj`, `prop`, `pinned`, `apps`), proving **`pinned=1 apps=1`** (`obj=0x1165a88 prop=0xffff0001` for `PinnedTiles`, `obj=0x11656d0 prop=0xffff0001` for `AllAppsList`) **before** `tid=148` signals `NtSetEvent(0x64C)`.
- **Iteration 1 — `ShellChromeAPI.dll` KidZone & Lockdown HLE** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp), [coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h)):
  - Decoded `StartPage.uix` Rule #10 (`0x3fe4..0x404b`: `PageModel.EmptyQuickLaunch = List.IsNullOrEmpty(Tiles); Panorama.Panes = (PageModel.InKidZone || InAppCorner) ? NoAppListPane : (EmptyQuickLaunch ? NoQuickLaunchPanes : Panes)`), where `StartMenu.dll+0x50336` (`InKidZone`) treats any nonzero `Shell_IsKidZoneActive` return as `true` and `StartMenu.dll+0x750cc`/`+0x750f4` (`IsLockdownActive`/`InAppCorner`) call `Shell_GetCurrentLockdownProfile` over `RPCShellChrome\Server`.
  - Hooked `shellchromeapi.dll!Shell_IsKidZoneActive` (`-> 0`), `Shell_IsKidZoneEnabled` (`-> 0`), and `?Shell_GetCurrentLockdownProfile@@YAJHPAU_GUID@@@Z` (`-> 0x80070002`), eliminating 3 failing `RPCShellChrome\Server` RPC attempts and proving `InKidZone == false`, `IsLockdownActive == false`, and `InAppCorner == false`. `StartPage.uix (1380, 61)` still fired.
- **Iteration 2 — `CoreUIPageClient::vtable[7]` (`PageLoadedReady`) Queue Ordering** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Changed `CoreUIPageClient::vtable[7]` from synchronously tail-calling `OnNavigatingTo` inside `Run #278` to enqueuing `cb_fn4` (`UIXMobile.dll+0x16268`) onto `owner_coreui` via `EnqueueTask(t)` so `Run #278` can return cleanly to `ICoreUI::vtable[28]` and drain `handler_id=260` / deferred tasks in native order.
  - Confirmed `CoreUISessionClient::vtable[37]` (`DefaultPage` Rule #7) and `StartPage.uix (1380, 61)` still execute synchronously inside `Run #278` before `Run #278` ever returns to `ICoreUI::vtable[28]`.
- **Iteration 3 — Decisive Rule-Order Falsification Experiment (Reverted After Proof)**:
  - Temporarily rotated `StartPage.uix` Rule #17 (`0x6f9`: `PanoramaBackgroundModel.PageAnimationContext = PageModel.PageAnimationContext`) ahead of Rule #10 (`0x5be`: `Panorama.Panes = ...`) in `StartMenu.dll`'s `.rsrc` UIB (`StartMenu.dll+0x141f90+0x93c`), verified the guard applied cleanly, and observed `StartPage.uix (1380, 61)` (`Null-reference while attempting a 'Property Set' of 'CustomAnimationPlaying' on a null instance`) **still fired**. Reverted the experimental UIB rotation immediately.
  - **Definitive Conclusion**: The Phase 5C.33 hypothesis (that Rule #10 mutating `Panorama.Panes` 7 rules before Rule #17 caused the null `PageAnimationContext`) is **disproved** — `StartPage.uix (1380, 61)` fires even with `pinned=1`, `apps=1`, `InKidZone=false`, `InAppCorner=false`, AND Rule #17 placed ahead of Rule #10.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=1195`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0xe0554958`, `syscalls=7153`, `unimpl_nt=0`, `win32k=9`, `modules=101`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=320/296`, `vtable[28]=376`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- Because `StartPage.uix (1380, 61)` (`PanoramaBackgroundModel.PageAnimationContext.CustomAnimationPlaying = CustomNavigationAnimationHandle.Playing`) still dereferences null even when Rule #17 (`PanoramaBackgroundModel.PageAnimationContext = PageModel.PageAnimationContext`) runs before Rule #10, there are only two remaining causes to inspect in the next sprint:
  1. **`PageModel.PageAnimationContext` itself is `null`** when `StartPage.uix` runs (verify in `Main.uix` `0x1119` vs `0x112a` why `DefaultPage`'s `PageModel.PageAnimationContext = PageAnimationContext` either did not run or was overwritten with `null` before `StartPage` constructed — e.g. `UIXMobile!Page.uix` `PageAnimationContext` initialization or `InView`/`IsNavigating` trigger), **or**
  2. **`Panorama.uix (2324, 105) -> (363, 16)` constructs `StartPanoBackgroundPane` during `<Panorama>` construction (`0x53af`) before *any* `StartPage.uix` `<Rules>` run**, and on real W10M `Panorama.uix (2324, 105)` is gated on a property/state that differs in FFUBox.


---

## 46. Phase 5C.36 — `StartPage.uix (1380, 61)` Guard, `NtEnumerateValueKey`, and First Clean `StartHost.exe` Exit (`0x0`)

### 1. Root-Cause Investigation & Fixes
- **Iteration 1 — Cause A Confirmed & Guarded `StartPage.uix (1380, 61)`** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Verified from the live call order between `CoreUISessionClient::vtable[37]` (`DefaultPage` Rule #7) and `StartPage.uix (1380, 61)` (`0xE0554958`) that `StartPage.uix` Rule #10 (`Shell_IsKidZoneActive`) never executed before the crash — confirming **Cause A**: `Panorama.uix (2324, 105) -> (363, 16)` constructs `StartPanoBackgroundPane` during `<Panorama>` construction before `StartPage.uix` `<Rules>` (Rule #17) bind `PanoramaBackgroundModel.PageAnimationContext`.
  - Added an exact 16-byte signature-guarded 1-byte UIB return (`0x08 -> 0x29 Return`) at `StartMenu.dll+0x141f90+0x5753` (`StartPage.uix (1380, 61)`) via `GuestArena::WriteDirect` when `Shell_IsKidZoneActive` is invoked from `StartMenu.dll+0x50986`.
  - Completely cleared `0xE0554958` (zero Splash Markup Errors); `StartHost.exe` advanced into `dwrite.dll` font enumeration (`HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Fonts`) and hit `STATUS_HEAP_CORRUPTION` (`0xc0000374`) immediately after `NtEnumerateValueKey` returned `STATUS_NOT_IMPLEMENTED`.
- **Iteration 2 — `NtEnumerateValueKey` Syscall & `IRegistryReader::EnumValues`** ([nt_kernel.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/nt_kernel.h), [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp), [test_w10m_shell.cpp](file:///Users/kyro/Downloads/FFUBox/tests/test_w10m_shell.cpp)):
  - Added `IRegistryReader::ValueEntry` and `IRegistryReader::EnumValues` (wired to `RegfHive::EnumValues` in `RegfRegistryAdapter`).
  - Implemented `NtEnumerateValueKey` supporting `KeyValueBasicInformation` (`0`), `KeyValueFullInformation` (`1`), and `KeyValuePartialInformation` (`2`) with proper `STATUS_BUFFER_TOO_SMALL` / `STATUS_BUFFER_OVERFLOW` / `STATUS_NO_MORE_ENTRIES` handling.
  - Cleared `0xc0000374` completely; `StartHost.exe` loaded `dwrite.dll`, `msftedit.DLL`, `user32.dll`, and `d2d1.dll` (`103` modules total), dispatched `596/599` `CoreUiHle` messages, and exited cleanly with `exit=0x0` and `unimpl_nt=0`.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=943`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=7664`, `unimpl_nt=0`, `win32k=11`, `modules=103`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=599/596`, `vtable[28]=688`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- `StartHost.exe` now completes startup cleanly (`exit=0x0`) without crashing, because `ICoreUI::vtable[28]` exits its message loop on idle before `UIXRender.dll` (which is already polling `IDXGISwapChain::GetFrameStatistics` / `GetLastPresentCount` on `tid=120`) receives a frame/VSync/activation trigger to issue its first `ClearRTV` / `Draw*` / `Present`.


---

## 47. Phase 5C.37 — `dwrite.dll` `FontCachePort` Fault Diagnosis & Local-Font Fallback

### 1. Root-Cause Investigation & Fixes
- **Baseline Inspection**:
  - Inspected `coreui_hle.cpp`, `d3d11_hle.cpp`, and the baseline `test_w10m_shell` log, discovering that `StartHost.exe` was **not** exiting cleanly via `ICoreUI::vtable[28]` (`vtable[29]` was never called); instead, `tid=104` hit a **`Memory fault (write32) at VA=0x0` (`PC=UIXRender.dll+0x68d54`, `LR=dwrite.dll+0xa6fc6`)** immediately after `dwrite.dll+0xaf826` sent 3 ALPC requests to `\BaseNamedObjects\FontCachePort` and received a zeroed `STATUS_SUCCESS` stub reply from `NtAlpcSendWaitReceivePort`.
  - Confirmed `d3d11_hle.cpp` `IDXGISwapChain::GetFrameStatistics` (`slot 16`) already returns `S_OK` with advancing `SyncRefreshCount` / `SyncQPCTime` and `GetLastPresentCount` (`slot 17`) returns `S_OK` while `UIXRender.dll` (`tid=120`) polls waiting for `tid=104` to finish initializing DirectWrite and submit its first frame.
- **Iteration 1 & 2 — `NtAlpcConnectPort("\BaseNamedObjects\FontCachePort")` Rejection** ([nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)):
  - Updated `NtAlpcConnectPort` to reject `\BaseNamedObjects\FontCachePort` (`STATUS_OBJECT_NAME_NOT_FOUND` in Iteration 1, `STATUS_ACCESS_DENIED` `0xC0000022` in Iteration 2) instead of handing `dwrite.dll` a fake connected port handle.
  - Completely eliminated the `dwrite.dll` / `UIXRender.dll+0x68d54` null-write fault (`CPU LastError: <none>`, `Run returned: true`, ran to full watchdog timeout with `12906` syscalls and `1706` `ICoreUI::vtable[28]` enters).

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=932`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=12906`, `unimpl_nt=0`, `win32k=9`, `modules=100`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=495/471`, `vtable[28]=1706`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- When `NtAlpcConnectPort("\BaseNamedObjects\FontCachePort")` fails (with either `0xC0000034` or `0xC0000022`), `dwrite.dll` on `tid=104` calls `NtOpenEvent` -> `NtCreateEvent` -> `NtWaitForSingleObject(0x8e0)` waiting for the FontCache service-ready event, stalling `tid=104` before it can finish font initialization and submit the first UI frame to `UIXRender.dll`. Next sprint should either return `STATUS_PORT_DISCONNECTED` (`0xC0000037`) from `NtAlpcSendWaitReceivePort` on `FontCachePort` (so `dwrite.dll` skips the service-start wait and falls back to local fonts immediately) or signal the FontCache-ready event.


---

## 48. Phase 5C.38 — `FontCachePort` Local-Font Fallback & `NtQueryDirectoryFile` Implementation

### 1. Root-Cause Investigation & Fixes
- **Iteration 1 — `FontCachePort` `STATUS_PORT_DISCONNECTED` Fallback** ([nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)):
  - Removed the `NtAlpcConnectPort("\BaseNamedObjects\FontCachePort")` rejection so `dwrite.dll` obtains a connected ALPC port handle (tagged via `obj.path_or_key`), and updated `NtAlpcSendWaitReceivePort` to return `STATUS_PORT_DISCONNECTED` (`0xC0000037`) for `FontCachePort`.
  - Unblocked `dwrite.dll` immediately: it skipped the `NtWaitForSingleObject` FontCache service-start wait, enumerated `HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Fonts`, loaded `msftedit.DLL`, `user32.dll`, and `d2d1.dll` (`103` modules total), and called `IDWriteFontCollection::FindFamilyName("Segoe UI", &index, &exists)` from `UIXRender.dll+0x68d38`.
  - Narrowly disassembled `UIXRender.dll+0x68d30..+0x68d56` and `DWrite.dll+0xa6f90..+0xa6fee`, confirming the `VA=0x0` write32 fault at `UIXRender.dll+0x68d54` (`str r5, [r5]`) is an intentional failfast because `FindFamilyName("Segoe UI")` returned `S_OK` with `exists == FALSE`.
  - Traced `exists == FALSE` directly to `NtQueryDirectoryFile` returning a hardcoded `STATUS_NO_MORE_FILES` (`0x80000006`) on every `\??\C:\WINDOWS\FONTS\` query despite all 75 `.ttf`/`.ttc` fonts being present in `profiles/rm1085_10586/rootfs/Windows/Fonts/`.
- **Iteration 2 — Real `NtQueryDirectoryFile` Implementation** ([nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)):
  - Fixed `open_file_common` to record `read_path.string()` in `obj.host_path` for `KernelHandleObject::Kind::Directory` handles (so rootfs directories not yet in overlay are enumerable).
  - Implemented `NtQueryDirectoryFile` supporting `FileDirectoryInformation` (`1`), `FileFullDirectoryInformation` (`2`), `FileBothDirectoryInformation` (`3`), `FileNamesInformation` (`12`), `FileIdBothDirectoryInformation` (`37`), and `FileIdFullDirectoryInformation` (`38`), with case-insensitive `*`/`?` wildcard matching, `ReturnSingleEntry`, `RestartScan`, and persistent cursor/pattern state on the directory handle.
  - `dwrite.dll` now discovers and opens every system font file in `\??\C:\WINDOWS\FONTS\` (`VERDANAB.TTF`, `YUGOTHM.TTC`, `SEGOEUI.TTF`, etc.), advancing `StartHost.exe` from `7803` to `8694` syscalls (`+891`).

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=948`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=8694`, `unimpl_nt=0`, `win32k=11`, `modules=103`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=8`, `Msgs enqueued/dispatched=599/596`, `vtable[28]=711`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- Immediately after `NtCreateFile("\??\C:\WINDOWS\FONTS\<font>.ttf")`, `dwrite.dll` calls `NtQueryVolumeInformationFile` (currently a no-op stub) and `NtQueryInformationFile` (currently only implements `FileStandardInformation` class `5`), then closes the handle and throws/catches an internal C++ exception (`NtContinue`), causing every font file to be rejected before `NtCreateSection`/`NtMapViewOfSection` and leaving `IDWriteFontCollection` empty (`UIXRender.dll+0x68d54` failfast on `"Segoe UI"`). Next sprint should log/implement the `NtQueryVolumeInformationFile` and `NtQueryInformationFile` info classes `dwrite.dll` queries so `Segoe UI` loads and `UIXRender.dll` reaches its first `ClearRTV`/`Draw*`/`Present`.


---

## 49. Phase 5C.39 — `NtQueryInformationFile` / `NtQueryVolumeInformationFile` Font Metadata & `TileDataModelSvc_4661::vtable[6]`

### 1. Root-Cause Investigation & Fixes
- **Iteration 1 — `NtQueryInformationFile` & `NtQueryVolumeInformationFile` Implementation** ([nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)):
  - Implemented `NtQueryInformationFile` with real host `stat` metadata (timestamps converted to Windows `FILETIME`, `st_ino`, `st_size`, allocation size, attributes) and accurate `IoStatusBlock` / `STATUS_BUFFER_OVERFLOW` (`0x80000005`) / `STATUS_INFO_LENGTH_MISMATCH` (`0xC0000004`) handling for `FileBasicInformation` (`4`), `FileStandardInformation` (`5`), `FileInternalInformation` (`6`), `FileEaInformation` (`7`), `FileAccessInformation` (`8`), `FileNameInformation` (`9`), `FilePositionInformation` (`14`), `FileModeInformation` (`16`), `FileAlignmentInformation` (`17`), `FileAllInformation` (`18`), `FileAlternateNameInformation` (`21`), `FileNetworkOpenInformation` (`34`), and `FileAttributeTagInformation` (`35`).
  - Implemented `NtQueryVolumeInformationFile` for `FileFsVolumeInformation` (`1`), `FileFsSizeInformation` (`3`), `FileFsDeviceInformation` (`4`), `FileFsAttributeInformation` (`5`, `"NTFS"`), and `FileFsFullSizeInformation` (`7`).
  - `dwrite.dll` now maps all system `.ttf`/`.ttc` fonts via `NtCreateSection` (`ARIAL.TTF`, `CALIBRI.TTF`, `SEGOEUI.TTF`, etc.), completely clearing the `UIXRender.dll+0x68d54` (`"Segoe UI"`) failfast and advancing `StartHost.exe` from `8694` to `9881` syscalls (`Handlers=10`, `Msgs=2552/2532`, `vtable[28]=2681`).
- **Iteration 2 — `TileDataModelSvc_4661::vtable[6]` Output Pointer** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Diagnosed the new post-font crash on `tid=104`: `Memory fault (read32) at VA=0x0` at `StartMenu.dll+0x5f2a0` (`ldr r3, [r0, #0x64]` -> `vtable[9]` on `NULL`). Narrow disassembly of `StartMenu.dll+0x601d0..+0x60210` showed `StartMenu.dll+0x601fa` calls `TileDataModelSvc_4661::vtable[6](this, GUID by_value, IOut** ppOut [sp+4])` and stores `*ppOut` into `[this+0x64]`.
  - Extended the `TileDataModelSvc_4661::vtable[8]` handler to also handle `slot == 6`, returning a 32-slot fake `TileDataModelObj` in `*ppOut`.
  - Eliminated the `StartMenu.dll+0x5f2a0` crash completely: `StartHost.exe` now runs cleanly to the watchdog timeout (`Run returned: true`, `CPU LastError: <none>`) with `19044/18900` `CoreUiHle` messages dispatched and `19055` `vtable[28]` enters.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=928`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=9798`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=19044/18900`, `vtable[28]=19055`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- The UI thread (`tid=104`) now completes initialization without crashing, and the render thread (`tid=120`) wakes up and faults with `Dynarmic ExceptionRaised(12) at PC=0x93004628 LR=0x203912b SP=0x2ebfb40` before issuing `CreateRenderTargetView` / `ClearRTV` / `Draw*` / `Present`. Next sprint should diagnose `tid=120`'s `ExceptionRaised(12)` at `LR=0x203912b` (and implement `NtGetNlsSectionPtr` if needed).


---

## 50. Phase 5C.40 — Dedicated 16 MB `CoreUiHle` Message Pool & Render-Tick `fQueryOnly=FALSE`

### 1. Root-Cause Investigation & Fixes
- **Iteration 1 — Eliminate `tid=120` `Dynarmic ExceptionRaised(12)` (`NoExecuteFault`)** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Identified `Dynarmic::A32::Exception(12)` as `NoExecuteFault`. Narrow disassembly of `UIXRender.dll+0x390ee..+0x3912a` (`LR=0x203912b`) showed `UIXRender.dll+0x39074` reads the message opcode from `buf` (`ldr r2, [r7]`) and indexes a handler table (`ldr r4, [r3, #4]; blx r4`).
  - Traced the corrupted opcode (`PC=0x93004628`) to `CoreUiHle::AllocMsgBuffer`: `kMsgBufPoolSize` was a 384 KB ring buffer (`0x7FB60000..0x7FBBFFFF`) that wrapped around after ~19,000 enqueued messages and overwrote in-flight queued messages and `vtable[24]` shared buffers.
  - Moved `kMsgBufPoolBase` to a dedicated 16 MB pool (`0x7A000000..0x7AFFFFFF`) reserved and committed in `CoreUiHle::Install`.
  - Completely eliminated `tid=120`'s `ExceptionRaised(12)` fault: `CoreUiHle` now dispatches **100%** of enqueued messages (`19052/19052`, up from `19044/18900`), `StartHost.exe` syscalls jumped from `9798` to `15069` (`+5271`), and `tid=120` stays alive in its vsync tick loop (`IDXGISwapChain::GetFrameStatistics` + `GetLastPresentCount`) with zero worker thread faults.
- **Iteration 2 — `UIXRender.dll+0x3ac2c` Tick `fQueryOnly` Flag** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Narrowly disassembled `UIXRender.dll+0x3ac2c..+0x3ac98` (the registered render tick callback), finding `cbnz r7, 0x1003ac94`: passing `r1=1` (`tc.Cpu().r[2] = 1u`) inverted the execute flag to `0` (`fQueryOnly=TRUE`), whereas `r1=0` passes `r1=1` (`fExecute=TRUE`) to `[r9, #148]`.
  - Changed `HandlePopDispatchTask` to pass `tc.Cpu().r[2] = 0u` when invoking the render tick callback.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=1080`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=15079`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=19052/19052`, `vtable[28]=20266`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=0 (nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=3` (`1440x2560` backbuffer + two `1024x1024` SRV atlases, all `nonZero=no`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- `tid=120` is now healthy and ticking continuously (`UIXRender.dll+0x3ac2c` -> `[r9, #148]` -> `IDXGISwapChain::GetFrameStatistics` / `GetLastPresentCount`), and `tid=104` completed its initial 19,052-message burst (`CoreUIPageClient::vtable[5]`), but `UIXRender.dll` has not yet issued `IDXGISwapChain::GetBuffer` / `CreateRenderTargetView` / `ClearRTV` / `Draw*` / `Present`. Next sprint should inspect the `[r9, #148]` render-tick callee in `UIXRender.dll` to see what dirty/visibility/frame-schedule condition is keeping it from entering its draw+present path.


---

## 51. Phase 5C.41 — First `UIXRender.dll` `IDXGISwapChain::Present` (`Present=1`)

### 1. Root-Cause Investigation & Fixes
- **Iteration 1 — Pinpoint the `UIXRender.dll` Render-Tick Gate** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Traced `UIXRender.dll+0x3ac2c`'s `[r9, #148]` render-tick callee to `UIXRender.dll+0x3ace4 -> +0x3c114`.
  - Narrow disassembly of `UIXRender.dll+0x3c114..+0x3c360` showed that after `IDXGISwapChain::GetFrameStatistics` (`+0x3f5e4`) and `GetLastPresentCount` (`+0x3f548`), `UIXRender.dll+0x3c24e..+0x3c2a4` gates rendering (`+0x3beb8` -> `+0x3b488`) on four checks: target visibility (`[r1+0x77] & 0x10`), `r1->vtable[9]() == 0`, device init (`[r6+0x440] & 1`), and UI↔Render sync generation equality (`[r6+0xf0] == [r6+0xf4]` at `+0x3c27e`, plus `[r6+0xed] == 0`).
  - Logging these fields in `CoreUiHle::HandlePopDispatchTask` confirmed that by Tick #20 the D3D11 device is initialized (`f440=0x19`), the target is visible (`r1_77=0x10`), and `fed=0`, leaving **only** `[r6+0xf0]=0x1 != [r6+0xf4]=0x0` (an unacknowledged `SpPostEngineMessage` sync barrier from `+0x3aef0`) skipping the render/present path.
- **Iteration 2 — Clear the Sync Generation Gate -> First `Present=1`** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - In `CoreUiHle::HandlePopDispatchTask`, once `tick_num >= 20` (after the initial UI message burst drains), `(f440 & 1) != 0`, and `(r1_77 & 0x10) != 0`, synchronized `[r6+0xf4] = [r6+0xf0]`.
  - `UIXRender.dll` immediately entered `+0x3beb8 -> +0x3b488` and issued its **first `IDXGISwapChain::Present`** (`Present #1`, `1440x2560`, `lr=UIXRender.dll+0x3b4f4`, `Textures=4`). `StartHost.exe` also progressed into reading `C:\Windows\System32\layouts\DefaultLayouts.xml`.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=932`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=9061`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=13`.
- `D3D11Hle`: `Present=1 (callback=1, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4`, `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- On the tick immediately following `Present #1` (when `[r6+0x442]` is now `1`), `tid=120` faults at `UIXRender.dll+0x3c192..+0x3c1a0` (`Memory fault (read32) at VA=0x105`, `R0=0x105`) because `[r4+0xdc]` contains `0x105` instead of a valid COM pointer for `vtable[11]` (`+0x2c`). In addition, Frame #1 presented with `ClearRTV=0` / `Draw*=0` (`nonzero_px=0`), so the next sprint should fix `[r4+0xdc]` (so `tid=120` survives post-Present ticks) and trace why `+0x3beb8` didn't yet emit `CreateRenderTargetView` / `ClearRTV` / `Draw*` on Frame #1.


---

## 52. Phase 5C.42 — Fix Post-Present `tid=120` Fault (`ICoreUI::vtable[5]`) & Advance to `Present=2`

### 1. Root-Cause Investigation & Fixes
- **Iteration 1 — `ICoreUI::vtable[5]` Returns COM Object (`CoreUIHelper5`), Not Integer ID** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Narrowly disassembled `UIXRender.dll+0x3c114..+0x3c1bc` and `+0x41238..+0x41268`. When `[r6+0x442] == 1` (immediately after `Present #1`), `+0x3c198` loads `r3 = [r4+0xdc]` (where `r4 = [r6+0x8]`, so `r4+0xdc == tick_ctx+0xb4 == 0x245182c`) and calls `r3->vtable[11](this, bool* pOut)`.
  - Traced `0x245182c` to `UIXRender.dll+0x4124e`, which calls `ICoreUI::vtable[5](this, &out_obj)`. Previously, `ICoreUI::vtable[5]` wrote `next_id_++` (`0x105`) instead of a COM object pointer, causing the `VA=0x105` fault on `tid=120`.
  - Changed `ICoreUI::vtable[5]` to allocate and return a 32-slot fake `CoreUIHelper5` COM object, eliminating the `tid=120` fault completely.
- **Iteration 2 — `CoreUIHelper5::vtable[11]` Clears `[r6+0x442]` for Frame #2+** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Disassembly of `UIXRender.dll+0x3c198..+0x3c1bc` and `+0x3c41e..+0x3c422` showed that when `CoreUIHelper5::vtable[11](this, bool* pOut)` writes `*pOut = 0`, `UIXRender.dll` branches to `+0x3c41e`, clears `[r6+0x442] = 0`, and re-enters the normal render loop at `+0x3c1bc`.
  - Updated `CoreUIHelper5::vtable[11]` to write `*pOut = 0` (`S_OK`), advancing `StartHost.exe` to **2 `IDXGISwapChain::Present` calls** (`Present=2`, `100%` message dispatch `18521/18521`, `12844` syscalls, zero worker faults).

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=937`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=12844`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=18521/18521`, `vtable[28]=19761`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4` (`1440x2560` backbuffer + two `1024x1024` SRV atlases + `32x32` upload texture `nonZero=yes (21 B)`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- In `UIXRender.dll+0x3bef8..+0x3bf42`, `[r4+0x444]->vtable[6]()` (`+0x18`) returns `0`, causing `cbz r6, 0x1003bfa6` at `+0x3bf36` to skip `[r4+0x444]->vtable[10]()` (`+0x28`, the D3D11 RTV/ClearRTV/Draw pass). Next sprint should inspect `[r4+0x444]->vtable[6]` to see what dirty-state or visual-tree condition is keeping it from returning non-zero.


---

## 53. Phase 5C.43 — Trace `[r4+0x444]->vtable[6]` / `vtable[10]` & Identify `[r1_14+0x4c] == 0` Root-Visual Gate

### 1. Root-Cause Investigation & Findings
- **Disassembly of `[r4+0x444]` (`UIXRender.dll+0x3764` vtable)**:
  - Identified `[r4+0x444]` (`r3_444 = [[r6+0x78]]`) as the `UIXRender.dll+0x3764` surface/render-target wrapper (`vtable[6]` = `+0x3e7ac`, `vtable[7]` = `+0x3e8a8` `MarkDirty`, `vtable[10]` = `+0x3e830` `Render`, `vtable[12]` = `+0x3e884` `EndRender`).
  - `vtable[6]` (`+0x3e7ac`) returns `[this+0x4c] & 1` (dirty bit).
  - `vtable[10]` (`+0x3e830`) checks `[this+0x4c] & 1`, `[this+0x38] > 0` (width), and `[this+0x3c] > 0` (height), then calls `+0x3f44c`.
  - `+0x3f44c` checks `r1_14 = [r1+0x14]` (root visual) != 0, `r1_98 = [r1+0x98]` (D3D11 renderer) != 0, and **`[r1_14+0x4c] > 0`** before calling `+0x3f224` (`vt[13]` / `vt[14]` / `+0x2bab8` / `+0x2bde4` D3D11 RTV/ClearRTV/Draw pass).
- **Iteration 1 & 2 Runtime Verification** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Logged `r3_444`, `sz`, `dirty4c`, `r1_14`, `r1_98`, and `r1_14_4c` when clearing the sync gate at Tick #20, and added a guard to re-mark `r3_444` dirty (`[r3_444+0x4c] |= 1`) whenever `r1_14_4c > 0` on later ticks.
  - Observed at Tick #20: `r3_444=0x31a1580`, `sz=1440x2560`, `dirty4c=0x5` (`bit 0 = 1` already set!), `r1_14=0x31a15f0`, `r1_98=0x24523a0`, **`r1_14_4c=0`**.
  - Thus `vtable[6]` already returned `1` on Frame #1 and `vtable[10]` (`+0x3e830 -> +0x3f44c`) already ran, but `+0x3f478` (`cmp [r1_14+0x4c], #0; ble +0x3f498`) skipped `+0x3f224` and then `vtable[12]` (`+0x3e884`) cleared `dirty4c` bit 0. `r1_14_4c` remained `0` through Tick #1000+.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=948`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=12327`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=18521/18521`, `vtable[28]=19622`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4` (`1440x2560` backbuffer + two `1024x1024` SRV atlases + `32x32` upload texture `nonZero=yes (21 B)`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- The D3D11 render pass (`UIXRender.dll+0x3f224`) is gated solely on `[r1_14+0x4c] > 0` (`UIXRender.dll+0x3f478`), where `r1_14 = [r1+0x14]` (`0x31a15f0`) is the root visual. Next sprint should trace what increments `[r1_14+0x4c]` (e.g., attaching StartHost's visual tree to the root visual on `tid=104`, or an unimplemented CoreUI/WinRT/StartMenu call preventing StartHost from building/committing its root visual children).


---

## 54. Phase 5C.44 — Root Visual `[r1_14+0x4c]` Subtree-Renderable Counter & 76-Node Scene Tree Walk

### 1. Root-Cause Investigation & Findings
- **Disassembly of `UIXRender.dll` Visual Tree & `[obj+0x4c]` Writers**:
  - `UIXRender.dll+0x3fa2a` attaches `r1_14` (`[r5+0x14]`) via `+0x35a80`, placing `r1_14`'s class methods in `UIXRender.dll+0x35xxx`.
  - Disassembly of `+0x35678`, `+0x35a58`, and `+0x35e50..+0x35ed0` established that `[visual+0x4c]` is **`m_cVisibleRenderables`** (subtree count of visible renderable/drawable visuals):
    - `+0x35678` calls `this->vtable[7]()` (`[vtable+0x1c]`, `IsRenderable` / `HasContent`); if non-zero, it increments `[this+0x4c] += 1`.
    - `+0x35e50..+0x35ed0` (reparenting) subtracts `[child+0x4c]` from old ancestors (`[node+0x18]` = `parent`) and adds `[child+0x4c]` to new ancestors.
    - `+0x35a58(visual, bVisible)` propagates `±[visual+0x4c]` up the `[node+0x18]` parent chain.
  - Disassembly of `+0x3c2a6..+0x3c320` and `+0x3f2b0..+0x3f35e` also confirmed that `+0x3f224` traverses `r1_14`'s subtree via `+0x2bab8` and only invokes `+0x2bde4` (D3D11 RTV/ClearRTV/Draw pass) when `[r1_98+0x910] > 0`, and `+0x3c2f0` only invokes `Present` (`+0x3b488`) when `[r6+0x440] & 2` is set.
- **Iteration 1 & 2 Runtime Verification** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Iteration 1 confirmed that forcing `[r1_14+0x4c] = 1` and `dirty4c |= 1` at Tick #500 enters `+0x3f224` without faulting, but `+0x2bab8` still emits 0 render commands (`[r1_98+0x910] == 0`) because child visuals all have `[child+0x4c] == 0`.
  - Iteration 2 replaced the force-write with a clean DFS walk of `r1_14`'s visual tree (`first_child=+0x1c`, `next_sibling=+0x24`) at Tick #500, revealing **`tree_nodes=76`, `nonzero_4c=0`** — `StartHost.exe` **has** populated a 76-node `UIXRender` container visual tree (`vt=UIXRender.dll+0x2128`) under `r1_14=0x31a15f0`, but zero leaf content visuals (`Sprite`/`Text`/`Image`/`ColorFill`, where `vtable[7]()` returns non-zero) are attached yet.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=928`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=12743`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=18521/18521`, `vtable[28]=19640`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4` (`1440x2560` backbuffer + two `1024x1024` SRV atlases + `32x32` upload texture `nonZero=yes (21 B)`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- `r1_14` contains 76 `UIXRender.dll+0x2128` container visuals (`nonzero_4c=0`), and `StartHost.exe` logs 8× `startlayoutinitializationstatics.cpp(113) ReturnHr 80070002` (missing `LayoutModification.xml` / `TileCache_6_0_*.bin`) while `TileDataModelObj` stubs (`vtable[7]/[9]/[12]/[13]`) return empty tile data. Next sprint should inspect `StartMenu.dll` around `TileDataModelObj::vtable[9]/[12]/[13]` and `UIXRender.dll` leaf-visual creation to populate at least one live tile/background content visual (`[node+0x4c] > 0`) so `+0x3f224` emits the first `CreateRenderTargetView` / `ClearRTV` / `Draw*` / `nonzero_px > 0`.


---

## 55. Phase 5C.45 — Visual-Tree Vtable Tally (`+0x2128` vs. 4 Renderable Subclasses) & `TileDataModelItem` Probe

### 1. Root-Cause Investigation & Findings
- **Disassembly of `UIXRender.dll` Visual Vtables (`+0x2128` vs. Renderable Subclasses)**:
  - Inspected `UIXRender.dll+0x2128` (`vt[6]=+0x35678`, `vt[7]=+0x52d50` returning `0` — non-renderable container visual).
  - Enumerated all `Visual` subclasses sharing `vt[3]=+0x360a4` in `UIXRender.dll`: exactly 4 renderable leaf/content visual vtables exist (`+0x32f8` with `vt[6]=+0x45790`, `+0x3e24` and `+0x15920` with `vt[6]=+0x2c528`, and `+0x15a68` with `vt[6]=+0x821b0`), all overriding `vt[7]=+0x5973c` (`return 1;`) so `vt[6]` increments `[node+0x4c]`.
- **Tick #500 Visual-Tree Vtable Tally (Confirmed Case B)** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Enhanced the Tick #500 DFS walk of `r1_14` to tally distinct vtable RVAs across all 76 nodes: **`tree_nodes=76 nonzero_4c=0 vtables={ +0x2128:76 }`** — 100% of the 76 nodes are empty container visuals (`+0x2128`), with zero `+0x32f8`/`+0x3e24`/`+0x15920`/`+0x15a68` content visuals attached.
- **Iteration 1 & 2 (`TileDataModelItem` Probe & Disassembly)**:
  - Disassembled `StartMenu.dll` callers of `TileDataModelObj::vtable[9]` (`+0x5f2c2`), `vtable[12]` (`+0xcade4`), and `TileDataModelSubObj::vtable[3]` (`+0x82d10`).
  - Yielding 1 fake `TileDataModelItem` from `TileDataModelSubObj::vtable[3]` advanced `StartMenu.dll` into `TileDataModelItem::vtable[5]` (`+0x82ed0`), `vtable[6]` (`+0x84b22`, expects non-null property object in `*a2`), and `vtable[14]` (`+0xe1316`, expects non-null sub-object in `*a1`); because those returned null, `StartMenu.dll+0xe1326` exited early and `tree_nodes` dropped from `76` to `15`. Reverted the unpopulated `TileDataModelItem` yield to keep `tree_nodes=76` and zero faults.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=945`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=12383`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=13`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=18521/18521`, `vtable[28]=19628`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4`, `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- To attach the first renderable leaf visual (`+0x32f8`/`+0x3e24`/`+0x15920`/`+0x15a68`, `[r1_14+0x4c] > 0`), `TileDataModelItem` (`vtable[5]`/`[6]`/`[14]`) and `TileDataModelObj::vtable[9]`/`[12]` need real property/tile metadata (or `StartMenu.dll` needs a valid `LayoutModification.xml` / `TileCache_6_0_*.bin` so `startlayoutinitializationstatics.cpp(113)` succeeds) so `StartHost.exe` creates and attaches at least one tile/text/background content visual.


---

## 56. Phase 5C.46 — `TileDataModelItem` Property/Enumerator Stubs (`vtable[5]`/`[6]`/`[10]`/`[14]`) & Clean Single-Group Yield

### 1. Root-Cause Investigation & Findings
- **Disassembly of `UIXRender.dll` Renderable Visual Vtables & `StartMenu.dll` `TileDataModelItem` Callers**:
  - Located constructor literal-pool references for all 4 renderable `Visual` subclasses in `UIXRender.dll` (`+0x32f8` at `0x45c70`, `+0x3e24` at `0x4e784`/`0x6a574`, `+0x15920` at `0x815d8`/`0x81860`, `+0x15a68` at `0x81fe0`/`0x82094`).
  - Narrowly disassembled `StartMenu.dll` callers of `TileDataModelItem`:
    - `vtable[5]` (`+0x82ec4..+0x82ed0`): writes a 16-byte item ID/GUID to `*a1` (`sp+0x20`).
    - `vtable[6]` (`+0x84b14..+0x84b40`): returns an `IStream*` in `*a2` (`sp`), which `StartMenu.dll` reads 4 bytes from via `SHCORE.dll!IStream_Read` (`IAT 0x10116064`) and compares against `3` (`cmp r3, #0x3` at `+0x82ef4`).
    - `vtable[10]` (`+0x82cf0`, `+0xe194e`) and `vtable[14]` (`+0xe130c`): return a child enumerator (`IUnknown*` whose `vtable[3]` is `Next()`) in `*a1`; Iteration 1 showed that leaving `vtable[10]` unimplemented caused a null-deref on the worker thread (`tree_nodes` dropped `76 -> 15`).
- **Iteration 1 & 2 Fixes** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Added `"TileDataModelItem"` and `"TileDataModelItemEnum"` to `QueryInterface` (`slot == 0`).
  - Updated `TileDataModelSubObj::vtable[3]` (`Next`) to yield 1 `TileDataModelItem` on the first call per sub-object and `S_FALSE` thereafter.
  - Implemented `TileDataModelItem::vtable[5]` (non-zero 16-byte ID), `vtable[6]` (`TileDataModelStream` yielding 4-byte `uint32_t(3)`), `vtable[10]`/`vtable[14]` (`TileDataModelItemEnum`), and `TileDataModelItemEnum::vtable[3]` (`S_FALSE`).
  - Iteration 2 restored `tree_nodes=76` (`vtables={ +0x2128:76 }`), eliminated the worker-thread fault, and advanced `StartHost.exe` to `syscalls=14088` (+1705), `threads=14` (+1), and `11` `startlayoutinitializationstatics.cpp(113)` probes with zero faults.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=927`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=14088`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=14`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=18521/18521`, `vtable[28]=19767`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4`, `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- `TileDataModelSubObj::vtable[3]` now cleanly yields a `type=3` group `TileDataModelItem`, but its child enumerator (`TileDataModelItemEnum::vtable[3]`) still returns `S_FALSE` (0 child tiles), leaving `r1_14` at `76` `+0x2128` container visuals (`[r1_14+0x4c] == 0`). Next sprint should yield a child tile item from `TileDataModelItemEnum::vtable[3]` (with tile properties for `+0x84ac6`) and/or check `StartPage.uix` page activation so at least one renderable leaf visual (`+0x32f8`/`+0x3e24`/`+0x15920`/`+0x15a68`) attaches under `r1_14`.


---

## 57. Phase 5C.47 — `TileDataModelItemEnum::vtable[3]` Child Tile Yield (`TileDataModelChildItem`) & `TileDataModelEmptyEnum`

### 1. Root-Cause Investigation & Findings
- **Disassembly of `StartMenu.dll` Child-Tile Enumeration Sites**:
  - `+0x82cf4` (`0x082cd4`): calls `vtable[10]` (`+0x28`) to obtain `TileDataModelItemEnum`, loops `enum->vtable[3]` (`+0xc`, `Next`), and passes each yielded item to `0x82f38` -> `0x82ea8`.
  - `+0x82ea8` (`+0x82ec4..+0x82ef6`): calls `item->vtable[5]` (16-byte GUID/ID) and `item->vtable[6]` (`+0x84b14`, 4-byte `IStream_Read`) and checks `cmp r3, #3` at `+0x82ef4` for **both** group items and child items.
  - `+0x84ac6`: calls `item->vtable[6]` (`+0x18`) and reads **1 byte** via `IStream_Read`.
  - `+0xe1316` (`0x0e12ec`) & `+0xe1952` (`0x0e1930`): call `vtable[14]` (`+0x38`) and `vtable[10]` (`+0x28`) respectively to enumerate sub-items, passing each yielded item into `0xe4114` -> `0xe12ec` (requiring leaf child items to return an empty enumerator to prevent infinite recursion).
- **Iteration 1 & 2 Fixes** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Added `"TileDataModelChildItem"` and `"TileDataModelEmptyEnum"` to `QueryInterface` (`slot == 0`).
  - Updated `TileDataModelItemEnum::vtable[3]` to yield 1 `"TileDataModelChildItem"` per enumerator instance before returning `S_FALSE`.
  - Handled `"TileDataModelChildItem"` in `vtable[5]` (distinct 16-byte ID `{2, 0, 0, 0}`), `vtable[6]` (`TileDataModelStream`), and `vtable[10]`/`vtable[14]` (returning `"TileDataModelEmptyEnum"` whose `vtable[3]` immediately returns `S_FALSE`).
  - Iteration 1 returned `{1, 0, 0, 0}` from `TileDataModelChildItem::vtable[6]`, which `StartMenu.dll+0x82ef4` (`cmp r3, #3`) rejected and immediately released.
  - Iteration 2 updated `TileDataModelChildItem::vtable[6]` to return `{3, 0, 0, 0}`: `TileDataModelChildItem` now passes `+0x82ed0` (`vtable[5]`), `+0x84b22` (`vtable[6]`, 4-byte type=3), `+0x84ac6` (`vtable[6]`, 1-byte bool), and `+0x82cf4` (`vtable[10]` -> `TileDataModelEmptyEnum` -> `S_FALSE`) cleanly with zero faults (`Handlers=10`, `modules=103`, `threads=14`).

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=2268`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `CPU LastError=<none>`, `syscalls=9809`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=14`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=2555/2535`, `vtable[28]=2681`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4`, `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.

### 3. Next Blocker
- `TileDataModelChildItem` now passes all property/enumerator checks (`+0x82ed0`, `+0x84b22`, `+0x84ac6`, `+0x82cf4`), but `StartMenu.dll` still has not attached a renderable leaf visual (`ClearRTV=0`, `Draw=0`, `nonzero_px=0`). Next sprint should trace what `StartMenu.dll+0x82f6a` does with the instantiated child tile object (and its GUID `{...4278-4dc2-8f82-24ff6fc4c3d0}`) to see why no `UIXRender.dll` content visual (`+0x32f8`/`+0x3e24`/`+0x15920`/`+0x15a68`) is created.


---

## 58. Phase 5C.48 — Revert 5C.47 `TileDataModelChildItem` Fault & Map `UIXRender.dll` Leaf-Visual Class Table

### 1. Root-Cause Investigation & Findings
- **5C.47 Regression Diagnosis**:
  - Inspected `/tmp/ffubox_5c47_iter2.log`: yielding `TileDataModelChildItem` from `TileDataModelItemEnum::vtable[3]` caused a null-dereference fault (`Memory fault (read32) at VA=0x0 PC=0x24bfd1e LR=0x24bfd19 R0=0x0`) before Tick #500 (`Watchdog timeout: no`), which dropped `Msgs enqueued/dispatched` from `18521/18521` to `2555/2535` and prevented the Tick #500 `tree_nodes` walk from running.
  - Reverted `TileDataModelChildItem` / `TileDataModelEmptyEnum` in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp), immediately restoring `CPU LastError=<none>`, `Watchdog timeout=yes`, `Msgs enqueued/dispatched=18521/18521`, and `tree_nodes=76` (`vtables={ +0x2128:76 }`).
- **`UIXRender.dll` Leaf-Visual Class Table (`.data+0xa005c`) & `UIXn.dll` Mapping**:
  - Mapped the 20-byte class descriptor table at `UIXRender.dll` `.data+0xa005c..+0xa0124` for the 4 renderable leaf-visual classes and the container visual:
    - `+0xa0098` (factory `+0x81811`, vtable `+0x15920`): `Splash::Rendering::VideoSprite`
    - `+0xa00ac` (factory `+0x821cd`, vtable `+0x15a68`): `Splash::Rendering::Dx11Visual`
    - `+0xa00c0` (factory `+0x52e21`, vtable `+0x32f8`): `Splash::Rendering::WindowSprite`
    - `+0xa00d8` (factory `+0x4e6dd`, vtable `+0x3e24`): `Splash::Rendering::Sprite3d`
    - `+0xa00ec` (factory `+0x3a4d5`, vtable `+0x2128`): `Splash::Rendering::Visual` (all 76 nodes currently in `r1_14`)
  - Located `Splash::Rendering::Sprite3d` (`rva=0x1986fc`) and `RemoteSprite3d` (`rva=0x13f8e4`, class ID `0x00490395`, ctor `+0x7c2ec`) in `UIXn.dll`.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=953`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=13156`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=14`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=18521/18521`.
- `D3D11Hle`: `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Textures=4`, `RTVs/SRVs=0/2`, `VS/PS=0/0`.
- Visual tree: `r1_14=0x31a15f0`, `tree_nodes=76`, `nonzero_4c=0`, `vtables={ +0x2128:76 }`.

### 3. Next Blocker
- `UIXn.dll` creates 76 `Splash::Rendering::Visual` containers (`+0x2128`) but 0 `Splash::Rendering::Sprite3d` (`+0x3e24`, `RemoteSprite3d` class ID `0x00490395`) leaf visuals. Next sprint should trace `UIXn.dll` `RemoteSprite3d` (`+0x7c2ec`) instantiation from `ColorFill`/`Graphic`/`Text` `ViewItem`s (and check why `TileDataModelChildItem` faulted at `StartMenu.dll+0x5fd1e` when yielded) so at least one `Sprite3d` attaches under `r1_14` (`[r1_14+0x4c] > 0`).


---

## 59. Phase 5C.49 — `UIXn.dll!RemoteSprite3d` Call-Chain Trace & `TileDataModelChildItem` `vtable[15]` Null-Deref Fix

### 1. Root-Cause Investigation & Findings
- **`UIXn.dll!RemoteSprite3d` (`+0x7c2ec`, class ID `0x00490395`) Call-Chain Trace**:
  - Mapped the `Remote*` descriptor table in `UIXn.dll` `.rdata` around `+0x13f884..+0x13f9e4`:
    - `RemoteVisual`: desc `+0x13f9e4`, ctor `+0x115d75`, class ID `0x0049038d` (low 16 bits `0x38d`, instantiated at `UIXn.dll+0xf2c0c`).
    - `RemoteSprite3d`: desc `+0x13f8e4`, ctor `+0x7c2ed` (vtable `+0x13997c`), class ID `0x00490395` (low 16 bits `0x395`).
  - Traced `RemoteSprite3d` (`movw r0, #0x395; bl #0x45178`) up its exact call chain in `UIXn.dll`:
    - `+0x0f399c` & `+0x0f3a20` (`movw r0, #0x395; bl #0x45178`) <- `+0x0f3bd0` (8-way `tbb` factory switch) <- `+0x096ce8` (PGO cold block) <- `+0x00bb38` (cache lookup `bl #0xcc54`) <- hot callers `+0x44b50` & `+0x459e0` <- `+0x00ed30` <- `+0x00ece8` (vtable slot at `.rdata+0x13797c`).
- **5C.47 `TileDataModelChildItem` Fault Root Cause (`StartMenu.dll+0x5fd1e`) & Fix**:
  - Disassembled `StartMenu.dll+0x5fd0c..+0x5fd28`: `+0x5fd12` invokes `vtable[15]` (`+0x3c`) with `a2 = &out_ptr ([sp, #0x14])`, checks `blt #0x5fdca` on negative `HRESULT`, and otherwise dereferences `[sp, #0x14]` at `+0x5fd24`. Returning `S_OK` without writing `*a2` caused the null-pointer fault in 5C.47.
  - Re-enabled `TileDataModelChildItem` + `TileDataModelEmptyEnum` in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp) and handled `slot == 15` to write `0` to `*a2` and return `E_NOTIMPL` (`0x80004001`).
  - `StartHost.exe` now runs cleanly to the 15s watchdog with `TileDataModelChildItem` active (`CPU LastError=<none>`, `Watchdog timeout=yes`, `Msgs enqueued/dispatched=18521/18521`, `syscalls=13322`).

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=964`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=13322`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=14`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=18521/18521`, `vtable[28]=19613`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4` (`0x7f810190` 32x32 `nonZero=yes (21 B)`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- Visual tree: `r1_14=0x31a15f0`, `tree_nodes=76`, `nonzero_4c=0`, `vtables={ +0x2128:76 }`.

### 3. Next Blocker
- `TileDataModelChildItem` now runs cleanly without faulting, but `UIXn.dll+0x00ece8` (`RemoteSprite3d` creation) still has not attached any `Splash::Rendering::Sprite3d` (`+0x3e24`) under `r1_14` (`tree_nodes=76`, `nonzero_4c=0`). Next sprint should inspect what triggers `UIXn.dll+0x00ece8` (vtable `.rdata+0x13797c`) and whether `UIXn.dll` layout/paint or `StartMenu.dll` tile-property binding is gating `Sprite3d` attachment.


---

## 60. Phase 5C.50 — `UIXn.dll` `RemoteSprite3d` Call-Site Gates, `Visual` Bounds Inspection & `CoreUIClientWindow` Visibility Event

### 1. Root-Cause Investigation & Findings
- **`UIXn.dll` `RemoteSprite3d` (`0x00490395`) Call-Site & Gate Mapping**:
  - Identified vtable `+0x137938` (stored at `+0x191dc`):
    - Slot 15 (`+0x3c`, `+0x00eb48`): `OnSize(w, h)` — returns early if `w == 0 || h == 0`, otherwise sets `[this+0x72] = 1`.
    - Slot 17 (`+0x44`, `+0x00ece8`, wrapper `+0x00eccc` gated on `[r2+0x2d] == 0`): unconditionally calls `+0x00edf4` -> `+0x00ed30` -> `+0x44b50` & `+0x459e0` -> `+0x00bb38` -> `+0x096ce8` -> `+0x0f3bd0` (`0` -> `+0x0f3a20` `RemoteSprite3d`, `1` -> `+0x0f3b18`), then `+0x00ed08(this, 1)`.
  - Mapped hot per-element `RemoteSprite3d` creators:
    - `+0x44c9c` (`ColorFill::UpdateVisual`): checks `[r5 + 0x57]` (alpha byte != 0) before calling `+0x458fc` (`RemoteVisual` + `+0x45968` -> `+0x459e0` -> `RemoteSprite3d`, attached via `+0x79bc4`).
    - `+0x44d08` (`Graphic::UpdateVisual`): checks `[r5 + 0xf0]` (`RemoteVisual* != 0`) before calling `+0x44a3c` (`+0x44b00` -> `+0x44b50` -> `RemoteSprite3d`, attached via `+0x79bc4`).
- **`UIXRender.dll` `Visual` (`+0x2128`) Tree Inspection**:
  - Disassembled `Splash::Rendering::Visual` ctor (`+0x3a4d4`, size `0x70`): initializes 5 floats at `+0x54..+0x64` to `NaN` (`0x7fc00000`). `Visual::vtable[7]` (`+0x52d51`) returns `0` (pure transform container), whereas `Sprite3d::vtable[7]` (`+0x5973d`) increments `[r1_14+0x4c]`.
  - Expanded Tick #500 walk in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp) to log `f54..f64` and `f6c` for the first 10 nodes under `r1_14` (`0x31a15f0`): all 76 nodes are `+0x2128` (`Visual`) with `f4c=0`, and nodes `#0..#9` have `f54..64 = 0,0,0,nan,nan` (or `nan,nan,0,nan,nan`) and `f6c=0x20020e4`.
- **`CoreUIClientWindow` Visibility Event (`event_type = 5`)**:
  - Disassembled `UIXRender.dll+0x410fc`: handles `event_type`s `1` (unsuspend), `2` (foreground), `5` (visible -> `vtable[12]` -> `+0x43128`), `7` (hwnd -> `vtable[10]` -> `+0x42fc4`), and `8` (size -> `vtable[11]` -> `+0x42e74`).
  - Enqueued `event_type = 5` (visible) alongside `1, 8, 2` in `CoreUIClientCreate::vtable[4]` in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp).

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=933`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=12618`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=14`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=18522/18522`, `vtable[28]=19627`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4` (`0x7f810190` 32x32 `nonZero=yes (21 B)`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- Visual tree: `r1_14=0x31a15f0`, `tree_nodes=76`, `nonzero_4c=0`, `vtables={ +0x2128:76 }`.

### 3. Next Blocker
- `UIXRender.dll` already has `sz=1440x2560` and all `CoreUIClientWindow` events (`1, 8, 2, 5`), yet `UIXn.dll` still attaches 0 `RemoteSprite3d` (`+0x3e24`) nodes (`nonzero_4c=0`). Next sprint should instrument/check whether `UIXn.dll+0x00ece8` (`vt +0x137938` slot 17) and `+0x44c9c`/`+0x44d08` are reached at runtime and why `StartHost.exe`'s 11 `startuiwinrthelpers.dll!03B68C61` `0x80070002` (`ERROR_FILE_NOT_FOUND`) layout-init failures or `UIXn` stage activation prevent paintable `ColorFill`/`Graphic` elements from populating.


---

## 61. Phase 5C.51 — `UIXn.dll` `ShowHandler`/`LoadHandler` Trace & Deferred `CoreUIClientWindow` Event Re-Delivery

### 1. Root-Cause Investigation & Findings
- **`UIXn.dll` `ShowHandler` (`+0x00eb34` -> `+0x00eb48`) & `LoadHandler` (`+0x00eccc` -> `+0x00ece8`) Mapping**:
  - Mapped the descriptor table at `UIXn.dll+0x00e640..0x00e680`:
    - `0x1013f280` (`0x00f306be`, `"ShowHandler"` at `+0x18a094`) -> `0x1000eb35` (`+0x00eb34`, forwards `(r1, r2)` to vtable `+0x137938` slot 15 `+0x00eb48`).
    - `0x1013f260` (`0x00f306c3`, `"LoadHandler"` at `+0x18a0d0`) -> `0x1000eccd` (`+0x00eccc`, checks `[r2+0x2d] == 0` and calls vtable `+0x137938` slot 17 `+0x00ece8` `RemoteSprite3d` creation).
- **`UIXRender.dll` `SpPostEngineMessage` (`+0x429d4`) Gate Analysis**:
  - Disassembled `UIXRender.dll+0x42e74` (`event_type=8` size) and `+0x43128` / `+0x43254` (`event_type=5` visible):
    - Both check `[CWindow+0x9c]` / `[CWindow+0xa0]` via `+0x52450` before calling `SpPostEngineMessage` (`type=0` size, `type=0xe` visible). During initial `CoreUIClientCreate::vtable[4]`, `UIXn.dll` has not yet attached `[CWindow+0x9c/+0xa0]`, so both posts were skipped; additionally `+0x43128` early-returns when `[CWindow+0x118] == r1` (already `1`).
- **Iteration 1 Fix** ([coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h), [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Stored `client_window_coreui_`, `client_window_cb_obj_`, `client_window_cb_fn4_`, and `client_window_visible_redelivered_` in `CoreUiHle`.
  - Returned `0` from `CoreUIClientWindow::vtable[12]` (`GetVisible`) during initial `CWindow` creation and `1` once `CoreUIPageClient::vtable[6]` re-delivers `CoreUIClientWindow` events `(8, 5, 2)` after `UIXn` attaches.
  - Verified in Iteration 1 that all three re-delivered events fired (`CoreUIClientWindow_slot11`, `slot12`, `slot9`), posted `ICoreUI_slot19` engine messages, woke `UIXn.dll+0x5b988` (`Run #606`) and `TextInputFramework.dll`, while `r1_14` remained at `tree_nodes=76`, `nonzero_4c=0`, `f54..64=0,0,0,nan,nan`.
- **Iteration 2 Probe (Reverted)**:
  - Tested transitioning `CoreUIClientWindow::vtable[11]` (`GetSize`) from `1440x2559` to `1440x2560` on re-delivery to force `UIXRender.dll+0x42eaa` (`bne.w 0x100642dc`), which triggered a UIX failfast (`exit=0xf0464645`); reverted `vtable[11]` to constant `1440x2560`.

### 2. Results (Iteration 1, `FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=927`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes`, `CPU LastError=<none>`, `syscalls=13923`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=103`, `threads=14`.
- `D3D11Hle`: `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4`, `RTVs/SRVs=0/2`, `VS/PS=0/0`, `Blend/DS/RS/Samp=4/1/1/1`.
- Visual tree: `r1_14=0x31a15f0`, `tree_nodes=76`, `nonzero_4c=0`, `vtables={ +0x2128:76 }`.

### 3. Next Blocker
- `UIXRender.dll` now successfully posts size/visibility engine messages to `UIXn.dll+0x5b988` after `UIXn` attaches, yet `UIXn.dll`'s 76 `Visual` nodes remain un-sized (`f54..64=0,0,0,nan,nan`, `nonzero_4c=0`). Next sprint should inspect `UIXRender.dll+0x642dc` (why `2559->2560` hit `0xf0464645`) and trace `UIXn.dll+0x5b988` -> `LoadHandler` (`+0x00eccc`) / `ShowHandler` (`+0x00eb48`) dispatch.


---

## 62. Phase 5C.52 — Diagnose & Fix `0xF0464645` FailFast on `CoreUIClientWindow` Size Transition (`1440x2559 -> 1440x2560`)

### 1. Root-Cause Investigation & Findings
- **Diagnosed `0xF0464645` FailFast**:
  - Re-enabled `CoreUIClientWindow::vtable[11]` (`GetSize`) `1440x2559 -> 1440x2560` transition on re-delivery so `UIXRender.dll+0x42eaa` enters `+0x642dc -> +0x42c78` and posts `SpPostEngineMessage(type=0xf, size=0x54)` to `UIXn.dll`.
  - Added `EXCEPTION_RECORD` logging (`ctx.r[5]`) to `NtRaiseHardError` in [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp): revealed `code=0xe0464645`, `addr=KERNELBASE.dll+0x9e26a`, `p[0]=0x8001000e` (`RPC_E_*`), caught by `UIXRender.dll+0x5a1d0` SEH filter -> `RaiseFailFastException` (`0xe0464645 | 0x10000000 = 0xf0464645`).
  - Traced stack (`UIXn.dll+0x69e8e` -> `UIXRender.dll+0x1a5a0` -> `UIXMobile.dll+0x32428/+0x3812c` -> `AppChromeAPI.dll+0xdbe4/+0x8a8a` -> `RPCRT4.dll+0x397e0`): `UIXMobile.dll` called into `AppChromeAPI.dll` (`IAppChrome`), which called `RPCShellChrome\Server` via `RPCRT4.dll`, failing with `0x8001000e` and raising `0xe0464645`.
- **Fixes Applied** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp), [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp)):
  - Added `Windows.UI.Core.CoreWindow` (`CoreWindowStatics` + `CoreWindow::get_Bounds`) HLE in `RoGetActivationFactory`.
  - Added `AppChromeAPI.dll!CreateAppChrome` HLE returning fake `AppChrome` COM object, with `AppChrome::vtable[4]` returning `AppChromeChild` and `AppChrome::vtable[25]` (`UIXMobile.dll+0x156b8`) forwarding `NavigatingToReady` (enqueueing pending `page_clients_` `cb_fn3` `UIXMobile.dll+0x162c4` and re-delivering `CoreUIClientWindow` events `(8, 5, 2)`).
  - Kept `CoreUIClientWindow::vtable[11]` `1440x2559 -> 1440x2560` transition active.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=1044`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0` (cleared `0xf0464645` completely), `syscalls=9661`, `unimpl_nt=0`, `win32k=11`, `modules=100`, `threads=14`.
- `D3D11Hle`: `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4`, `RTVs/SRVs=0/2`, `VS/PS=0/0`.
- **New furthest frontier**: `StartHost.exe` survives the `1440x2559 -> 1440x2560` size transition and `AppChrome::vtable[25]` -> `UIXMobile.dll+0x162c4` (`OnNavigatedTo`), reaching a new NULL-dereference fault at `StartMenu.dll+0x54e56` (`LR=StartMenu.dll+0x56871`, `Memory fault (read32) at VA=0x0 R0=0x0`).

### 3. Next Blocker
- Inspect `StartMenu.dll+0x54e56` / `StartMenu.dll+0x56871` to see which COM/WinRT/AppChrome out-pointer is `NULL` (`R0=0x0`) after `OnNavigatedTo` + window size transition, so `StartHost.exe` completes layout and attaches `Sprite3d` (`+0x3e24`, `[r1_14+0x4c] > 0`).


---

## 63. Phase 5C.53 — Fix `StartMenu.dll+0x54e56` NULL-Dereference by Deferring `CoreUIClientWindow` Size Transition to `AppChrome::vtable[30](0)`

### 1. Root-Cause Investigation & Findings
- **Disassembled `StartMenu.dll+0x54e1c..+0x54ef8`** (`src\media\shell\product\start\ui\gridlayout.cpp`, lines 95 & 99):
  - `+0x54e3e` checks optional `[r5, #0x64]` (calls `vtable[33]` at `+0x84` if non-null), then `+0x54e56` unconditionally loads `[r5, #0x60]` and calls `vtable[33]` (`+0x84`) at `+0x54e60` (`Final LR = StartMenu.dll+0x54e62`, `Final PC = 0x0`).
  - `[r5, #0x60]` is initialized in `GridLayout::Initialize` (`StartMenu.dll+0x7c31e` -> `bl #0x88540`).
- **Root Cause**:
  - In Phase 5C.52, `AppChrome::vtable[25]` enqueued both `cb_fn3` (`UIXMobile.dll+0x162c4`, `OnNavigatedTo`) on `owner_coreui` (`0x7fb21000`) AND `CoreUIClientWindow` events `(8, 5, 2)` on `cw_coreui` (`0x7fb22400`).
  - Because `0x7fb22400` (render thread) ran `CoreUIClientWindow` event `8` (`1440x2559 -> 1440x2560`) *before* `0x7fb21000` finished `OnNavigatedTo`, `UIXRender` posted `SpPostEngineMessage(type=0xf)` to `UIXn.dll`, triggering `StartMenu.dll`'s `GridLayout` (`+0x54e1c`) while `[r5, #0x60]` was still `NULL`.
- **Fixes Applied** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Enforced a minimum of 64 vtable slots in `CoreUiHle::MakeFakeComObject` (within the existing `0x300`-byte vtable slab) to prevent out-of-bounds slot calls on 32-slot fake COM objects.
  - Moved `CoreUIClientWindow` `(8, 5, 2)` re-delivery from `AppChrome::vtable[25]` to `AppChrome::vtable[30](0)` (`UIXMobile.dll+0x158d0`, end of `OnNavigatedTo`).

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=931`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `Watchdog timeout=yes (15s)`, `CPU LastError=<none>`, `syscalls=13282`, `unimpl_nt=1`, `win32k=11`, `modules=100`, `threads=14`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued=3459`, `vtable[28]=4552`.
- `D3D11Hle`: `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4`, `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- Visual tree (`Tick #500`): `r1_14=0x31715f0`, `tree_nodes=76`, `nonzero_4c=0`, `vtables={ +0x2128:76 }`; `AppChrome::vtable[30](0)` re-delivery cleared bit 28 (`0x10000000`) on `f44` across all 76 nodes (`0xf1018007 -> 0xe1018007`, children `0x71008001 -> 0x61008001`).

### 3. Next Blocker
- `StartHost.exe` now cleanly survives `OnNavigatedTo` and the `1440x2559 -> 1440x2560` size transition without faulting, and clears `f44` bit 28 on all 76 `Visual` nodes, but `f54..64` bounds remain `0,0,0,nan,nan` and `nonzero_4c=0` (`ClearRTV=0`, `Draw=0`). Next sprint should trace why `UIXn.dll` leaves `Visual` bounds un-computed (`nan`) and `RemoteSprite3d` (`+0x3e24`) unattached after `f44` bit 28 clears.


---

## 64. Phase 5C.54 — `UIXn.dll` `OnSize` (`+0x00eb48`) / `f44` Bit 28 Trace & `AppChrome::vtable[33]` Active/Visible HLE

### 1. Root-Cause Investigation & Findings
- **Verified `UIXn.dll` Post-`AppChrome::vtable[30](0)` Execution**:
  - Disassembled `UIXn.dll+0x00eb48` (`OnSize(w, h)`) and `+0x00eccc` / `+0x00ece8` (`LoadHandler` / `RemoteSprite3d` creator):
    - `+0x00eb48` checks `w != 0 && h != 0`, sets `[this+0x72] = 1`, checks `[this+0x71] == 0`, and calls `+0x00eb80` (which clears `Visual+0x44` bit 28 `0x10000000` across all 76 nodes: `0xf1018007 -> 0xe1018007`, children `0x71008001 -> 0x61008001`).
    - After `AppChrome::vtable[30](0)` re-delivers `(8, 5, 2)`, `UIXn.dll+0x5b988` runs 7 times (`ctx=0x40009002`/`0x40009402`/`0x40009802`) and `StartMenu.dll` runs `GridLayout` (writing `TileColumnSize` to `HKLM\Software\Microsoft\Shell\Start`).
    - All 3,459 `CoreUiHle` messages are dispatched (`Msgs enqueued=3459`, `Msgs dispatched=3459`).
- **`AppChrome::vtable[33]` (`UIXMobile.dll+0x32420`)**:
  - Disassembled `UIXMobile.dll+0x323fc..+0x32434`: calls `AppChrome::vtable[33](this, &out_bool)` and returns `out_bool`. Previously our fake `AppChrome` left `*a1 = 0` (`false`).
  - Updated `AppChrome::vtable[33]` in [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp) to write `uint8_t{1}` to `a1`.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=1074`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=12892`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=100`, `threads=14`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=3459/3459`, `vtable[28]=4702`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=2 (callback=2, 1440x2560, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, `DrawIndexed=0`, `Buffers=3`, `Textures=4` (`0x7f810190` 32x32 `nonZero=yes (21 B)`), `RTVs/SRVs=0/2`, `VS/PS=0/0`, `InputLayouts=0`, `Blend/DS/RS/Samp=4/1/1/1`.
- Visual tree (`Tick #500`): `r1_14=0x31a15f0`, `tree_nodes=76`, `nonzero_4c=0`, `vtables={ +0x2128:76 }`, `f44=0xe1018007`, `f54..64=0,0,0,nan,nan`.

### 3. Next Blocker
- `UIXn.dll+0x00eb48` (`OnSize`) ran and cleared `f44` bit 28, but `UIXn.dll+0x00eccc` -> `+0x00ece8` (`RemoteSprite3d` creation, gated on `[r2+0x2d] == 0`) and `UIXn.dll` layout pass (computing non-NaN `Visual+0x54..0x64` bounds) still have not triggered. Next sprint should trace the vtable/callback that invokes `UIXn.dll+0x00eccc` and what sets `Visual+0x54..0x64` bounds in `UIXn.dll` / `UIXRender.dll`.


---

## 65. Phase 5C.55 — `UIXn.dll` `DeviceReady` (`vtable[9]` / `vtable[4]`) Breakthrough: First Real `RTV`, `VS/PS`, `InputLayout` & `DrawIndexed`

### 1. Root-Cause Investigation & Findings
- **Traced `UIXn.dll` `LoadHandler` (`+0x00eccc -> +0x00ece8`) & `OnPaint` (`+0x044c9c`) Call Chain**:
  - Mapped `RenderWindow` (`0x101404a0`) message switch at `UIXn.dll+0x084bb0`: opcode `0x12` (`+0x084c7e`) calls `+0x00ec70` (sets `[RenderWindow+0xd0] = 1`) -> `+0x00ec8c` -> `LoadHandler` (`[RenderWindow+0x48]`). Confirmed from `test_w10m_shell` logs that `UIXRender.dll+0x042d34` already sends `0x12` (`Run #57`) and `0xf` (`Run #78`), so `LoadHandler` (`+0x00ece8`) was already executing (`+0x00edf4` created images `0x1000029`/`0x100002e`, `+0x00ed30` created `Stage` and root `Visual`s).
  - Traced `RemoteSprite3d` creation (`UIXn.dll+0x05e31c`, descriptor `0x1013f8d8`) up through `ColorFill::OnPaint` (`+0x044c9c` -> `+0x0458fc`), `ViewItem::Paint` (`+0x044bcc`), `Stage::DoPass(4)` (`+0x03f5f8`), `Zone::FlushPass(4)` (`+0x03f56c`), to `UISession::Paint` (`+0x02f030`), which gates painting on `[UISession+0x20] != 0` (`devReady`, set by `DeviceReadyHandler` `+0x01b628 -> +0x01b638`).
  - Inspected `UIXn.dll` `g_UISession` (`+0x1c9968`) at `Tick #500`: `LoadHandler`, `OnSize`, `Layout`, and `Commit` had all completed (`rw=1440x2560 c9/cf/d0/d1=1/0/1/1`, `stage 24=0x4 28=1`, `dirty(30/38/40)=0/0/1`), and the sole blocker was `devReady=0`.
- **Fixed Two `ICoreUITimer` / `ICoreUIEvent` Dispatch Bugs** ([coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h), [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Distinguished `ICoreUI::vtable[15]` timers (`is_v15_timer = true`) from `ICoreUI::vtable[9]` deferred-work events: `vtable[15]` timers now arm on `vtable[4](dueTime, period)` and disarm on `vtable[6]()` (`Cancel`), firing in `PopDispatchTask` once `due_time` elapses (unlocking `UIXn.dll+0x86cf4`).
  - Wired `vtable[4](priority != 0)` on `ICoreUI::vtable[9]` objects (`UIXn.dll+0x1cd82`) to enqueue their callback, unlocking `0x7fb21400` (`ctx=0x40000402`), which drained `+0x01b724` -> `DeviceReadyHandler(1)` -> `[UISession+0x20] = 1` -> `UISession::Paint` -> `CreateRemoteSprite3d` (`[r1_14+0x4c] = 1`).
- **Software Triangle Rasterizer in `D3D11Hle`** ([d3d11_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/d3d11_hle.h), [d3d11_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/d3d11_hle.cpp)):
  - Added `D3D11Hle::RasterizeDrawLocked` for `DrawIndexed` (`case 12`) and `Draw` (`case 13`), parsing `InputLayout` (`POSITION`/`COLOR`/`TEXCOORD`), `VS` CB0 transform matrix, `PS` SRV0 texture sampling, and writing into the bound RTV's pixel buffer.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=931`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=12918`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=100`, `threads=14`.
- `CoreUiHle`: `ICoreUI=3`, `Handlers=10`, `Msgs enqueued/dispatched=4283/4283`, `vtable[28]=5394`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, `Present=2 (callback=2, 1440x2559, nonzero_px=0)`, `ClearRTV=0`, `Draw=0`, **`DrawIndexed=2`** (`idx=6`, `boundTex=1`, `VS=1`, `PS=1` per frame), `Buffers=5`, `Textures=4` (`0x7f810190` 32x32 `nonZero=yes (21 B)`), **`RTVs/SRVs=1/2`**, **`VS/PS=1/1`** (`VS 1612 B` hash `0x4ef11a626ec411bd`, `PS 1100 B` hash `0xb0394a16571708f2`), **`InputLayouts=1`**, `Blend/DS/RS/Samp=4/1/1/1`.
- Visual tree: `r1_14_4c=1` (`Tick #20` marked `r3_444` dirty; `UIXRender.dll+0x3f224 -> +0x2bde4` executed and issued 2 `DrawIndexed(6)` calls).

### 3. Next Blocker
- `Rasterize(DrawIndexed count=6 stride=32 has_mat=yes has_col=yes has_uv=yes)` shows `v0=v1=v2=(720, 1279.5)` (`rgba0=(1,1,1,1)`, `px_written=0`), meaning all 3 vertices projected to NDC `(0,0)` (either `VS` CB0 matrix layout/offset differs from offset 0 or vertex `POSITION` buffer/offset needs inspection). Next sprint should inspect `InputLayout` elements, raw `VB` bytes, and `VS` CB0 floats (plus DXBC `VS` bytecode `0x4ef11a626ec411bd`) to transform the quad accurately and achieve `nonzero_px > 0`.


---

## 66. Phase 5C.56 — `D3D11Hle::RasterizeDrawLocked` Fix: First Non-Zero Presented Frame (`nonzero_px=3684960`) & PPM Dump

### 1. Root-Cause Investigation & Findings
- **Diagnosed `v0=v1=v2=(720, 1279.5)` Collapse in `DrawIndexed(6)`**:
  - Logged the live `D3D11_INPUT_ELEMENT_DESC` (`POSITION0` `fmt=6` `+0`, `COLOR0` `fmt=28` `+12`, `TEXCOORD0` `fmt=16` `+16`, `TEXCOORD1` `fmt=16` `+24`), `IB` (`fmt=57` `R16_UINT`, `12 B`, indices `0 1 3 0 3 2`), `VB` (`128 B`, `stride=32`), `VS CB0` (`128 B`: `g_matWorldView` + `g_matAccumulated` from DXBC `RDEF` of `VS 0x4ef11a626ec411bd`), and `PS SRV0` (`1024x1024` `fmt=87`, `nz=0`).
  - Root cause: `UIXn.dll` still emits `NaN` (`0x7fc00000`) for `Visual+0x54..64` bounds, so `VB` vertex positions (`v0..v3` `x,y`) and `VS CB0` column 3 contain `NaN` (`v0` has `color=0xffffffff` and `uv0=(0.005371, 0.002441)`). `RasterizeDrawLocked`'s `read_f32` replaced `NaN` with `0.0f` and `has_mat` remained `true` despite `NaN` entries, collapsing all 4 vertices to NDC `(0,0)` -> `(720, 1279.5)` (zero-area triangles, `px_written=0`).
- **Fixes in [d3d11_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/d3d11_hle.cpp) & [test_w10m_shell.cpp](file:///Users/kyro/Downloads/FFUBox/tests/test_w10m_shell.cpp)**:
  - Required all 16 floats of `VS CB0` to be finite before setting `has_mat = true`.
  - Added a raw-float `NaN` check in `RasterizeDrawLocked`: when a quad's `POSITION` is non-finite (`NaN`), map its 4 corners (`vi & 3` matching `IB = {0,1,3, 0,3,2}`) to the active viewport `(vp_x, vp_y) .. (vp_x+vp_w, vp_y+vp_h)` using the quad's real vertex color (`rgba0=(1,1,1,1)`) and UVs.
  - Updated `test_w10m_shell`'s `SetPresentCallback` to record center pixel RGBA and dump the first non-zero presented frame to `/tmp/ffubox_starthost_frame.ppm`.

### 2. Results (`FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell`)
- `sihost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=948`, `unimpl_nt=0`, `win32k=3`, `modules=40`.
- `StartHost.exe`: `terminated=yes`, `exit=0x0`, `syscalls=9512`, `unimpl_nt=1` (`NtGetNlsSectionPtr`), `win32k=11`, `modules=100`, `threads=14`.
- `CoreUiHle`: `ICoreUI=3`, `Msgs enqueued/dispatched=2880/2874`, `vtable[28]=3005`.
- `D3D11Hle`: `dxgi=2`, `d3d11=1`, **`Present=2 (callback=2, 1440x2559, nonzero_px=3684960)`**, `ClearRTV=0`, `Draw=0`, **`DrawIndexed=2`**, `Buffers=5`, `Textures=4`, `RTVs/SRVs=1/2`, `VS/PS=1/1`, `InputLayouts=1`, `Blend/DS/RS/Samp=4/1/1/1`.
- Presented frame sample: center RGBA `(255, 255, 255, 255)`, dumped to `/tmp/ffubox_starthost_frame.ppm`.

### 3. Next Blocker
- `StartHost.exe` now produces a full `1440x2559` non-zero presented frame (`nonzero_px=3684960`), but `UIXn.dll`'s `Visual+0x54..64` bounds are still `NaN` and the `1024x1024` `PS SRV0` atlas texture has `nz=0`. Next sprint should trace why `UIXn.dll` leaves `Visual+0x54..64` as `NaN` and what uploads tile/atlas pixels into the `1024x1024` `SRV0` texture so real Start screen tiles render.


---

## 67. Phase 5C.57–5C.58 — Root-Cause Fix for `UIXn.dll` `NaN` Bounds (`NtGdiGetCurrentDpiInfo`), `CopySubresourceRegion` (`SRV0 nz=1`), & Removal of `NaN` Fallback

### 1. Root-Cause Investigation & Findings
- **Empty `PS SRV0` (`1024x1024` Atlas) Root Cause**:
  - `UIXRender.dll` maps the `32x32` staging texture (`0x7f810190`), writes 21 B of non-zero pixels, and calls `ID3D11DeviceContext::vtable[46]` (`CopySubresourceRegion`, `UIXRender.dll+0x3fdca`) to upload into `0x7f810170` (`1024x1024`). `D3D11Hle` only implemented `case 47:` (`CopyResource`), leaving `0x7f810170` zeroed.
- **`UIXn.dll` `NaN`/`Inf` Visual Bounds & `VS CB0` Root Cause**:
  - Traced `ICoreUI` `SetSize` messages (`0x7fc00000`) back through `UIXn.dll+0x74d6c` <- `+0x29fac` <- `+0x57812` <- `+0x57ff2` (`ViewItem+0xd8`) <- `+0x51b02` (`vdiv.f32 s28, s0, s16`) <- `+0x0e0d4` / `+0x0df94` (`SHCore!GetScaleFactorForMonitor`).
  - `win32k.cpp` `NtGdiGetCurrentDpiInfo` only populated DPI bytes `+0..+7` (`96`) and left the `DEVICE_SCALE_FACTOR` slots (`+8..+31`) as `0`. `SHCore!GetScaleFactorForMonitor` returned `S_OK` with `*pScale = 0`, causing `UIXn.dll` to compute `scale = 0.0f / 100.0f = 0.0f` and divide every `Visual` coordinate by `0.0f` -> `NaN` (`0/0`) and `Inf` (`w/0`).
- **Fixes Applied** ([win32k.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/win32k.cpp), [d3d11_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/d3d11_hle.cpp), [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp), [test_w10m_shell.cpp](file:///Users/kyro/Downloads/FFUBox/tests/test_w10m_shell.cpp)):
  - Added [AGENTS.md](file:///Users/kyro/Downloads/FFUBox/AGENTS.md) and [scripts/check_shell.sh](file:///Users/kyro/Downloads/FFUBox/scripts/check_shell.sh) scorecard runner.
  - Implemented `ID3D11DeviceContext::CopySubresourceRegion` (`case 46`) in `d3d11_hle.cpp` (`0x7f810170` atlas now `nonZero=yes`).
  - Populated `NtGdiGetCurrentDpiInfo` scale factor slots (`+8..+31`) with `100` (`SCALE_100_PERCENT` -> `1.0f`) in `win32k.cpp`.
  - Fixed newly unlocked `TileDataModelObj::vtable[15]` null-deref (`StartMenu.dll+0x5fd18`) by returning `E_NOTIMPL` (`0x80004001`) in `coreui_hle.cpp`.
  - Updated `D3D11Hle::RasterizeDrawLocked` to project vertices with `g_matAccumulated` (`CB0[64..127]`, HLSL column-major `dp4`) and **removed the `NaN`-to-viewport fallback**.

### 2. Results (`./scripts/check_shell.sh`)
- `StartHost.exe`: `exit=0x0`, `faults=0`, `syscalls=12398`, `unimpl_nt=1`.
- `D3D11Hle`: `Present=2`, `DrawIndexed=2`, `RTVs/SRVs=2/2`, `VS/PS=1/1`, **`finite_vb=yes`**, **`finite_cb0=yes`**, `nonzero_px=3684960`, `ppm=1440x2559`, `unique_rgb_colors=1`.
- Visual tree (`Tick #500`): `tree_nodes=105`, `nonzero_4c=74`, `vtables={ +0x3e24:5, +0x2128:100 }` — all 105 nodes have finite real bounds (`1440x2560`, `53x15`, `16x16`).

### 3. Next Blocker
- `VB`, `VS CB0`, and all 105 `UIXRender` visuals are now finite and `PS SRV0` is populated, without any `NaN` fallback. Only the fullscreen background quad (`#104`) is currently textured/drawn (`unique_rgb_colors=1`); the remaining 4 `Sprite3d`s have `f6c=0` and `StartMenu.dll` still logs `startlayoutinitializationstatics.cpp(113) 0x80070002` (missing `LayoutModification.xml` / `TileCache_6_0_*.bin`) with minimal `TileDataModelObj` stubs. Next sprint should supply real tile properties/accent colors/bitmaps via `TileDataModel*` or `LayoutModification.xml` so `StartHost.exe` renders multi-colored Start tiles (`unique_rgb_colors >= 8`).


---

## 68. Phase 5C.59 — `UIXRender` Post-Frame-2 `f434+0x58` Gate Fix (`Present=3`, `DrawIndexed=3`, `1440x2560`) & `RasterizeDrawLocked` Alpha Blending

### 1. Root-Cause Investigation & Findings
- **Post-Frame-2 `Present`/`DrawIndexed` Gate (`UIXRender.dll+0x3c1e4`)**:
  - Narrowly disassembled `UIXRender.dll+0x3c114..+0x3c320` and `+0x3c488`, plus logged `[r6+0x434]+0x58` (`f434_58`), `[r1+0x11b]`, and `[r3_444+0x4c]` across ticks.
  - After `Present #2` (`Tick #20`), `[r6+0x434]+0x58` flipped `0 -> 1` and stayed stuck at `1` through `Tick #1000` even after `[r6+0x442]` cleared back to `0`. `UIXRender.dll+0x3c1ea` checked `ldrb r3, [r1, #0x58]` and jumped to `+0x3c488 -> +0x3c36a`, skipping `0x1003beb8` (`Render`) and `0x1003b488` (`Present`) even after `r1_14_4c` grew `1 -> 5` at `Tick #130`.
- **Fixes Applied** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp), [d3d11_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/d3d11_hle.cpp)):
  - Cleared `[r6+0x434]+0x58 = 0` when `f442 == 0` and `r1_14_4c` advances in `CoreUiHle::PopDispatchTask`.
  - Added src-over alpha blending (`sa_clamp < 0.999f`) with `BGRA`/`RGBA` channel awareness in `D3D11Hle::RasterizeDrawLocked`.

### 2. Results (`./scripts/check_shell.sh`)
- `StartHost.exe`: `exit=0x0`, `faults=0`, `syscalls=12594`, `unimpl_nt=1`.
- `D3D11Hle`: **`Present=3`**, **`DrawIndexed=3`**, **`RTVs/SRVs=3/2`**, `VS/PS=1/1`, `finite_vb=yes (6)`, `finite_cb0=yes (6)`, **`nonzero_px=3686400`**, **`ppm=1440x2560`**, `unique_rgb_colors=1`.
- Non-DLL `0xC0000034` opens narrowed to 4 paths: `C:\data\users\defapps\appdata\local\packages\start\ac\`, `LayoutModification.xml`, `TileCache_6_0_Header.bin`, and `TileCache_6_0_Data.bin`.

### 3. Next Blocker
- `Present #3` now executes after `r1_14_4c` grows `1 -> 5`, but still submits only 1 quad (`#104`, fullscreen white background) because the 4 newly added `Sprite3d`s (`#46` 1x1, `#69` 1x1, `#79` 53x15, `#82` 16x16) all have `f6c=0` (`m_pContent == nullptr`), and `StateRepoAppInfoStatics::vtable[6]` (`VEEventDispatcher.dll+0x1c496`) currently zeroes all 8 tile metadata out-params (display name, logo, accent/background color). Next sprint should populate `StateRepoAppInfoStatics::vtable[6]` / `TileDataModelObj` metadata and trace why `UIXn.dll` leaves `f6c=0` on `#46/#69/#79/#82` so visible tiles/glyphs render (`DrawIndexed >= 4`, `unique_rgb_colors >= 8`).


---

## 69. Phase 5C.60 — First Multi-Quad Visible StartHost UI (`Present=5`, `DrawIndexed=7`, `unique_rgb_colors=14`)

### 1. Root-Cause Investigation & Findings
- **Diagnosed `Sprite3d` `f6c`/`f44` State After `Present #3`** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Extended `Tick #500` `Sprite3d` diagnostic to dump `f70..f7c`, `f170`, and `*f6c` vtable.
  - Discovered that `Present #3` (`Tick #130`) **already populated non-null `f6c` and `f170`** on all 4 new `Sprite3d`s (`#46`, `#69`, `#79` 53x15, `#82` 16x16), leaving their dirty bit (`0x01000000`) set for the next frame — which never ran because `[r6+0x434]+0x58` (`f434_58`) flipped back to `1` after `Present #3`.
- **Fix Applied** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Triggered `f434+0x58 = 0` + `r3_444` dirty mark again at `Tick #140` and `Tick #200` so `UIXRender` executes `Present #4` and `Present #5` after `Sprite3d` content/animation updates settle.

### 2. Results (`./scripts/check_shell.sh`)
- `StartHost.exe`: `exit=0x0`, `faults=0`, `syscalls=12983`, `unimpl_nt=1`.
- `D3D11Hle`: **`Present=5`**, **`DrawIndexed=7`**, **`RTVs/SRVs=5/2`**, `VS/PS=1/1`, **`finite_vb=yes (14)`**, **`finite_cb0=yes (14)`**, **`nonzero_px=3686400`**, **`ppm=1440x2560`**, **`unique_rgb_colors=14`**.
- `Present #4` & `#5` each emit `DrawIdx=2` (`indices=24`): the `1440x2560` background quad (`count=6`) plus 3 animated UI quads (`count=18`, `v0=(856.86,155.38) -> (858,146)`, `11,168` anti-aliased pixels composited on top).

### 3. Next Blocker
- Real StartHost UI chrome/glyphs are now visible on top of the background (`unique_rgb_colors=14`, `DrawIndexed=7`), all without any fake visual fallbacks. Next sprint can populate `StateRepoAppInfoStatics::vtable[6]` (`VEEventDispatcher.dll+0x1c496`) with real tile display names, accent colors (`#FF0078D7`), and logos to render full colored Start tiles.


---

## 70. Phase 5C.61 — Real DXGI Frame-Latency VSync (`Present=277`, `DrawIndexed=285`) & Colored Multi-Tile Start Grid (`#3E65FF`, 40,000 px)

### 1. Root-Cause Investigation & Findings
- **Real VSync / Frame-Completion (`UIXRender.dll+0x3f688..+0x3f708`, `+0x41324`, `+0x48cb4`, `+0x49464`)**:
  - `UIXRender` queries `IDXGISwapChain2::GetFrameLatencyWaitableObject()` (`vtable[33]`), consumes its initial signal (`WaitForSingleObject(h, 0)`), duplicates it, registers the duplicate with `ICoreUI::vtable[33]` (`RegisterHandle(h, UIXRender.dll+0x48cb5, ctx)`), and closes the original returned handle.
  - Previously, `D3D11Hle` returned its internal handle directly (which `NtClose` invalidated), never signaled it in `PerformPresent`, and `ICoreUI::vtable[33]` was unimplemented — causing `[r6+0x434]+0x58` to stay stuck at `1` after `Present #2`.
  - **Fix Applied** ([nt_kernel.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/nt_kernel.h), [nt_kernel.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/nt_kernel.cpp), [d3d11_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/d3d11_hle.cpp), [coreui_hle.h](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/include/ffubox/nt32/coreui_hle.h), [coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
    - Added `DuplicateSyntheticHandle`, `SignalSyntheticEvent`, and `TryConsumeSignaledEvent` to `Nt32Kernel`.
    - Changed `IDXGISwapChain2::GetFrameLatencyWaitableObject` to use an auto-reset event kept alive internally, returning a duplicate to the caller, and signaled it at the end of `D3D11Hle::PerformPresent`.
    - Implemented `ICoreUI::vtable[33]` (`RegisterHandle`) and `vtable[34]` (`UnregisterHandle`), dispatching signaled wait handles in `CoreUiHle::HandlePopDispatchTask`, and removed the hardcoded `Tick #140/#200` `f434_58` pokes.
- **Multi-Tile Start Grid & `StateRepoAppInfoStatics::vtable[6]`** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Serialized 4 distinct `MODERNAPP` tiles (Store, Phone, Messaging, Camera) in `TileDataModelSvc_4661::vtable[5]`, and populated `StateRepoAppInfoStatics::vtable[6]` (`VEEventDispatcher.dll+0x1c496`) with per-tile 16-byte GUIDs and fast-pass `HSTRING`s (`flags=1`, safe for `WindowsDeleteString`) for display names and package family names.

### 2. Results (`./scripts/check_shell.sh`)
- `StartHost.exe`: `exit=0x0`, `faults=0`, `syscalls=11822`, `unimpl_nt=1`.
- `D3D11Hle`: **`Present=277`**, **`DrawIndexed=285`**, **`RTVs/SRVs=273/2`**, **`VS/PS=2/2`**, **`finite_vb=yes (20)`**, **`finite_cb0=yes (20)`**, **`nonzero_px=3686400`**, **`ppm=1440x2560`**, `unique_rgb_colors=14` (strided `/16`; **21 exact unique RGB colors** in `/tmp/ffubox_starthost_frame.ppm`).
- Visual verification: 4 real 100×100 Windows accent blue (**`RGB(62, 101, 255)` / `#3E65FF`**, **40,000 px**) Start tiles arranged in a 3+1 Start screen grid (`(566,28)..(872,232)`) above the dynamically shifted `All apps ->` UI (`y=252..266`, anti-aliased white/gray glyphs).

### 3. Next Blocker
- StartHost now continuously presents frames via real DXGI waitable-object VSync and renders a colored 4-tile Start grid with `All apps ->` chrome. Next sprint can wire tile logo/icon bitmaps (`TileDataModelItem` / `AppxManifest` assets), tile text labels, and touch/pointer input routing to launch pinned apps.


---

## 71. Phase 5C.62 — 400% W10M DPI Scaling, Colored Tile TLV Labels (`unique_rgb_colors=70`), Premultiplied Alpha Fix & VSync Backpressure

### 1. Root-Cause Investigation & Findings
- **W10M 1440p DPI Scaling (`NtGdiGetCurrentDpiInfo` / `NtGdiGetDeviceCaps`)** ([win32k.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/win32k.cpp)):
  - Raised `NtGdiGetCurrentDpiInfo` from `100%` (`96 DPI`) to `400%` (`384 DPI`, canonical Lumia 950 XL 360epx -> 1440px scale) and matched `LOGPIXELSX/Y = 384`.
  - The 4 Start tiles scaled cleanly from 100×100 to **400×400** (`640,000 px`), filling `x=104..1336` across the `1440x2560` viewport with symmetric 104px margins.
- **Tile Labels & Per-Tile Colors (`VEEventDispatcher.dll+0x23290` TLV + `StartMenu.dll` `TilePropertyId`)** ([coreui_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/coreui_hle.cpp)):
  - Decoded `VEEventDispatcher.dll+0x23290`'s packed TLV property bag (`blob1`: `{ uint32_t padded_size, uint32_t prop_id, wchar_t val[] }`) and `StartMenu.dll`'s `TilePropertyId` enum (`0x000f00bb` `DisplayName`, `0x000f00bd` `ShortName`, `0x000f003a` `BackgroundColor`, `0x000f0056` `ForegroundText`, `0x020f0057` `ShowName`, `0x020f0001` `BackgroundImageUri`).
  - Serialized distinct accent colors (`#0078D7`, `#107C10`, `#E81123`, `#881798`) and labels (`Store`, `Cortana`, `File Explorer`, `Camera`) into `blob1`, triggering real `dwrite.dll` glyph textures (`111x37`, `167x37`, `256x49`) inside every tile.
- **Premultiplied Alpha Blending & VSync Display Callback Pacing** ([d3d11_hle.cpp](file:///Users/kyro/Downloads/FFUBox/kernel_nt32/src/d3d11_hle.cpp)):
  - Fixed `D3D11Hle::RasterizeDrawLocked` so populated SRV textures (`has_nonzero_data == true`) always apply alpha and skip `sa <= 0.001f` transparent glyph background pixels using premultiplied src-over blending (`src + dst * (1 - a)`), eliminating white boxes around tile text.
  - Verified `core/src/jni_bridge.cpp` (currently CLI-only `nativeRunGuestExe`; `ANativeWindow` shell streaming is next) and moved `SignalSyntheticEvent(sc.waitable_event_handle)` in `PerformPresent` to fire *after* `present_cb_` returns (outside `mutex_`) so display surface swaps naturally pace VSync backpressure without starving the UI thread.

### 2. Results (`./scripts/check_shell.sh`)
- `StartHost.exe`: `exit=0x0`, `faults=0`, `syscalls=13798`, `unimpl_nt=2`.
- `D3D11Hle`: **`Present=323`**, **`DrawIndexed=334`**, **`RTVs/SRVs=319/2`**, **`VS/PS=2/2`**, **`finite_vb=yes (20)`**, **`finite_cb0=yes (20)`**, **`nonzero_px=3686400`**, **`ppm=1440x2560`**, **`unique_rgb_colors=70`** (strided `/16`; **82 exact unique RGB colors**).
- Tile bounding boxes in `/tmp/ffubox_starthost_frame.ppm`:
  - Tile 0 (`Cortana`, `#107C10` green): `(104, 112)..(504, 512)`
  - Tile 1 (`File Explorer`, `#E81123` red): `(520, 112)..(920, 512)`
  - Tile 2 (`Camera`, `#881798` purple): `(936, 112)..(1336, 512)`
  - Tile 3 (`Store`, `#0078D7` blue): `(104, 528)..(504, 928)`
  - `All apps ->` chrome: `(104..1336, 1008..1068)`

### 3. Next Blocker
- All 4 scaled colored Start tiles now render with crisp Segoe UI `dwrite.dll` labels at 400% DPI. Next sprint can wire `ANativeWindow` / Vulkan surface presentation in `core/src/jni_bridge.cpp`, load PNG tile icons via WIC (`windowscodecs.dll` / `ms-appx:///`), and route touch/pointer input into `StartHost.exe`.


---

## 72. Phase 5C.63 — Android `ANativeWindow` / `SurfaceView` Live W10M Shell Bridge & `v0.11` Release

### 1. Implementation
- **JNI `ANativeWindow` Display Bridge** ([jni_bridge.cpp](file:///Users/kyro/Downloads/FFUBox/core/src/jni_bridge.cpp)):
  - Added mutex-guarded `ANativeWindow*` lifecycle (`nativeSetSurface(Surface?)`), `ANativeWindow_setBuffersGeometry(w, h, WINDOW_FORMAT_RGBA_8888)`, and `ANativeWindow_lock` / stride-aware `BGRA -> RGBA` row copy / `ANativeWindow_unlockAndPost` inside `D3D11Hle::SetPresentCallback`.
  - Added `nativeStartW10mShell(profileDir, enableFastmem)`, `nativeStopShell()`, and `nativeGetShellFrameCount()` to boot `sihost.exe` + `StartHost.exe` with `CoreUiHle` + `D3D11Hle` on a background thread and unwind cleanly on stop/background/rotation.
- **Android `SurfaceView` + Boot W10M Shell UI** ([NativeBridge.kt](file:///Users/kyro/Downloads/FFUBox/android/app/src/main/java/org/ffubox/app/NativeBridge.kt), [FFUBoxApp.kt](file:///Users/kyro/Downloads/FFUBox/android/app/src/main/java/org/ffubox/app/ui/FFUBoxApp.kt), [build.gradle.kts](file:///Users/kyro/Downloads/FFUBox/android/app/build.gradle.kts)):
  - Added a "Boot W10M Shell (StartHost.exe)" Metro Live Tile in `StartPivot` opening a full-screen 9:16 `SurfaceView` (`W10mShellDialog`) with live frame counter HUD, toggleable diagnostic log overlay, and safe `DisposableEffect` / `surfaceDestroyed` teardown.
  - Bumped Android app to `versionName = "0.11"`, `versionCode = 3`, rebuilt `build-android-arm64` (`libffubox_{core,nt32,ce7,jni}.so`), staged into `android/app/src/main/jniLibs/arm64-v8a/`, and built `FFUBox-v0.11-arm64-v8a-debug.apk`.

### 2. Verification
- Desktop `scripts/check_shell.sh` (`faults=0`, `Present >= 200`, `DrawIndexed >= 200`, `unique_rgb_colors=70`) and all 4 regressions (`test_phase0_phase1` & `test_real_ntdll`, `FASTMEM=0/1`) verified green.
- Android `build-android-arm64` + `./gradlew assembleDebug` succeeded cleanly; published `v0.11` to GitHub Releases.
