# WS ACK flow control + /control endpoint

Adopt screen-relay's ACK-based flow control for the tailremote WebSocket video
stream and split control onto a dedicated `/control` WebSocket endpoint.

## Plan

- [x] Host `Session`: per-frame sequence in the video envelope
      (`[flags u8][seq u32 LE][ts u64 LE][Annex-B]`, 13-byte header), in-flight
      window (frame limit by fps, 8 MiB byte budget), pause/admission age,
      keyframe wait on resume, ACK handling (`ws-ack`), ACK-driven bitrate
      adaptation, 3s timeout (`wsFlowTimedOut`).
- [x] Host `Session`: separate control text sender (`setWsControlSender` /
      `clearWsControlSender`) so host control messages prefer `/control` and
      fall back to `/ws/session`.
- [x] Host `WsSessionRoute`: accept `ws-ack` on `/ws/session`, drop `ws-bitrate`,
      close on flow timeout, log flow stats; add `GET /control` WS route with
      `control-offer` (`sessionID` attach or `displayID` standalone control
      session) and `control-ready`.
- [x] Web `ws-transport.js`: parse 13-byte envelope, ACK decoded/dropped frames
      with viewer wait, flush ACKs on decoder reset/error, remove `ws-bitrate`
      feedback; open `/control` after `ws-ready`, route input/control through
      it with fallback to the stream socket.
- [x] Web `session.js` / `index.html`: bump `ws-transport.js` version query.
- [x] Update `scripts/e2e/ws_fallback.py`: ACK frames, control endpoint attach +
      standalone, flow timeout; run e2e and HTTP contract tests.

## Review

- Video envelope is now 13 bytes: `[flags u8][seq u32 LE][ts u64 LE][Annex-B]`.
- Host flow control (`Session`): in-flight frame window (3 s at fps, clamped 2..360),
  8 MiB byte budget, pause when the oldest unacked frame exceeds the adaptive
  admission age, keyframe wait on resume, oldest-frame ACK credit only, 3 s
  ACK-progress/oldest-frame timeout, ACK-driven bitrate decrease/increase.
- `/control` WS endpoint: `control-offer` accepts `sessionID` (attach to a live
  session) or `displayID` (standalone control-only session); replies
  `control-ready`; host messages prefer `/control` and fall back to `/ws/session`.
- Browser: ACKs every decoded or deliberately dropped frame with viewer wait,
  flushes ACKs on decoder reset/error, opens `/control` after `ws-ready` and
  routes input/control through it with transparent fallback to the stream socket.
- Verified:
  - `python scripts/e2e/ws_fallback.py` -> 7/7 PASS (wire ACKs, /control
    standalone+attach+cleanup, ACK timeout close, browser held 3.5 s past timeout,
    reconnect, no-prediction, ICE-fail fallback).
  - `python tests/windows/test_http_contract.py --host .build/Release/tailremote-http-test.exe`
    -> 35 tests OK.
- Full `TailRemote.exe` relink could not be verified while an existing
  `TailRemote.exe` instance holds the output file; `host.lib`, `rtc.lib`, and
  `tailremote-http-test.exe` built and linked cleanly.
