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

