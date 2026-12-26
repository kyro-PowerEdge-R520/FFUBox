# W10M `10.0.10586` (RM-1085) Shell & Start Stack Map

Verified directly against `profiles/rm1085_10586/rootfs/` and the `SOFTWARE` registry hive (`Windows/System32/config/SOFTWARE`).

## 1. Rootfs Layout

- Only `Windows/System32/` is present in the extracted profile (`2,334` entries).
- **Absent from this build/extract**:
  - `Windows/SystemApps/` (no `ShellExperienceHost.exe`)
  - `ShellAppRuntime.exe`
  - `minshell.exe`
  - `win32u.dll` — Windows 10 Mobile `10586` (TH2) predates the `win32u.dll` split introduced in RS1 (`14393`). `win32k` `SVC #1` stubs live directly inside `MinUser.dll`, `GDI32.dll`, and `dcomp.dll`.

### Why `minshell.exe` & `Windows/SystemApps/` Were Not Extracted
- The full retail Lumia 950 XL firmware is still on disk at:
  `test_roms/RM1085_1078.0053.10586.13169.12742.034EE8_retail_prod_signed.ffu`
- In `tools/ffubox-prep/src/main.cpp`, `MinimalMainOsFilter` / `MinimalWithExesFilter` (active under `--minimal --extract-exes`) intentionally restrict extraction to top-level `Windows/System32/*.{dll,exe,nls}` and `Windows/System32/config/*`, skipping `Windows/SystemApps/` and subdirectories.
- To extract the full shell/StartUI payload, re-run without `--minimal`:
  ```bash
  ./build-dynarmic/tools/ffubox-prep/ffubox-prep unpack \
    test_roms/RM1085_1078.0053.10586.13169.12742.034EE8_retail_prod_signed.ffu \
    profiles/rm1085_10586
  ```
  (or add a dedicated `--shell` filter in `tools/ffubox-prep/src/main.cpp` targeting `Windows/System32/` + `Windows/SystemApps/`).

## 2. Winlogon Activation Flow

From `SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon`:

| Value | Type | Data | Notes |
| :--- | :--- | :--- | :--- |
| `ShellInfrastructure` | `REG_SZ` | `sihost.exe` | **Present** (`IMAGE_SUBSYSTEM_WINDOWS_GUI = 2`) |
| `SiHostCritical` | `REG_DWORD` | `0x1` | Critical shell infrastructure host |
| `Shell` | `REG_SZ` | `minshell.exe` | Not present in rootfs |
| `ShellCritical` | `REG_DWORD` | `0x0` | Non-critical |
| `Userinit` | `REG_SZ` | `cmd.exe` | Not present in rootfs |
| `UserMgrLaunchShell` | `REG_DWORD` | `0x0` | — |

Mobile shell configuration lives under `SOFTWARE\Microsoft\Shell` with subkeys:
`ActionCenter`, `ChromeDisplayPolicy`, `CustomHoldDelays`, `Docking`, `Hover`, `Lock`, `LockAppSettings`, `LockNotifications`, `LogicalResolution`, `MO`, `NavigationBar`, `Nocontrol`, `OEM`, `OneHandedMode`, `OOBE`.

`sihost.exe` is therefore the primary launchable shell host executable in this rootfs. Embedded wide strings confirm it hosts `NavigationServer Started` and signals `SIHostShutdownEvent` while registering COM servers and `CoreUI` (`CoreUICreate` / `CoreUIFactoryCreate` / `CoreUIServerCreate`).

## 3. Key Shell, UI, and Graphics Binaries (`Windows/System32`)

| Layer | Binaries |
| :--- | :--- |
| **Shell Host & Compositor** | `sihost.exe`, `dwm.exe`, `dwmcore.dll`, `dwmmobile.dll`, `dwminit.dll` |
| **Shell & Start UI** | `ShellRuntime.dll`, `ShellChrome.dll`, `ShellChromeAPI.dll`, `ShellControls.dll`, `PhoneShellUI.dll`, `startmenu.dll`, `SharedStartModel.dll`, `Windows.Shell.ServiceHostBuilder.dll`, `startuiwinrthelpers.dll` |
| **Messaging / XAML** | `CoreMessaging.dll`, `CoreUIComponents.dll`, `Windows.UI.Xaml.dll`, `Windows.UI.Xaml.Phone.dll`, `xamlpalwp.dll` |
| **Graphics / Composition** | `dcomp.dll`, `dcompm.dll`, `dcomps.dll`, `d3d11.dll`, `dxgi.dll`, `D3DCompiler_47.dll` |
| **User / GDI / COM** | `combase.dll`, `MinUser.dll`, `USER32.dll`, `GDI32.dll` |

