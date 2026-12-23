#!/usr/bin/env python3
"""E2E checks for the WebSocket fallback transport (H.264 over WS).

Requires the Windows HTTP test host built in Release:
  .build/Release/tailremote-http-test.exe
Run from anywhere:
  python scripts/e2e/ws_fallback.py
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
EXE = REPO_ROOT / ".build" / "Release" / "tailremote-http-test.exe"
WEB_DIR = REPO_ROOT / "web"
sys.path.insert(0, str(REPO_ROOT / "tests" / "e2e"))


class WsClient:
    def __init__(self, port: int, timeout: float = 5.0, path: str = "/ws/session"):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode())
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise AssertionError("closed during WS handshake")
            data += chunk
        head, rest = data.split(b"\r\n\r\n", 1)
        lines = head.decode("iso-8859-1").split("\r\n")
        assert "101" in lines[0], f"expected 101, got {lines[0]}"
        expected = base64.b64encode(
            hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
        ).decode()
        assert expected in head.decode("iso-8859-1"), "bad Sec-WebSocket-Accept"
        self.buf = bytearray(rest)

    def _send(self, opcode: int, payload: bytes):
        mask = os.urandom(4)
        hdr = bytearray([0x80 | opcode])
        n = len(payload)
        if n <= 125:
            hdr.append(0x80 | n)
        elif n <= 65535:
            hdr.append(0x80 | 126)
            hdr.extend(struct.pack(">H", n))
        else:
            hdr.append(0x80 | 127)
            hdr.extend(struct.pack(">Q", n))
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(bytes(hdr) + mask + masked)

    def send_text(self, text: str):
        self._send(0x1, text.encode())

    def send_binary(self, data: bytes):
        self._send(0x2, data)

    def send_close(self):
        self._send(0x8, b"")

    def _read_exact(self, n: int) -> bytes:
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("websocket closed")
            self.buf.extend(chunk)
        out = bytes(self.buf[:n])
        del self.buf[:n]
        return out

    def recv(self, timeout: float = 2.0) -> tuple[int, bytes] | None:
        self.sock.settimeout(timeout)
        try:
            b0, b1 = self._read_exact(2)
        except socket.timeout:
            return None
        op = b0 & 0x0F
        length = b1 & 0x7F
        if length == 126:
            length = struct.unpack(">H", self._read_exact(2))[0]
        elif length == 127:
            length = struct.unpack(">Q", self._read_exact(8))[0]
        payload = self._read_exact(length)
        return op, payload

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def http_json(port: int, path: str, method: str = "GET", body: dict | None = None) -> dict:
    data = None if body is None else json.dumps(body).encode()
    headers = {"Origin": f"http://127.0.0.1:{port}"}
    if data is not None:
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=data, method=method, headers=headers)
    with urllib.request.urlopen(req, timeout=5) as resp:
        raw = resp.read()
        return json.loads(raw) if raw else {}


def nal_types(payload: bytes) -> list[int]:
    types = []
    i = 0
    n = len(payload)
    while i + 3 < n:
        if payload[i] == 0 and payload[i + 1] == 0:
            if payload[i + 2] == 1:
                types.append(payload[i + 3] & 0x1F)
                i += 3
                continue
            if payload[i + 2] == 0 and payload[i + 3] == 1:
                types.append(payload[i + 4] & 0x1F)
                i += 4
                continue
        i += 1
    return types


class HostProcess:
    def __init__(self):
        if not EXE.is_file():
            raise RuntimeError(f"missing test host: {EXE}")
        self.tmpdir = tempfile.mkdtemp(prefix="trws-e2e-")
        env = dict(os.environ)
        env["TAILREMOTE_SETTINGS_PATH"] = str(Path(self.tmpdir) / "settings.json")
        self.proc = subprocess.Popen(
            [str(EXE), str(WEB_DIR), self.tmpdir],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        self.port = int(self.proc.stdout.readline().strip())

    def close(self):
        try:
            self.proc.stdin.write("\n")
            self.proc.stdin.flush()
            self.proc.wait(timeout=5)
        except Exception:
            self.proc.kill()
        shutil.rmtree(self.tmpdir, ignore_errors=True)


def ws_handshake_status(port: int, host_header: str, path: str) -> int:
    key = base64.b64encode(os.urandom(16)).decode()
    req = (
        f"GET {path} HTTP/1.1\r\n"
        f"Host: {host_header}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n"
    )
    with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
        sock.sendall(req.encode())
        data = b""
        while b"\r\n" not in data:
            chunk = sock.recv(4096)
            if not chunk:
                break
            data += chunk
    return int(data.split()[1])


def check_wire(host: HostProcess):
    for path in ("/ws/session", "/control"):
        assert ws_handshake_status(host.port, f"example.com:{host.port}", path) == 403, f"{path} allowed non-local Host"
        assert ws_handshake_status(host.port, f"localhost:{host.port}", path) == 101, f"{path} rejected localhost Host"
    status = http_json(host.port, "/api/status")
    display = status["displays"][0]["id"]
    ws = WsClient(host.port)
    try:
        ws.send_text(
            json.dumps(
                {
                    "type": "ws-offer",
                    "displayID": display,
                    "fps": 30,
                    "showCursor": False,
                    "codec": "H264",
                    "audio": False,
                }
            )
        )
        ready = None
        frames = 0
        key_ok = False
        last_seq = 0
        deadline = time.monotonic() + 6.0
        while time.monotonic() < deadline and (ready is None or frames < 3 or not key_ok):
            msg = ws.recv(timeout=2.0)
            if msg is None:
                continue
            op, payload = msg
            if op == 0x1:
                text = payload.decode()
                if text.startswith("{"):
                    data = json.loads(text)
                    if data.get("type") == "ws-ready":
                        ready = data
                        ws.send_text("request-keyframe")
                        move = bytearray(10)
                        move[0] = 1
                        move[2:4] = struct.pack("<H", 1000)
                        move[4:6] = struct.pack("<H", 1000)
                        ws.send_binary(bytes(move))
                    elif data.get("type") == "ws-error":
                        raise AssertionError(f"unexpected server error: {data}")
            elif op == 0x2:
                assert len(payload) > 13, "short WS video frame"
                flags = payload[0]
                seq = struct.unpack_from("<I", payload, 1)[0]
                struct.unpack_from("<Q", payload, 5)[0]
                assert seq > 0, "frame sequence missing"
                if last_seq:
                    assert seq > last_seq, f"sequence not increasing: {seq} after {last_seq}"
                last_seq = seq
                ws.send_text(json.dumps({"type": "ws-ack", "seq": seq, "waitUs": 0}))
                frames += 1
                if flags & 1:
                    types = nal_types(payload[13:])
                    if 7 in types and 8 in types and 5 in types:
                        key_ok = True
        assert ready and ready.get("sessionID"), "missing ws-ready sessionID"
        assert frames >= 3, f"expected >=3 video frames, got {frames}"
        assert key_ok, "keyframe missing SPS/PPS/IDR"
        sid = ready["sessionID"]
        stats = http_json(host.port, f"/api/sessions/{sid}/stats")
        assert "framesEncoded" in stats, "stats endpoint did not return session stats"
        http_json(host.port, f"/api/sessions/{sid}/stream", "POST", {"fps": 60, "updateBitrate": True, "maxBitrateMbps": 5})
        body = urllib.request.urlopen(
            urllib.request.Request(
                f"http://127.0.0.1:{host.port}/api/sessions/{sid}",
                method="DELETE",
                headers={"Origin": f"http://127.0.0.1:{host.port}"},
            ),
            timeout=5,
        ).read()
        assert json.loads(body or b"{}") == {}, "DELETE session failed"
        closed = False
        deadline = time.monotonic() + 2.0
        while time.monotonic() < deadline:
            msg = ws.recv(timeout=1.0)
            if msg is None:
                continue
            if msg[0] == 0x8:
                closed = True
                break
        assert closed, "DELETE did not send a WebSocket close frame"
        ws.send_close()
    finally:
        ws.close()
    # Session cleanup: the id is gone from the host session table.
    try:
        http_json(host.port, f"/api/sessions/{sid}/stats")
        raise AssertionError("session still alive after DELETE/close")
    except urllib.error.HTTPError as err:
        assert err.code == 404, f"expected 404 after close, got {err.code}"
    print(f"PASS wire: ws-ready, {frames} H264 frames with seq+ACKs, SPS/PPS/IDR keyframe, control, stats, DELETE cleanup")


def check_control(host: HostProcess):
    display = http_json(host.port, "/api/status")["displays"][0]["id"]
    ctrl = WsClient(host.port, path="/control")
    try:
        ctrl.send_text(json.dumps({"type": "control-offer", "displayID": display}))
        ready = None
        deadline = time.monotonic() + 4.0
        while time.monotonic() < deadline and ready is None:
            msg = ctrl.recv(timeout=1.0)
            if msg is None:
                continue
            op, payload = msg
            if op == 0x1 and payload.decode().startswith("{"):
                data = json.loads(payload.decode())
                if data.get("type") == "control-ready":
                    ready = data
                elif data.get("type") == "ws-error":
                    raise AssertionError(f"control error: {data}")
        assert ready, "missing control-ready for standalone control"
        move = bytearray(10)
        move[0] = 1
        move[2:4] = struct.pack("<H", 1000)
        move[4:6] = struct.pack("<H", 1000)
        ctrl.send_binary(bytes(move))
        ctrl.send_text("request-keyframe")
        ctrl.send_close()
    finally:
        ctrl.close()

    ws = WsClient(host.port)
    ctrl2 = None
    try:
        ws.send_text(
            json.dumps(
                {
                    "type": "ws-offer",
                    "displayID": display,
                    "fps": 30,
                    "showCursor": False,
                    "codec": "H264",
                    "audio": False,
                }
            )
        )
        ready = None
        deadline = time.monotonic() + 4.0
        while time.monotonic() < deadline and ready is None:
            msg = ws.recv(timeout=1.0)
            if msg is None:
                continue
            if msg[0] == 0x1 and msg[1].decode().startswith("{"):
                data = json.loads(msg[1].decode())
                if data.get("type") == "ws-ready":
                    ready = data
        assert ready and ready.get("sessionID"), "missing ws-ready sessionID"
        sid = ready["sessionID"]
        ctrl2 = WsClient(host.port, path="/control")
        ctrl2.send_text(json.dumps({"type": "control-offer", "sessionID": sid}))
        cready = None
        deadline = time.monotonic() + 4.0
        while time.monotonic() < deadline and cready is None:
            msg = ctrl2.recv(timeout=1.0)
            if msg is None:
                continue
            if msg[0] == 0x1 and msg[1].decode().startswith("{"):
                data = json.loads(msg[1].decode())
                if data.get("type") == "control-ready":
                    cready = data
                elif data.get("type") == "ws-error":
                    raise AssertionError(f"control attach error: {data}")
        assert cready and cready.get("sessionID") == sid, f"bad control-ready: {cready}"
        ctrl2.send_text("request-keyframe")

        bad = WsClient(host.port, path="/control")
        try:
            bad.send_text(json.dumps({"type": "control-offer", "sessionID": "nope"}))
            err = None
            deadline = time.monotonic() + 2.0
            while time.monotonic() < deadline and err is None:
                msg = bad.recv(timeout=1.0)
                if msg is None:
                    continue
                if msg[0] == 0x1:
                    data = json.loads(msg[1].decode())
                    if data.get("type") == "ws-error":
                        err = data
            assert err and "Unknown session" in err.get("error", ""), f"expected unknown-session error, got {err}"
        finally:
            bad.close()

        http_json(host.port, f"/api/sessions/{sid}", "DELETE")
        stream_closed = False
        control_closed = False
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline and not (stream_closed and control_closed):
            if not stream_closed:
                msg = ws.recv(timeout=0.2)
                if msg and msg[0] == 0x8:
                    stream_closed = True
            if not control_closed:
                msg = ctrl2.recv(timeout=0.2)
                if msg and msg[0] == 0x8:
                    control_closed = True
        assert stream_closed and control_closed, (
            f"DELETE did not close sockets: stream={stream_closed} control={control_closed}"
        )
    finally:
        if ctrl2:
            ctrl2.close()
        ws.close()
    print("PASS control: standalone control-ready, session attach, unknown-session error, DELETE closes /control")


def check_flow_timeout(host: HostProcess):
    display = http_json(host.port, "/api/status")["displays"][0]["id"]
    ws = WsClient(host.port)
    try:
        ws.send_text(
            json.dumps(
                {
                    "type": "ws-offer",
                    "displayID": display,
                    "fps": 30,
                    "showCursor": False,
                    "codec": "H264",
                    "audio": False,
                }
            )
        )
        saw_ready = False
        saw_frame = False
        closed = False
        deadline = time.monotonic() + 7.0
        while time.monotonic() < deadline:
            msg = ws.recv(timeout=1.0)
            if msg is None:
                continue
            op, payload = msg
            if op == 0x1 and payload.decode().startswith("{"):
                data = json.loads(payload.decode())
                if data.get("type") == "ws-ready":
                    saw_ready = True
                elif data.get("type") == "ws-error":
                    raise AssertionError(f"unexpected server error: {data}")
            elif op == 0x2:
                saw_frame = True
            elif op == 0x8:
                closed = True
                break
        assert saw_ready and saw_frame, "did not stream before flow timeout"
        assert closed, "host did not close stream after ACK timeout"
    finally:
        ws.close()
    print("PASS flow-timeout: unacknowledged frames close /ws/session")


def launch_browser(url: str, pre_script: str | None, timeout: float = 8.0, hold: float = 0.0):
    from smoke.cdp import CDPClient
    from smoke.web_harness import Diagnostics, find_chrome, launch_chrome

    profile = Path(tempfile.mkdtemp(prefix="trws-chrome-"))
    chrome = None
    cdp = None
    try:
        chrome, ws_url = launch_chrome(find_chrome(), profile)
        cdp = CDPClient(ws_url, timeout=10.0, handshake_timeout=10.0)
        diag = Diagnostics()
        cdp.on_event(diag.handle_event)
        tid = cdp.call("Target.createTarget", {"url": "about:blank"})["targetId"]
        sid = cdp.call("Target.attachToTarget", {"targetId": tid, "flatten": True})["sessionId"]
        cdp.call("Page.enable", session_id=sid)
        cdp.call("Runtime.enable", session_id=sid)
        cdp.call("Network.enable", session_id=sid)
        if pre_script:
            cdp.call("Page.addScriptToEvaluateOnNewDocument", {"source": pre_script}, session_id=sid)
        cdp.call("Page.navigate", {"url": url}, session_id=sid)
        state_js = """(() => {
          const v = document.getElementById('screen');
          const c = document.getElementById('connection');
          return {
            videoWidth: v ? v.videoWidth : -1,
            videoHeight: v ? v.videoHeight : -1,
            readyState: v ? v.readyState : -1,
            paused: v ? v.paused : null,
            connHidden: c ? c.hidden : null,
            failed: c ? c.classList.contains('failed') : null,
            hasSrc: Boolean(v && v.srcObject),
          };
        })()"""
        deadline = time.monotonic() + timeout
        state = None
        while time.monotonic() < deadline:
            state = cdp.evaluate(state_js, sid)
            if state and state["videoWidth"] > 0 and state["connHidden"]:
                break
            if state and state["failed"]:
                break
            time.sleep(0.15)
        if state and state["videoWidth"] > 0 and state["connHidden"] and hold > 0:
            time.sleep(hold)
            state = cdp.evaluate(state_js, sid)
        return state, diag
    finally:
        try:
            cdp and cdp.close()
        except Exception:
            pass
        try:
            chrome and chrome.kill()
        except Exception:
            pass
        shutil.rmtree(profile, ignore_errors=True)


def check_browser_direct(host: HostProcess):
    status = http_json(host.port, "/api/status")
    display = status["displays"][0]["id"]
    state, diag = launch_browser(f"http://127.0.0.1:{host.port}/display/{display}?transport=ws", None, hold=3.5)
    assert state and state["videoWidth"] > 0 and state["connHidden"] and not state["failed"], f"WS video did not stay alive past ACK timeout: {state}"
    assert not diag.console_errors, f"console errors: {diag.console_errors}"
    assert not diag.page_errors, f"page errors: {diag.page_errors}"
    control_log = Path(status["logsDir"]) / "ws-control.log"
    assert control_log.is_file() and "ready" in control_log.read_text(), "browser did not attach /control"
    print(f"PASS browser-direct: WebSocket H264 decoded {state['videoWidth']}x{state['videoHeight']}, held past ACK timeout, /control attached")


def check_browser_ice_fail_fallback(host: HostProcess):
    display = http_json(host.port, "/api/status")["displays"][0]["id"]
    inject = """
      (() => {
        const Real = window.RTCPeerConnection;
        if (!Real) return;
        window.RTCPeerConnection = class extends Real {
          async setRemoteDescription(desc) {
            const r = await super.setRemoteDescription(desc);
            setTimeout(() => {
              try {
                Object.defineProperty(this, 'connectionState', { configurable: true, get: () => 'failed' });
                Object.defineProperty(this, 'iceConnectionState', { configurable: true, get: () => 'failed' });
                this.oniceconnectionstatechange?.();
                this.onconnectionstatechange?.();
              } catch {}
            }, 100);
            return r;
          }
        };
      })();
    """
    state, diag = launch_browser(f"http://127.0.0.1:{host.port}/display/{display}", inject)
    assert state and state["videoWidth"] > 0 and state["connHidden"], f"fallback did not render: {state}"
    assert not diag.console_errors, f"console errors: {diag.console_errors}"
    assert not diag.page_errors, f"page errors: {diag.page_errors}"
    print(f"PASS ice-fail-fallback: WebRTC failed -> WS H264 {state['videoWidth']}x{state['videoHeight']}")


def check_browser_reconnect(host: HostProcess):
    from smoke.cdp import CDPClient
    from smoke.web_harness import Diagnostics, find_chrome, launch_chrome

    display = http_json(host.port, "/api/status")["displays"][0]["id"]
    profile = Path(tempfile.mkdtemp(prefix="trws-chrome-"))
    chrome = None
    cdp = None
    try:
        chrome, ws_url = launch_chrome(find_chrome(), profile)
        cdp = CDPClient(ws_url, timeout=10.0, handshake_timeout=10.0)
        diag = Diagnostics()
        cdp.on_event(diag.handle_event)
        tid = cdp.call("Target.createTarget", {"url": "about:blank"})["targetId"]
        sid = cdp.call("Target.attachToTarget", {"targetId": tid, "flatten": True})["sessionId"]
        for method in ("Page.enable", "Runtime.enable", "Network.enable"):
            cdp.call(method, session_id=sid)
        cdp.call(
            "Page.navigate",
            {"url": f"http://127.0.0.1:{host.port}/display/{display}?transport=ws"},
            session_id=sid,
        )
        state_js = """(() => {
          const v = document.getElementById('screen');
          const c = document.getElementById('connection');
          return {
            videoWidth: v ? v.videoWidth : -1,
            connHidden: c ? c.hidden : null,
            failed: c ? c.classList.contains('failed') : null,
          };
        })()"""
        before_ids = {item["id"] for item in (http_json(host.port, "/api/status").get("sessions") or [])}
        deadline = time.monotonic() + 8.0
        while time.monotonic() < deadline:
            st = cdp.evaluate(state_js, sid)
            if st and st["videoWidth"] > 0 and st["connHidden"]:
                break
            time.sleep(0.15)
        else:
            raise AssertionError("initial WS video did not render")
        sessions = http_json(host.port, "/api/status").get("sessions") or []
        new_sessions = [item for item in sessions if item["id"] not in before_ids]
        assert new_sessions, "no active session before reconnect"
        old_id = new_sessions[0]["id"]
        http_json(host.port, f"/api/sessions/{old_id}", "DELETE")
        deadline = time.monotonic() + 8.0
        new_id = None
        while time.monotonic() < deadline:
            st = cdp.evaluate(state_js, sid)
            sessions = http_json(host.port, "/api/status").get("sessions") or []
            candidates = [item["id"] for item in sessions if item["id"] != old_id]
            current_id = candidates[-1] if candidates else None
            if current_id and st and st["videoWidth"] > 0 and st["connHidden"] and not st["failed"]:
                new_id = current_id
                break
            time.sleep(0.2)
        assert new_id, "WS did not reconnect automatically after server close"
        assert not diag.console_errors, f"console errors: {diag.console_errors}"
        assert not diag.page_errors, f"page errors: {diag.page_errors}"
        print(f"PASS reconnect: {old_id[:8]} -> {new_id[:8]} with video resumed")
    finally:
        try:
            cdp and cdp.close()
        except Exception:
            pass
        try:
            chrome and chrome.kill()
        except Exception:
            pass
        shutil.rmtree(profile, ignore_errors=True)


def check_browser_no_prediction_fallback(host: HostProcess):
    from smoke.cdp import CDPClient
    from smoke.web_harness import Diagnostics, find_chrome, launch_chrome

    display = http_json(host.port, "/api/status")["displays"][0]["id"]
    inject = r"""
      (() => {
        window.__trOfferCalls = 0;
        const origFetch = window.fetch.bind(window);
        window.fetch = (...args) => {
          try {
            const url = typeof args[0] === 'string' ? args[0] : (args[0] && args[0].url) || '';
            if (url.includes('/api/offer')) window.__trOfferCalls++;
          } catch {}
          return origFetch(...args);
        };
        const Real = window.RTCPeerConnection;
        if (!Real) return;
        window.RTCPeerConnection = class extends Real {
          get localDescription() {
            const d = super.localDescription;
            if (!d || !d.sdp) return d;
            const sdp = d.sdp.split('\r\n')
              .filter((line) => !(line.startsWith('a=candidate:') && /\btyp srflx\b/.test(line)))
              .join('\r\n');
            return { type: d.type, sdp, toJSON() { return { type: this.type, sdp: this.sdp }; } };
          }
        };
      })();
    """
    profile = Path(tempfile.mkdtemp(prefix="trws-chrome-"))
    chrome = None
    cdp = None
    try:
        chrome, ws_url = launch_chrome(find_chrome(), profile)
        cdp = CDPClient(ws_url, timeout=10.0, handshake_timeout=10.0)
        diag = Diagnostics()
        cdp.on_event(diag.handle_event)
        tid = cdp.call("Target.createTarget", {"url": "about:blank"})["targetId"]
        sid = cdp.call("Target.attachToTarget", {"targetId": tid, "flatten": True})["sessionId"]
        for method in ("Page.enable", "Runtime.enable", "Network.enable"):
            cdp.call(method, session_id=sid)
        cdp.call("Page.addScriptToEvaluateOnNewDocument", {"source": inject}, session_id=sid)
        cdp.call(
            "Page.navigate",
            {"url": f"http://127.0.0.1:{host.port}/display/{display}"},
            session_id=sid,
        )
        state_js = """(() => {
          const v = document.getElementById('screen');
          const c = document.getElementById('connection');
          return {
            videoWidth: v ? v.videoWidth : -1,
            connHidden: c ? c.hidden : null,
            failed: c ? c.classList.contains('failed') : null,
            offerCalls: window.__trOfferCalls || 0,
          };
        })()"""
        deadline = time.monotonic() + 8.0
        state = None
        while time.monotonic() < deadline:
            state = cdp.evaluate(state_js, sid)
            if state and state["videoWidth"] > 0 and state["connHidden"]:
                break
            time.sleep(0.15)
        assert state and state["videoWidth"] > 0 and state["connHidden"], f"WS fallback did not render: {state}"
        assert state["offerCalls"] == 0, f"WebRTC offer was sent despite no STUN prediction: {state}"
        assert not diag.console_errors, f"console errors: {diag.console_errors}"
        assert not diag.page_errors, f"page errors: {diag.page_errors}"
        print("PASS no-prediction-fallback: WS started without /api/offer")
    finally:
        try:
            cdp and cdp.close()
        except Exception:
            pass
        try:
            chrome and chrome.kill()
        except Exception:
            pass
        shutil.rmtree(profile, ignore_errors=True)


def main() -> int:
    failed = False
    for name, fn in (
        ("wire", check_wire),
        ("control", check_control),
        ("flow-timeout", check_flow_timeout),
        ("browser-direct", check_browser_direct),
        ("reconnect", check_browser_reconnect),
        ("no-prediction-fallback", check_browser_no_prediction_fallback),
        ("ice-fail-fallback", check_browser_ice_fail_fallback),
    ):
        host = HostProcess()
        started = time.monotonic()
        try:
            fn(host)
            elapsed = time.monotonic() - started
            assert elapsed < 10.0, f"{name} exceeded 10s ({elapsed:.1f}s)"
        except Exception as exc:
            failed = True
            print(f"FAIL {name}: {exc}")
        finally:
            host.close()
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
