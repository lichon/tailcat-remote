// WebSocket fallback transport: H.264 Annex-B frames from the host decoded with
// WebCodecs, rendered to a canvas stream that feeds the existing <video> element.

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
  let hostBps = 0;
  const maxBps = Math.max(400000, Math.round((Number(offer?.maxBitrateMbps) || 3) * 1000000));
  let lastDropped = 0;
  let feedbackTimer = 0;
  let heartbeatTimer = 0;
  let lastMessageAt = 0;
  let lastDecodeError = '';
  let decoderConfigured = false;
  let configuredCodec = '';
  let configuredDescription = 0;
  let configuredMode = '';
  let decodeMode = 0;
  let streamDims = { width: 0, height: 0 };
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

  function pumpLow() {
    if (lowTimer) return;
    lowTimer = setTimeout(() => {
      lowTimer = 0;
      if (!ws || ws.readyState !== 1) return;
      if (ws.bufferedAmount <= channel.bufferedAmountLowThreshold) {
        channel.onbufferedamountlow?.();
      } else {
        pumpLow();
      }
    }, 8);
  }

  const channel = {
    get readyState() {
      if (!ws) return 'closed';
      if (ws.readyState === 1) return 'open';
      return ws.readyState === 0 ? 'connecting' : 'closed';
    },
    get bufferedAmount() {
      return ws?.bufferedAmount || 0;
    },
    bufferedAmountLowThreshold: 0,
    onbufferedamountlow: null,
    send(data) {
      if (!ws || ws.readyState !== 1) throw new Error('WebSocket is not open');
      ws.send(data);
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

  function decodeFrame(payload, timestamp, isKey) {
    const nals = splitAnnexB(payload);
    if (!nals.length) return;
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
    if (!kept.length || !sps || !pps) return;
    const codec = codecString(sps);
    const modeName = DECODE_MODES[decodeMode];
    stats.decodeMode = modeName;
    stats.width = streamDims.width;
    stats.height = streamDims.height;
    const needsNew = !decoder || decoder.state === 'closed';
    if (needsNew) {
      createDecoder();
      if (!decoder) return;
      decoderConfig = makeDecoderConfig(codec);
      configureDecoder();
      if (!decoder) return;
      dropUntilKey = false;
    } else if (!decoderConfig || configuredMode !== modeName || decoderConfig.codec !== codec) {
      decoderConfig = makeDecoderConfig(codec);
      configureDecoder();
      if (!decoder) return;
      dropUntilKey = false;
    }
    stats.decoderState = decoder.state;
    stats.queueSize = decoder.decodeQueueSize;
    stats.codec = codec;
    stats.configured = decoderConfigured;
    if (dropUntilKey) {
      if (!key) {
        stats.framesDropped++;
        return;
      }
      dropUntilKey = false;
      try {
        decoder.reset();
        decoder.configure(decoderConfig);
        configuredMode = modeName;
        decoderConfigured = true;
      } catch (err) {
        handleDecodeError(err, 'reset');
        return;
      }
    }
    stats.decoderState = decoder.state;
    stats.queueSize = decoder.decodeQueueSize;
    if (decoder.decodeQueueSize > 12) {
      stats.framesDropped++;
      if (!key) {
        dropUntilKey = true;
        return;
      }
      try {
        decoder.reset();
        decoder.configure(decoderConfig);
        configuredMode = modeName;
        decoderConfigured = true;
      } catch (err) {
        handleDecodeError(err, 'queue-reset');
        return;
      }
    }
    const data = buildChunkData(key, kept);
    if (timestamp <= lastTs) timestamp = lastTs + 1;
    lastTs = timestamp;
    const chunk = new EncodedVideoChunk({ type: key ? 'key' : 'delta', timestamp, data });
    try {
      decoder.decode(chunk);
    } catch (err) {
      handleDecodeError(err, 'decode-throw');
    }
  }

  function handleBinary(buffer) {
    const bytes = new Uint8Array(buffer);
    stats.bytesReceived += bytes.byteLength;
    if (bytes.byteLength < 10) return;
    const flags = bytes[0];
    const view = new DataView(bytes.buffer, bytes.byteOffset + 1, 8);
    const timestamp = Number(view.getBigUint64(0, true));
    stats.framesReceived++;
    decodeFrame(bytes.subarray(9), timestamp, (flags & 1) !== 0);
  }

  function sendBitrateFeedback() {
    if (!ws || ws.readyState !== 1 || !ready || !hostBps) return;
    const queue = decoder?.decodeQueueSize || 0;
    const dropped = stats.framesDropped - lastDropped;
    lastDropped = stats.framesDropped;
    let next = hostBps;
    if (queue > 10 || dropped > 0) next = Math.max(400000, Math.round(hostBps * 0.75));
    else if (queue <= 2 && hostBps < maxBps) next = Math.min(maxBps, Math.round(hostBps * 1.15));
    next = Math.min(maxBps, Math.max(400000, next));
    if (next !== hostBps) {
      hostBps = next;
      onLog?.('bitrate', { bps: hostBps, queue, dropped });
      ws.send(JSON.stringify({ type: 'ws-bitrate', bps: hostBps }));
    }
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
    try {
      ws.onopen = null;
      ws.onmessage = null;
      ws.onerror = null;
      ws.onclose = null;
      ws.close();
    } catch {}
    ws = null;
    dispatch('close');
    onState?.('failed');
  }

  function close() {
    closedByClient = true;
    if (heartbeatTimer) {
      clearInterval(heartbeatTimer);
      heartbeatTimer = 0;
    }
    if (feedbackTimer) {
      clearInterval(feedbackTimer);
      feedbackTimer = 0;
    }
    if (lowTimer) {
      clearTimeout(lowTimer);
      lowTimer = 0;
    }
    try {
      decoder?.close?.();
    } catch {}
    decoder = null;
    try {
      stream.getTracks().forEach((track) => track.stop());
    } catch {}
    if (ws) {
      ws.onopen = null;
      ws.onmessage = null;
      ws.onerror = null;
      ws.onclose = null;
      try {
        ws.close();
      } catch {}
      ws = null;
    }
    dispatch('close');
  }

  function sendRaw(text) {
    if (!ws || ws.readyState !== 1) return false;
    ws.send(text);
    return true;
  }

  ws = new WebSocket(url);
  ws.binaryType = 'arraybuffer';
  ws.onopen = () => {
    onLog?.('open', { url });
    dispatch('open');
    ws.send(JSON.stringify({ type: 'ws-offer', ...offer }));
    feedbackTimer = setInterval(sendBitrateFeedback, 750);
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
        if (Number.isFinite(msg.targetBitrate) && msg.targetBitrate > 0) hostBps = msg.targetBitrate;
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
    });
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