## 4. `SVC #1` Syscall Stub Locations (`win32k` `SSN >= 0x1000`)

Count of Thumb-2 `SVC #1; BX LR` (`01 DF 70 47`) stubs detected in raw PE bytes:

| Module | `SVC #1; BX LR` Count | Notes |
| :--- | ---: | :--- |
| `ntdll.dll` | 444 | Executive NT syscalls (`SSN < 0x1000`) |
| `MinUser.dll` | 340 | Mobile `ntuser` / `win32k` stubs |
| `GDI32.dll` | 340 | `win32k` GDI stubs |
| `dcomp.dll` | 340 | `win32k` DirectComposition stubs |
| `USER32.dll` | 0 | Thin forwarder/wrapper over `ext-ms-win-rtcore-ntuser-*` |
| `dcompm.dll`, `dcomps.dll`, `dxgi.dll`, `d3d11.dll` | 0 | User-mode / D3DKMT (`api-ms-win-dx-d3dkmt-*`) |

## 5. Top-Level PE Import Tree of `sihost.exe`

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

## 6. Key Downstream Imports of Shell & Graphics DLLs

| Module | Total Imports | Notable Subsystem Imports |
| :--- | ---: | :--- |
| `CoreMessaging.dll` | 32 | `RPCRT4.dll`, `ntdll.dll`, `api-ms-win-core-localization-obsolete-l1-3-0.dll` |
| `CoreUIComponents.dll` | 47 | `CoreMessaging.dll`, `ntdll.dll`, `api-ms-win-core-winrt-*`, `api-ms-win-ntuser-sysparams-l1-1-0.dll`, `api-ms-win-shcore-thread-l1-1-0.dll` |
| `ShellChrome.dll` | 92 | `CoreMessaging.dll`, `CoreUIComponents.dll`, `ShellChromeAPI.dll`, `mobileshellcomponents.DLL`, `USER32.dll`, `SHCORE.dll`, `OLEAUT32.dll`, `RPCRT4.dll`, `ntdll.dll`, `api-ms-win-rtcore-ntuser-{window,synch}-l1-1-0.dll` |
| `startmenu.dll` | 64 | `combase.dll`, `CoreMessaging.dll`, `ShellChromeAPI.dll`, `MrmCoreR.dll`, `SHCORE.dll`, `OLEAUT32.dll`, `ntdll.dll`, `api-ms-win-rtcore-ntuser-{window,synch}-l1-1-0.dll`, `api-ms-win-ntuser-sysparams-l1-1-0.dll`, `ext-ms-win-rtcore-ntuser-dc-access-l1-1-0.dll` |
| `PhoneShellUI.dll` | 33 | `ShellChrome.dll`, `ShellChromeAPI.dll`, `OLEAUT32.dll`, `ntdll.dll`, `api-ms-win-core-winrt-*` |
| `SharedStartModel.dll` | 40 | `CoreMessaging.dll`, `SHCORE.dll`, `SHLWAPI.dll`, `MrmCoreR.dll`, `OLEAUT32.dll`, `ntdll.dll`, `api-ms-win-core-winrt-*` |
| `Windows.UI.Xaml.dll` | 53 | `combase.dll`, `CoreMessaging.dll`, `RPCRT4.dll`, `ntdll.dll`, `api-ms-win-rtcore-ntuser-{synch,window,wmpointer}-l1-1-0.dll`, `api-ms-win-dx-d3dkmt-l1-1-{0,1}.dll` |
| `dcomp.dll` | 28 | `api-ms-win-rtcore-ntuser-private-l1-1-0.dll`, `api-ms-win-core-winrt-*`, `ntdll.dll` |
| `d3d11.dll` | 31 | `dxgi.dll`, `api-ms-win-dx-d3dkmt-l1-1-{0,1}.dll`, `ntdll.dll` |
| `dxgi.dll` | 29 | `api-ms-win-dx-d3dkmt-l1-1-{0,1}.dll`, `ntdll.dll` |
| `MinUser.dll` | 28 | `GDI32.dll`, `ntdll.dll`, `ext-ms-win-rtcore-ntuser-dc-access-l1-1-0.dll`, `ext-ms-win-rtcore-ntuser-window-ext-l1-1-0.dll` |
| `USER32.dll` | 6 | `ext-ms-win-rtcore-ntuser-{dc-access,sysparams}-l1-1-0.dll`, `ext-ms-win-ntuser-rectangle-ext-l1-1-0.dll`, `api-ms-win-rtcore-ntuser-clipboard-l1-1-0.dll` |
