// WebSocket fallback transport: H.264 Annex-B frames from the host decoded with
// WebCodecs, rendered to a canvas stream that feeds the existing <video> element.
// Video uses ACK flow control on /ws/session; input and control messages use the
// separate /control WebSocket when available.

const FRAME_HEADER = 13;

function splitAnnexB(bytes) {
  const nals = [];
  const len = bytes.length;
  let start = -1;
  let i = 0;
  while (i + 2 < len) {
    if (bytes[i] === 0 && bytes[i + 1] === 0) {
      if (bytes[i + 2] === 1) {
        if (start >= 0) nals.push(bytes.subarray(start, i));
        start = i + 3;
        i += 3;
        continue;
      }
      if (i + 3 < len && bytes[i + 2] === 0 && bytes[i + 3] === 1) {
        if (start >= 0) nals.push(bytes.subarray(start, i));
        start = i + 4;
        i += 4;
        continue;
      }
    }
    i++;
  }
  if (start >= 0 && start < len) nals.push(bytes.subarray(start));
  return nals;
}

function buildAvcC(sps, pps) {
  const out = new Uint8Array(11 + sps.length + pps.length);
  let o = 0;
  out[o++] = 1;
  out[o++] = sps[1];
  out[o++] = sps[2];
  out[o++] = sps[3];
  out[o++] = 0xff;
  out[o++] = 0xe1;
  out[o++] = (sps.length >> 8) & 0xff;
  out[o++] = sps.length & 0xff;
  out.set(sps, o);
  o += sps.length;
  out[o++] = 1;
  out[o++] = (pps.length >> 8) & 0xff;
  out[o++] = pps.length & 0xff;
  out.set(pps, o);
  return out;
}

function codecString(sps) {
  const hex = (b) => b.toString(16).padStart(2, '0');
  return 'avc1.' + hex(sps[1]) + hex(sps[2]) + hex(sps[3]);
}

