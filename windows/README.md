# Windows host

Install via the single-file `TailRemote-windows-x64-setup.exe` installer (or extract the portable `.zip` and run `TailRemote.exe` in the signed-in desktop session). Install Tailscale, connect it to the tailnet and enable HTTPS (or switch to LAN / VPN mode). The native Win32 panel uses the Windows system libraries. The tray menu opens the panel or quits the host. Use the HTTPS address shown in the panel on another tailnet device.

## Command-line build

Use PowerShell, CMake 3.24+, Visual Studio 2022 C++ Build Tools with the target architecture and a recent Windows 10/11 SDK. The IDE is optional. The build script verifies downloaded SDKs and headers and writes intermediate files under `.build`.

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

```json
{
  "directNetwork": { "enabled": true, "port": 7444, "token": "..." },
  "allowLocal": true,
  "clientLogs": false,
  "tailcat": {
    "enabled": true,
    "localPort": 17581,
    "executable": "",
    "derpMapUrl": "https://example.com/derpmap.json",
    "key": "tailremote",
    "allow": []
  }
}
```

- `directNetwork`: existing Direct Network state (`enabled`, `port`, `token`).
  `enabled` also drives the `networkMode` field in `/api/status`.
- `allowLocal`: allow `/api/offer` from the host itself (default `true`). Set to
  `false` to block local self-viewing; the `--allow-local` flag forces it on.
- `clientLogs`: allow viewers to append diagnostics to `logs/client.log` via
  `POST /api/client-log` (default `false`).
- `tailcat.enabled`: start `tailcat serve` with the host and report the tunnel
  address in `tailremote status` / `/api/status`.
- `tailcat.localPort`: localhost tunnel port (1024–65535, default `17581`), shown
  as a read-only `:port` pill in the Tailcat section of the panel. The host serves
  a local DERP map at `/derpmap.json` that rewrites DERP nodes to
  `127.0.0.1:17581/derp`, proxies `/derp` to the real DERP server from the
  configured `derpMapUrl`, and runs
  `tailcat serve --key <key> --derpmap-url http://127.0.0.1:17581/derpmap.json <localPort>`.
- `tailcat.executable`: path to `tailcat.exe`; when empty, TailRemote searches
  `TAILCAT_PATH`, then `PATH` (resolving Scoop/Chocolatey shims to the real
  `tailcat.exe`), then the default install locations (WinGet, Scoop, Chocolatey,
  `%ProgramFiles%\Tailcat`). Relative paths are resolved against the directory
  containing `settings.json`.
- `tailcat.derpMapUrl`: optional upstream DERP map URL. When empty, the host
  uses the default reported by the installed `tailcat` executable. The host
  reloads this config when regenerating the key or restarting Tailcat.
- `tailcat.key`: `--key` value for the server; empty defaults to `tailremote`.
  The host checks for the saved key before starting tailcat and runs
  `tailcat genkey --key=<name>` when it is missing.
- `tailcat.allow`: array of client public keys passed as comma-separated
  `--allow=...` to `tailcat serve`; empty means all clients allowed. Client keys
  can be generated with `tailcat genkey --client`.

On the viewer machine run `tailcat forward <address> <localPort>` and open
`http://127.0.0.1:<localPort>`. To have Tailcat open the viewer automatically, run
`tailcat forward --open-browser <address> 0:<localPort>` (a free local port is
chosen and the default browser opens the forwarded viewer; `tailcat browse
<address>` is the port-80 shorthand and does not reach `localPort`). The
`tailremote status` command prints the tunnel address and the matching forward
command.

To view the host from any browser without installing Tailcat, open
`https://tc.ttysvc.cc/?tc=<address>:<localPort>` ([tailcat-browser](https://tc.ttysvc.cc/),
[source](https://github.com/lichon/tailcat-browser)).
Include the tailcat port explicitly (the same `tailcat.localPort`, default
`17581`; tailcat-browser defaults to `8080`). The path is DERP-only because
browsers cannot use UDP, so WebRTC media is unavailable and TailRemote's
WebSocket fallback carries H.264 video plus `/control` input through the
tailcat-browser tunnel.

## Tests

Pass `-UnitTests` (or `-Tests`) when building to compile the Windows CTest unit test suite, then run `ctest` from the build directory:

```powershell
.\windows\build.ps1 -Architecture x64 -UnitTests
ctest --test-dir ".build" -C Release --output-on-failure
```

Pass `-HttpTests` to build `tailremote-http-test.exe` for the raw TCP HTTP contract suite in `tests/windows/test_http_contract.py`.

To run the native Win32 panel UI smoke test in an interactive Windows session, run `tests/gui/windows_ui_smoke.ps1`.
