# tailcat-remote

Native remote desktop host that streams a macOS, Windows, or Omarchy / Arch Linux desktop to any standard browser over a peer-to-peer WebRTC transport, with a WebSocket fallback transport on Windows and a built-in Tailcat tunnel.

## Repository layout

```text
tailcat/    Tailcat connection module: `tailcat serve` lifecycle, key lookup, local DERP map rewrite and DERP/STUN proxy
tailrtc/    Pure C11 WebRTC host engine (ICE/STUN, DTLS/SRTP, RTP/RTCP, SCTP DataChannel, NACK/RTX, TWCC/GCC)
shared/     Shared C/C++ helpers (JSON, MiniQr, TailOpus, transfer pacer)
web/        Browser viewer: session, input, clipboard, panel UI, i18n, WebSocket fallback transport
windows/    Windows host, Win32 panel, installer, CLI
macos/      macOS host app (Swift) and tests
linux/      Omarchy / Arch Linux host (Wayland, PipeWire, VA-API/NVENC)
tests/      End-to-end, Windows, Linux, and macOS test harnesses
docs/       Development, packaging, and localization docs
```

## WebSocket fallback transport (Windows)

When the browser cannot establish a WebRTC session (ICE failure, 15 s connect timeout, or no `RTCPeerConnection`), the viewer falls back to a same-origin WebSocket session and stays on it across reconnects. The WebSocket fallback is enabled only for `localhost` / `127.0.0.1` requests (for example through `tailcat forward` or tailcat-browser); the host rejects `/ws/session` and `/control` from other hosts. `?transport=ws` forces the fallback. The host encodes H.264 Constrained Baseline at up to 1920×1080 Level 4.2; the browser decodes with WebCodecs `VideoDecoder` and renders into the existing `<video>` element via a canvas stream. Audio is disabled in this mode.

- `GET /ws/session` — video and stream control. The first text message is `ws-offer` (`displayID`, `fps`, `maxBitrateMbps`, `showCursor`, `codec`); the host replies `ws-ready` (`sessionID`, `width`, `height`, `fps`, `targetBitrate`).
- Video frames are binary messages with a 13-byte header: `[flags u8][seq u32 LE][ts u64 LE][Annex-B payload]`. Bit 0 of `flags` marks a keyframe; `seq` starts at 1 and increases per frame.
- **ACK flow control**: the viewer sends `{"type":"ws-ack","seq":<seq>,"waitUs":<viewer wait>}` after decoding/drawing or deliberately dropping each frame. The host keeps at most 3 s of frames at the configured fps (2–360 frames) and 8 MiB in flight, pauses sending and waits for a keyframe when the window is backed up, adapts the target bitrate from ACK timing, and closes the stream after 3 s without ACK progress.
- `GET /control` — dedicated control/input WebSocket. Send `{"type":"control-offer","sessionID":"…"}` to attach to a live `/ws/session`, or `{"type":"control-offer","displayID":"…"}` for a standalone control-only session; the host replies `control-ready`. It carries the same input and control payloads as `/ws/session`. Host control messages prefer the attached `/control` socket and fall back to `/ws/session`.
- The viewer opens `/control` after `ws-ready` and routes input through it, falling back transparently to the stream socket if it closes.
- `request-keyframe`, `sas`, and `ws-ack` messages are handled on the host; `ws-error` reports handshake or session errors (`code: "auth-required"` for authentication).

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

On the viewer machine, run `tailcat forward <address> <localPort>` and open `http://127.0.0.1:<localPort>` in a browser. Tailcat can also open the browser for you: run `tailcat forward --open-browser <address> 0:<localPort>`, which picks a free local port and launches the default browser at the forwarded TailRemote viewer. `tailcat browse <address>` is the port-80 shorthand of the same command (it forwards `0:80`), so use the `forward --open-browser` form for TailRemote's `localPort` (default `17581`). The `tailremote status` command prints the tunnel address and the matching forward command. See [windows/README.md](windows/README.md) for full host settings and CLI details.

### Access from any browser with tailcat-browser

You can also open the host without installing Tailcat on the viewer machine by using [tailcat-browser](https://tc.ttysvc.cc/) ([source](https://github.com/lichon/tailcat-browser)), a browser-in-the-browser that speaks tailcat over WebSocket/DERP:

```text
https://tc.ttysvc.cc/?tc=<address>:<localPort>
```

Use the tunnel address reported by `tailremote status` and the host's `tailcat.localPort` (default `17581`; include the port explicitly because tailcat-browser defaults to `8080`). Browsers cannot use UDP, so this path is DERP-only and WebRTC media is unavailable; TailRemote's WebSocket fallback carries the session automatically (H.264 video via WebCodecs plus the `/control` socket). tailcat-browser tunnels the viewer's HTTP and WebSocket requests through the tailcat endpoint, so `/ws/session` and `/control` work through the embedded browser.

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
