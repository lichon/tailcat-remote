# WebSocket fallback transport for ICE failure (H264-only, no TURN)

## Decisions
- Trigger: WebRTC ICE/connection failure or 15s first-connect timeout -> WS fallback.
- No TURN server; only the existing HTTP/WS connection to the host is available.
- WS fallback carries control + video, H264-only.
- Video over WS: host reuses `VideoPipeline` Annex-B H264 encoder output; browser
  decodes with WebCodecs `VideoDecoder` (Annex-B -> AVCC) and renders via canvas
  `captureStream()` into the existing `<video id="screen">` element so zoom,
  overlay, fullscreen, and HUD code stays unchanged.
- Control/input over WS: binary input frames and JSON/string control messages are
  the same payloads as the WebRTC data channel; browser emulates `inputSender`
  channels over one WebSocket.
- Service worker is not used (cannot host WebRTC/WebCodecs).

## Plan (checkable)
- [x] Host `Session` WS mode: skip tailrtc, reuse `VideoPipeline`, expose
      `startWsStream`, `setWsSender`, `handlePeerMessage`, `sendMessage` over WS,
      WS diagnostics/expiry, peer bitrate feedback (`setPeerBitrate`).
- [x] Host WS server endpoint `GET /ws/session`: handshake via `Response::hijack`,
      RFC6455 framing (masked client frames, ping/pong/close, text/binary),
      first `ws-offer` JSON validates like `/api/offer`, registers `Active`
      session, sends `ws-ready` (+ initial target bitrate), streams H264 frames
      (9-byte envelope: flags + uint64 LE ts + Annex-B payload), routes client
      messages to `Session`, cleans up on close/DELETE/stop.
- [x] Host session routes: DELETE / control kick closes WS sessions.
- [x] Web `web/ws-transport.js`: WebSocket connection, fake input channel,
      Annex-B parsing + avcC/SPS/PPS -> `VideoDecoder`, canvas `captureStream`,
      synthetic `getStats`, frame-drop/keyframe recovery, bitrate feedback.
- [x] Web `web/session.js`: trigger WS fallback on ICE fail/connect timeout/no
      RTCPeerConnection, `preferWs` sticky, `/ws/session` flow reusing control
      handler, overlay, reconnect, display switch/stream endpoints via fake pc
      shim with synthetic stats for HUD/diagnostics.
- [x] Web `web/app.js`: disable audio toggle in WS mode.
- [x] Build: `host.lib`, `rtc.lib`, `tailremote-http-test.exe`, `sync_web` built
      clean. Full `TailRemote.exe` relinked successfully to
      `.build/Release/TailRemote.exe`.
- [x] E2E `scripts/e2e/ws_fallback.py` (<10s per case): wire protocol (ws-ready,
      H264 SPS/PPS/IDR frames, control input/keyframe/bitrate, stats/stream
      endpoints, DELETE closes WS, cleanup), browser direct WS decode, and
      simulated ICE failure -> WS fallback decode, no console/page errors.

## Verification run
- `python scripts/e2e/ws_fallback.py` -> 3/3 PASS.
- `python tests/windows/test_http_contract.py --host .build/Release/tailremote-http-test.exe`
  -> 35 tests OK.
- `python tests/web_smoke.py` -> fails on a pre-existing locale assumption
  (expects English "Match my screen (1280 × 800)" label, system renders Chinese);
  not related to these changes. Our WS e2e uses headless Chrome successfully.

## Review notes
- WS binary envelope: `[flags(u8, bit0=key)][timestamp_us(u64 LE)][Annex-B frame]`.
- Browser converts Annex-B NALs to AVCC per frame; SPS/PPS build `avcC` description
  and `avc1.PPCCLL` codec string. Drops deltas / requests keyframe on decode error
  or queue pressure; decoder resets on next keyframe.
- WS text messages map to the same control/input paths as the data channel;
  host cursor/clipboard/update messages go back over WS text.
- HUD/diagnostics reuse existing code through a fake `RTCPeerConnection` shim
  exposing `connectionState`, `getStats()`, and `close()`.

## Diagnostics pass (session close investigation)
- Host logs: `logs/ws-session.log` (connect/offer/ready/bitrate/close reason/writeFailed/
  framesEncoded/state/error) and `logs/client.log` via `POST /api/client-log`.
- Client logs: `console.info('[tr]', ...)` + POST to `/api/client-log` for
  connect/pc-ice/pc-state/timeout/fallback/first-frame-timeout and WS
  open/ready/state/close/decode-error/bitrate/first-frame.
- WS first-frame watchdog timing aligned with the existing WebRTC defaults
  (1500 ms first check, retry 2500 + 2000*attempt, 2 recoveries).

## Resolution
- Root cause: iPhone Chrome (CriOS/WebKit) rejected H.264 High profile level 5.1
  at 2560x1440 in WebCodecs with `Decoder failure` on the first keyframe.
- Fix: WS host encodes H.264 Baseline (Constrained Baseline) at <=1920x1080
  Level 4.2 (`42e02a` limits, profile Baseline), sends fitted width/height in
  `ws-ready`; browser configures `VideoDecoder` with `avc: {format:'avc'}`,
  `codedWidth/codedHeight`, and falls back AVCC -> Annex-B -> AVCC-inband on
  first-frame decode failures.
- Verified on iPhone: first frame decoded on first attempt (`avc1.42c02a`,
  1920x1080, 42-byte avcC), 0 decode errors, bitrate feedback 7.46 -> 16 Mbps.
