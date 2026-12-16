# Windows host

Install via the single-file `TailRemote-windows-x64-setup.exe` installer (or extract the portable `.zip` and run `TailRemote.exe` in the signed-in desktop session). Install Tailscale, connect it to the tailnet and enable HTTPS (or switch to LAN / VPN mode). The native Win32 panel uses the Windows system libraries. The tray menu opens the panel or quits the host. Use the HTTPS address shown in the panel on another tailnet device.

## Command-line build

Use PowerShell, CMake 3.24+, Visual Studio 2022 C++ Build Tools with the target architecture and a recent Windows 10/11 SDK. The IDE is optional. The build script verifies downloaded SDKs and headers and writes intermediate files under LocalAppData/TailRemoteBuild.

```powershell
.\windows\build.ps1 -Architecture x64
```

No MSYS2, MinGW, or FFmpeg toolchain is required - hardware encoding uses native Windows Media Foundation directly with zero third-party DLLs, and media transport uses the in-tree C TailRTC core.

The host advertises hardware H.265 (HEVC Main Level 5.2) alongside H.264 when a low-latency hardware HEVC encoder is verified at startup, and selects the requested or preferred codec at session startup. It samples encoders available on the capture adapter, tests other adapters when the local choices miss the frame deadline, and falls back to H.264 (with software Media Foundation as last resort) when hardware HEVC is unavailable. The browser can receive WASAPI loopback audio via TailOpus (in-tree RFC 6716 CELT encoder). Encoder availability depends on the GPU driver and installed media components. Windows N editions require the appropriate media components. Desktop Duplication provides the main capture path. The optional monitor/window capture fallback uses Windows Graphics Capture interop available from Windows 10 version 1903. In Display, choose a supported physical resolution or match the viewer's pixel dimensions. Windows keeps the current DPI scaling. Restore returns to the original mode, and closing the last viewer restores temporary changes after a three-second grace period. Virtual displays are supported via 1-click guided installation of the open-source Windows Virtual Display Driver (with Cloudflare R2 mirror and SHA-256 verification).


## Optional `settings.json` fields

Windows TailRemote keeps its settings in `%ProgramData%\TailRemote\settings.json`
(fallback `%LOCALAPPDATA%\TailRemote\settings.json`; set
`TAILREMOTE_SETTINGS_PATH` to override). The same file stores Direct Network
state and the optional fields below; run `tailremote config show` /
`tailremote config path` to inspect them. Direct Network mode is controlled by
`directNetwork.enabled` in the same file.

- `allowLocal`: allow `/api/offer` from the host itself (default `true`). Set to
  `false` to block local self-viewing; the `--allow-local` flag forces it on.
- `tailcat`: when `enabled` is `true`, the host starts `tailcat serve` and exposes
  the local TailRemote API at `127.0.0.1:17581` through `tailcat serve
  17581:127.0.0.1:17581`, reporting the tunnel address in `tailremote status` /
  `/api/status`. Set `executable` if `tailcat.exe` is not on `PATH`, optionally
  `derpMapUrl` for a custom DERP map, `key` (leave empty to reuse the saved
  `default` key if present, else ephemeral; or pre-create one with `tailcat
  genkey --key=default`), and `allow`. On the viewer machine run `tailcat forward
  <address> 17581` and open `http://127.0.0.1:17581`.

## Tests

Pass `-UnitTests` (or `-Tests`) when building to compile the Windows CTest unit test suite, then run `ctest` from the build directory:

```powershell
.\windows\build.ps1 -Architecture x64 -UnitTests
ctest --test-dir "$env:LOCALAPPDATA\TailRemoteBuild\build-x64" -C Release --output-on-failure
```

Pass `-HttpTests` to build `tailremote-http-test.exe` for the raw TCP HTTP contract suite in `tests/windows/test_http_contract.py`.

To run the native Win32 panel UI smoke test in an interactive Windows session, run `tests/gui/windows_ui_smoke.ps1`.
