# vdisplay-idd

A lightweight, dynamic Windows 10/11 Indirect Display Driver (`UMDF2` + `IddCx 1.4`) and standalone command-line controller (`iddctl`) supporting both `x64` and `ARM64`.

## Highlights

- **Zero idle monitors**: Starts with `0` monitors plugged in when installed; virtual displays only exist when explicitly requested.
- **Arbitrary portrait & landscape resolutions**: Supports EDID-less custom modes from `320` to `3840` pixels wide/tall at `30..=120 Hz` via `DeviceIoControl`, using in-place `IddCxMonitorUpdateModes` with automatic clean replug fallback.
- **Crash-safe handle-scoped auto-unplug**: By default, display ownership binds to the caller's file handle (`EvtFileCleanup`), automatically unplugging the virtual monitor if the controlling application exits or crashes. Passing `VDISPLAY_IDD_FLAG_PERSIST` keeps the monitor active across CLI invocations.
- **Standalone CLI (`iddctl.exe`)**: Install, uninstall, query status, set persistent resolutions, hold handle-scoped sessions, or unplug cleanly from the command line without external tools.

## Quick Start

Download `vdisplay-idd-vX.Y.Z-windows-x64.zip` (or `windows-arm64.zip`) from the [GitHub Releases](https://github.com/yahaa/vdisplay-idd/releases) page and extract it to a folder.

> **Note on Driver Signing**: Until SignPath Foundation code signing is active on official releases, unsigned CI builds require Windows test-signing (`bcdedit /set testsigning on` + local `-TestSign` build) to load in Windows.

Run from an elevated terminal (`cmd` or PowerShell) to install the adapter once:

```powershell
.\iddctl.exe install
```

Control the virtual display (no elevation required for interactive users once installed):

```powershell
# Inspect current adapter & display status
.\iddctl.exe status

# Plug in a persistent 1920x1080 @ 60Hz virtual display
.\iddctl.exe set 1920 1080 60

# Switch to a portrait resolution (or pass --replug to force departure + arrival)
.\iddctl.exe set 1080 1920 60

# Unplug the virtual display
.\iddctl.exe unplug

# Hold a virtual display active only while iddctl runs (Ctrl+C auto-unplugs)
.\iddctl.exe hold 1280 720 60
```

Remove the root-enumerated adapter instance (run as Administrator):

```powershell
.\iddctl.exe uninstall
```

## Architecture & IOCTL Protocol

- `driver/VDisplayIddIoctl.h`: Shared C/C++ interface defining `GUID_DEVINTERFACE_VDISPLAY_IDD` (`{9c41f7b2-3e84-4d29-a61f-5b82e094c3d7}`), `IOCTL_VDISPLAY_IDD_PING`, `IOCTL_VDISPLAY_IDD_SET_MODE`, `IOCTL_VDISPLAY_IDD_UNPLUG`, `VDISPLAY_IDD_MODE_REQ`, and `VDISPLAY_IDD_STATUS`.
- `driver/Driver.h`, `driver/Driver.cpp`: Self-contained UMDF2 + `IddCx 1.4` indirect display driver with hardware D3D11 + WARP fallback swapchain processing.
- `driver/VDisplayIdd.inf`, `driver/VDisplayIdd.rc`: Per-architecture driver manifest (`NTamd64` / `NTARM64`) and PE version resource.
- `driver/build.ps1`: Reproducible MSVC + WDK build script generating `VDisplayIdd.dll`, `VDisplayIdd.inf`, `VDisplayIdd.cat`, and `iddctl.exe` for `x64` or `arm64`.
- `ctl/main.cpp`, `ctl/iddctl.rc`: Standalone CLI installer and IOCTL controller.

Applications can embed `driver/VDisplayIddIoctl.h`, enumerate `GUID_DEVINTERFACE_VDISPLAY_IDD` with `CM_Get_Device_Interface_ListW`, open the device with `CreateFileW`, and call `DeviceIoControl`:

- Omit `VDISPLAY_IDD_FLAG_PERSIST` (`flags = 0`) so the virtual monitor automatically unplugs if your process exits unexpectedly.
- Set `VDISPLAY_IDD_FLAG_PERSIST` (`0x00000002`) when you want the monitor to remain attached after closing the handle.
- Set `VDISPLAY_IDD_FLAG_FORCE_REPLUG` (`0x00000001`) to force a full `IddCxMonitorDeparture` + `IddCxMonitorArrival` cycle.

## Building from Source

Requires Visual Studio 2022/2026 Build Tools (Desktop C++ workload, plus ARM64 tools for `arm64`) and matching Windows SDK + Windows Driver Kit (WDK) 10.

```powershell
# Build x64 unsigned package into dist\vdisplay-idd-x64
pwsh -File driver\build.ps1 -Arch x64

# Build ARM64 unsigned package into dist\vdisplay-idd-arm64
pwsh -File driver\build.ps1 -Arch arm64

# Build and locally self-sign for Windows testsigning development machines
pwsh -File driver\build.ps1 -Arch x64 -TestSign
```

## Privacy Policy

`vdisplay-idd` (`VDisplayIdd.dll` and `iddctl.exe`) executes strictly locally on the Windows host inside the User-Mode Driver Framework (`WUDFHost.exe`) and local console process. It does not collect telemetry, store personal data, or initiate any network connections.

## Code Signing Policy

Free code signing on Windows provided by [SignPath.io](https://signpath.io), certificate by [SignPath Foundation](https://signpath.org).

- **Build & Provenance**: All official release packages are built reproducibly on GitHub-hosted GitHub Actions runners directly from public source commits and tags in this repository.
- **Team Roles**: Authors, Reviewers, and Release Approvers: [@yahaa](https://github.com/yahaa) (with GitHub two-factor authentication enforced).
- **Artifact Scope**: Only binaries produced by this repository (`VDisplayIdd.dll`, `VDisplayIdd.cat`, and `iddctl.exe`) are signed under this policy.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for development guidelines and issue reporting.

## License

Released under the [MIT License](LICENSE).
