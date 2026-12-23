# tailcat-remote

Native remote desktop host that streams a macOS, Windows, or Omarchy / Arch Linux desktop to any standard browser over a peer-to-peer WebRTC transport, with a built-in Tailcat tunnel on Windows.

## Repository layout

```text
tailcat/    Tailcat connection module: `tailcat serve` lifecycle, key lookup, local DERP map rewrite and DERP/STUN proxy
tailrtc/    Pure C11 WebRTC host engine (ICE/STUN, DTLS/SRTP, RTP/RTCP, SCTP DataChannel, NACK/RTX, TWCC/GCC)
shared/     Shared C/C++ helpers (JSON, MiniQr, TailOpus, transfer pacer)
web/        Browser viewer: session, input, clipboard, panel UI, i18n
windows/    Windows host, Win32 panel, installer, CLI
macos/      macOS host app (Swift) and tests
linux/      Omarchy / Arch Linux host (Wayland, PipeWire, VA-API/NVENC)
tests/      End-to-end, Windows, Linux, and macOS test harnesses
docs/       Development, packaging, and localization docs
```

## Tailcat networking

The Windows host can tunnel itself through a local [Tailcat](tailcat/README.md) instance instead of connecting to a remote DERP server directly:

- The host serves a local DERP map at `http://127.0.0.1:17581/derpmap.json` that rewrites DERP nodes to itself, proxies `/derp` and WebSocket traffic to the upstream DERP node, and exposes STUN servers discovered from the DERP map.
- `tailcat serve --key <key> --derpmap-url http://127.0.0.1:17581/derpmap.json <localPort>` is launched with the host, with `TS_DEBUG_USE_DERP_HTTP=1` so it talks to the local proxy in plain HTTP.
- Keys are auto-generated with `tailcat genkey --key=<name>` when missing. `tailcat.executable` is discovered via `TAILCAT_PATH`, `PATH`, then standard install locations (WinGet, Scoop, Chocolatey, `%ProgramFiles%\Tailcat`).
- The DERP map URL is refreshed with a cache-busting query suffix on every start, and `Runner::tick()` restarts `tailcat serve` after 60 seconds without an active proxy tunnel.
- The host exposes the tunnel status and address in `/api/status` and `tailremote status`, including the viewer command `tailcat forward <address> <localPort>`.

### Configuration (Windows `settings.json`)

```json
{
  "tailcat": {
    "enabled": true,
    "localPort": 17581,
    "executable": "",
    "derpMapUrl": "",
    "key": "tailremote",
    "allow": []
  }
}
```

- `enabled`: start `tailcat serve` with the host.
- `localPort`: localhost tunnel port (1024–65535, default `17581`).
- `executable`: explicit path to `tailcat.exe`; empty disables the override and uses discovery.
- `derpMapUrl`: optional upstream DERP map URL; empty uses the default reported by the installed `tailcat` executable.
- `key`: `--key` value for the server; empty defaults to `tailremote`.
- `allow`: client public keys passed as comma-separated `--allow=...`; empty allows all clients. Generate client keys with `tailcat genkey --client`.

On the viewer machine, run `tailcat forward <address> <localPort>` and open `http://127.0.0.1:<localPort>` in a browser. See [windows/README.md](windows/README.md) for full host settings and CLI details.

## Build from source

macOS (Swift 5.10+ / Xcode Command Line Tools):

```sh
./macos/install.sh
open ~/Applications/TailRemote.app
```

Windows (CMake 3.24+ / Visual Studio 2022 Build Tools):

```powershell
.\windows\build.ps1 -Architecture x64
```

Omarchy / Arch Linux (CMake, Ninja, Wayland, PipeWire):

```sh
./tailrtc/scripts/build_mbedtls_min.sh
cmake -S linux -B linux/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build linux/build
```

See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for packaging, notarization, benchmark, and end-to-end test instructions.

## License

AGPL-3.0. See [LICENSE](LICENSE) and [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