export function createWsTransport({ offer, onReady, onText, onState, onFirstFrame, onError, onRequestKeyframe, onLog }) {
  if (typeof WebSocket !== 'function') throw new Error('WebSocket unavailable');
  const url = (location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws/session';
  const canvas = document.createElement('canvas');
  canvas.width = 2;
  canvas.height = 2;
  const ctx = canvas.getContext('2d', { alpha: false, desynchronized: true });
  const stream = canvas.captureStream(60);
  const listeners = { open: [], close: [] };
  let ws = null;
  let closedByClient = false;
  let ready = false;
  let firstFrame = false;
  let decoder = null;
  let decoderConfig = null;
  let sps = null;
  let pps = null;
  let dropUntilKey = false;
  let lastTs = 0;
  let lowTimer = 0;
  let decodeErrors = 0;
  let heartbeatTimer = 0;
  let lastMessageAt = 0;
  let lastDecodeError = '';
  let decoderConfigured = false;
  let configuredCodec = '';
  let configuredDescription = 0;
  let configuredMode = '';
  let decodeMode = 0;
  let streamDims = { width: 0, height: 0 };
  let controlWs = null;
  const ackQueue = [];
  const DECODE_MODES = ['avcc', 'annexb', 'avcc-inband'];

  const stats = {
    bytesReceived: 0,
    framesReceived: 0,
    framesDecoded: 0,
    framesDropped: 0,
    fps: 0,
    timestamp: performance.now(),
    decodeErrors: 0,
    lastDecodeError: '',
    decoderState: 'none',
    queueSize: 0,
    codec: '',
    configured: false,
    decodeMode: DECODE_MODES[0],
    width: 0,
    height: 0,
    acksSent: 0,
  };

  function dispatch(type) {
    const list = listeners[type];
    if (!list?.length) return;
    for (const item of [...list]) {
      if (item.once) {
        const idx = list.indexOf(item);
        if (idx !== -1) list.splice(idx, 1);
      }
      try {
        item.fn({ type });
      } catch {}
    }
  }

  function activeSocket() {
    if (controlWs && controlWs.readyState === 1) return controlWs;
    if (ws && ws.readyState === 1) return ws;
    return null;
  }

  function pumpLow() {
    if (lowTimer) return;
    lowTimer = setTimeout(() => {
      lowTimer = 0;
      const sock = activeSocket();
      if (!sock) return;
      if (sock.bufferedAmount <= channel.bufferedAmountLowThreshold) {
        channel.onbufferedamountlow?.();
      } else {
        pumpLow();
      }
    }, 8);
  }

  const channel = {
    get readyState() {
      if (activeSocket()) return 'open';
      if ((controlWs && controlWs.readyState === 0) || (ws && ws.readyState === 0)) return 'connecting';
      return 'closed';
    },
    get bufferedAmount() {
      return activeSocket()?.bufferedAmount || 0;
    },
    bufferedAmountLowThreshold: 0,
    onbufferedamountlow: null,
    send(data) {
      const sock = activeSocket();
      if (!sock) throw new Error('WebSocket is not open');
      sock.send(data);
      pumpLow();
    },
    addEventListener(type, fn, opts) {
      if (listeners[type]) listeners[type].push({ fn, once: Boolean(opts?.once) });
    },
    removeEventListener(type, fn) {
      const list = listeners[type];
      if (!list) return;
      const idx = list.findIndex((item) => item.fn === fn);
      if (idx !== -1) list.splice(idx, 1);
    },
  };

  function sendAck(seq, arrivedAt) {
    if (!ws || ws.readyState !== 1 || !seq) return;
    const waitUs = Math.min(0xffffffff, Math.max(0, Math.round((performance.now() - arrivedAt) * 1000)));
    ws.send(JSON.stringify({ type: 'ws-ack', seq, waitUs }));
    stats.acksSent++;
  }

  function flushAcks() {
    while (ackQueue.length) {
      const item = ackQueue.shift();
      sendAck(item.seq, item.arrivedAt);
    }
  }

  function configureDecoder() {
    if (!decoder || !decoderConfig) return;
    try {
      decoder.configure(decoderConfig);
      decoderConfigured = true;
      configuredMode = DECODE_MODES[decodeMode];
      configuredCodec = decoderConfig.codec;
      configuredDescription = decoderConfig.description?.byteLength || 0;
      onLog?.('decoder-configure', {
        mode: configuredMode,
        codec: configuredCodec,
        descriptionBytes: configuredDescription,
        codedWidth: decoderConfig.codedWidth || 0,
        codedHeight: decoderConfig.codedHeight || 0,
        queue: decoder.decodeQueueSize,
        state: decoder.state,
      });
    } catch (err) {
      decoderConfigured = false;
      handleDecodeError(err, 'configure');
    }
  }

  function makeDecoderConfig(codec) {
    const mode = DECODE_MODES[decodeMode];
    const cfg = { codec, optimizeForLatency: true };
    if (streamDims.width > 0 && streamDims.height > 0) {
      cfg.codedWidth = streamDims.width;
      cfg.codedHeight = streamDims.height;
    }
    if (mode === 'annexb') {
      cfg.avc = { format: 'annexb' };
    } else {
      cfg.description = buildAvcC(sps, pps);
      cfg.avc = { format: 'avc' };
    }
    return cfg;
  }

  function createDecoder() {
    decoder = new VideoDecoder({
      output: (frame) => {
        try {
          const w = frame.displayWidth || frame.codedWidth || 2;
          const h = frame.displayHeight || frame.codedHeight || 2;
          if (canvas.width !== w || canvas.height !== h) {
            canvas.width = w;
            canvas.height = h;
          }
          ctx.drawImage(frame, 0, 0, w, h);
        } catch {}
        try {
          frame.close();
        } catch {}
        const acked = ackQueue.shift();
        if (acked) sendAck(acked.seq, acked.arrivedAt);
        stats.framesDecoded++;
        stats._fpsFrames++;
        const now = performance.now();
        stats.timestamp = now;
        if (now - stats._fpsStart >= 1000) {
          stats.fps = Math.round((stats._fpsFrames * 1000) / (now - stats._fpsStart));
          stats._fpsFrames = 0;
          stats._fpsStart = now;
        }
        if (!firstFrame) {
          firstFrame = true;
          onLog?.('first-frame', {
            width: canvas.width,
            height: canvas.height,
            framesReceived: stats.framesReceived,
            framesDecoded: stats.framesDecoded,
            mode: configuredMode,
          });
          onFirstFrame?.();
        }
      },
      error: (err) => handleDecodeError(err, 'error-callback'),
    });
  }

  function handleDecodeError(err, phase) {
    stats.framesDropped++;
    decodeErrors++;
    stats.decodeErrors = decodeErrors;
    lastDecodeError = String(err?.message || err);
    stats.lastDecodeError = lastDecodeError;
    stats.decoderState = decoder?.state || 'none';
    dropUntilKey = true;
    decoderConfigured = false;
    flushAcks();
    try {
      decoder?.close?.();
    } catch {}
    decoder = null;
    let nextMode = '';
    if (!firstFrame && decodeMode + 1 < DECODE_MODES.length) {
      decodeMode++;
      nextMode = DECODE_MODES[decodeMode];
      stats.decodeMode = nextMode;
      onLog?.('decode-mode', {
        mode: nextMode,
        phase,
        error: lastDecodeError,
        count: decodeErrors,
      });
    }
    onRequestKeyframe?.();
    if (decodeErrors <= 12 || nextMode) {
      onLog?.('decode-error', {
        phase,
        mode: configuredMode || DECODE_MODES[decodeMode],
        error: lastDecodeError,
        count: decodeErrors,
        framesReceived: stats.framesReceived,
        framesDecoded: stats.framesDecoded,
        codec: configuredCodec,
        descriptionBytes: configuredDescription,
      });
    }
  }

  function buildChunkData(key, kept) {
    const mode = DECODE_MODES[decodeMode];
    const includeParams = key && (mode === 'annexb' || mode === 'avcc-inband');
    const nals = includeParams ? [sps, pps, ...kept] : kept;
    let total = 0;
    for (const nal of nals) total += 4 + nal.length;
    const data = new Uint8Array(total);
    const dv = new DataView(data.buffer);
    let off = 0;
    for (const nal of nals) {
      dv.setUint32(off, mode === 'annexb' ? 1 : nal.length, false);
      off += 4;
      data.set(nal, off);
      off += nal.length;
    }
    return data;
  }

  function decodeFrame(payload, seq, timestamp, isKey, arrivedAt) {
    const nals = splitAnnexB(payload);
    if (!nals.length) {
      sendAck(seq, arrivedAt);
      return;
    }
    let key = isKey;
    const kept = [];
    for (const nal of nals) {
      if (!nal.length) continue;
      const type = nal[0] & 0x1f;
      if (type === 7) {
        sps = nal;
        continue;
      }
      if (type === 8) {
        pps = nal;
        continue;
      }
      if (type === 9) continue; // access unit delimiter
      if (type === 5) key = true;
      kept.push(nal);
    }
    if (!kept.length || !sps || !pps) {
      sendAck(seq, arrivedAt);
      return;
    }
    const codec = codecString(sps);
    const modeName = DECODE_MODES[decodeMode];
    stats.decodeMode = modeName;
    stats.width = streamDims.width;
    stats.height = streamDims.height;
    const needsNew = !decoder || decoder.state === 'closed';
    if (needsNew) {
      createDecoder();
      if (!decoder) {
        sendAck(seq, arrivedAt);
        return;
      }
      decoderConfig = makeDecoderConfig(codec);
      configureDecoder();
      if (!decoder) {
        sendAck(seq, arrivedAt);
        return;
      }
      dropUntilKey = false;
    } else if (!decoderConfig || configuredMode !== modeName || decoderConfig.codec !== codec) {
      flushAcks();
      decoderConfig = makeDecoderConfig(codec);
      configureDecoder();
      if (!decoder) {
        sendAck(seq, arrivedAt);
        return;
      }
      dropUntilKey = false;
    }
    stats.decoderState = decoder.state;
    stats.queueSize = decoder.decodeQueueSize;
    stats.codec = codec;
    stats.configured = decoderConfigured;
    if (dropUntilKey) {
      if (!key) {
        stats.framesDropped++;
        sendAck(seq, arrivedAt);
        return;
      }
      dropUntilKey = false;
      try {
        flushAcks();
        decoder.reset();
        decoder.configure(decoderConfig);
        configuredMode = modeName;
        decoderConfigured = true;
      } catch (err) {
        handleDecodeError(err, 'reset');
        sendAck(seq, arrivedAt);
        return;
      }
    }
    stats.decoderState = decoder.state;
    stats.queueSize = decoder.decodeQueueSize;
    if (decoder.decodeQueueSize > 12) {
      stats.framesDropped++;
      if (!key) {
        dropUntilKey = true;
        sendAck(seq, arrivedAt);
        return;
      }
      try {
        flushAcks();
        decoder.reset();
        decoder.configure(decoderConfig);
        configuredMode = modeName;
        decoderConfigured = true;
      } catch (err) {
        handleDecodeError(err, 'queue-reset');
        sendAck(seq, arrivedAt);
        return;
      }
    }
    const data = buildChunkData(key, kept);
    if (timestamp <= lastTs) timestamp = lastTs + 1;
    lastTs = timestamp;
    const chunk = new EncodedVideoChunk({ type: key ? 'key' : 'delta', timestamp, data });
    ackQueue.push({ seq, arrivedAt });
    try {
      decoder.decode(chunk);
    } catch (err) {
      const idx = ackQueue.findIndex((item) => item.seq === seq);
      if (idx !== -1) ackQueue.splice(idx, 1);
      handleDecodeError(err, 'decode-throw');
      sendAck(seq, arrivedAt);
    }
  }

  function handleBinary(buffer) {
    const bytes = new Uint8Array(buffer);
    stats.bytesReceived += bytes.byteLength;
    if (bytes.byteLength < FRAME_HEADER) return;
    const flags = bytes[0];
    const view = new DataView(bytes.buffer, bytes.byteOffset, FRAME_HEADER);
    const seq = view.getUint32(1, true);
    const timestamp = Number(view.getBigUint64(5, true));
    stats.framesReceived++;
    const arrivedAt = performance.now();
    decodeFrame(bytes.subarray(FRAME_HEADER), seq, timestamp, (flags & 1) !== 0, arrivedAt);
  }

  function teardownSocket(sock) {
    if (!sock) return;
    sock.onopen = null;
    sock.onmessage = null;
    sock.onerror = null;
    sock.onclose = null;
    try {
      sock.close();
    } catch {}
  }

  function openControl(sessionID) {
    if (!sessionID || controlWs || closedByClient) return;
    const controlUrl = (location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/control';
    controlWs = new WebSocket(controlUrl);
    controlWs.binaryType = 'arraybuffer';
    controlWs.onopen = () => {
      onLog?.('control-open', { url: controlUrl });
      try {
        controlWs?.send(JSON.stringify({ type: 'control-offer', sessionID }));
      } catch {}
    };
    controlWs.onmessage = (event) => {
      if (typeof event.data !== 'string') return;
      let msg = null;
      if (event.data.startsWith('{')) {
        try {
          msg = JSON.parse(event.data);
        } catch {}
      }
      if (msg?.type === 'control-ready') {
        onLog?.('control-ready', { sessionID: msg.sessionID });
        return;
      }
      if (msg?.type === 'ws-error') {
        onLog?.('control-error', { error: msg.error || '', code: msg.code || '' });
        try {
          controlWs?.close();
        } catch {}
        return;
      }
      onText?.(event.data);
    };
    controlWs.onerror = () => {};
    controlWs.onclose = (event) => {
      const clientClose = closedByClient;
      controlWs = null;
      if (clientClose) return;
      onLog?.('control-close', { code: event?.code, reason: event?.reason });
    };
  }

  function checkHeartbeat() {
    if (closedByClient || !ws || ws.readyState !== 1 || !ready || !lastMessageAt) return;
    const idleMs = performance.now() - lastMessageAt;
    if (idleMs < 8000) return;
    onLog?.('heartbeat-timeout', {
      idleMs: Math.round(idleMs),
      framesReceived: stats.framesReceived,
      framesDecoded: stats.framesDecoded,
    });
    closedByClient = true;
    teardownSocket(ws);
    ws = null;
    teardownSocket(controlWs);
    controlWs = null;
    dispatch('close');
    onState?.('failed');
  }

  function close() {
    closedByClient = true;
    if (heartbeatTimer) {
      clearInterval(heartbeatTimer);
      heartbeatTimer = 0;
    }
    if (lowTimer) {
      clearTimeout(lowTimer);
      lowTimer = 0;
    }
    ackQueue.length = 0;
    try {
      decoder?.close?.();
    } catch {}
    decoder = null;
    try {
      stream.getTracks().forEach((track) => track.stop());
    } catch {}
    teardownSocket(ws);
    ws = null;
    teardownSocket(controlWs);
    controlWs = null;
    dispatch('close');
  }

  function sendRaw(text) {
    const sock = activeSocket();
    if (!sock) return false;
    sock.send(text);
    return true;
  }

  ws = new WebSocket(url);
  ws.binaryType = 'arraybuffer';
  ws.onopen = () => {
    onLog?.('open', { url });
    dispatch('open');
    ws.send(JSON.stringify({ type: 'ws-offer', ...offer }));
    heartbeatTimer = setInterval(checkHeartbeat, 2000);
  };
  ws.onmessage = (event) => {
    lastMessageAt = performance.now();
    if (typeof event.data === 'string') {
      let msg = null;
      if (event.data.startsWith('{')) {
        try {
          msg = JSON.parse(event.data);
        } catch {}
      }
      if (msg?.type === 'ws-ready') {
        ready = true;
        lastMessageAt = performance.now();
        if (Number.isFinite(msg.width) && msg.width > 0 && Number.isFinite(msg.height) && msg.height > 0) {
          streamDims = { width: Math.round(msg.width), height: Math.round(msg.height) };
        }
        onLog?.('ready', {
          sessionID: msg.sessionID,
          targetBitrate: msg.targetBitrate,
          fps: msg.fps,
          width: msg.width,
          height: msg.height,
        });
        openControl(msg.sessionID);
        onReady?.(msg);
        onState?.('connected');
        return;
      }
      if (msg?.type === 'ws-error') {
        onLog?.('server-error', { error: msg.error || '', code: msg.code || '' });
        const error = new Error(msg.error || 'WebSocket session failed');
        if (msg.code) error.code = msg.code;
        if (/auth/i.test(msg.error || '')) {
          error.status = 401;
          error.authRequired = true;
        }
        onError?.(error);
        return;
      }
      onText?.(event.data);
      return;
    }
    if (event.data instanceof ArrayBuffer) {
      handleBinary(event.data);
    } else if (event.data instanceof Blob) {
      event.data.arrayBuffer().then(handleBinary, () => {});
    }
  };
  ws.onerror = () => {};
  ws.onclose = (event) => {
    if (closedByClient) return;
    onLog?.('close', {
      code: event?.code,
      reason: event?.reason,
      wasClean: event?.wasClean,
      framesReceived: stats.framesReceived,
      framesDecoded: stats.framesDecoded,
      framesDropped: stats.framesDropped,
      bytesReceived: stats.bytesReceived,
      acksSent: stats.acksSent,
    });
    teardownSocket(controlWs);
    controlWs = null;
    dispatch('close');
    onState?.('failed');
  };

  return {
    channel,
    stream,
    sendRaw,
    close,
    getStats: () => ({ ...stats, now: performance.now() }),
    get firstFrame() {
      return firstFrame;
    },
    get ready() {
      return ready;
    },
  };
}
