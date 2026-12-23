const DEFAULT_STUN_URLS = [
  'stun:stun.nextcloud.com:443',
  'stun:162.159.207.0:3478',
];
const GATHER_TIMEOUT_MS = 4500;
const PARALLEL_COUNT = 3;

const $ = (id) => document.getElementById(id);
const state = {
  activePc: null,
  attempt: 0,
  history: [],
  lastPublicKey: null,
  running: false,
  hostPc: null,
  hostChannel: null,
  hostSessionId: null,
  hostBusy: false,
};

function log(message) {
  const line = `${new Date().toISOString().slice(11, 23)} ${message}`;
  const el = $('log');
  el.textContent = (el.textContent ? el.textContent + '\n' : '') + line;
  el.scrollTop = el.scrollHeight;
}

function isIpLiteral(host) {
  const bare = host.startsWith('[') && host.endsWith(']') ? host.slice(1, -1) : host;
  if (/^(?:\d{1,3}\.){3}\d{1,3}$/.test(bare)) {
    return bare.split('.').every((part) => Number(part) <= 255);
  }
  if (!bare.includes(':') || !/^[0-9a-f:.]+$/i.test(bare)) return false;
  try {
    return new URL(`http://[${bare}]/`).hostname.startsWith('[');
  } catch {
    return false;
  }
}

async function loadIceServers() {
  try {
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), 2000);
    try {
      const response = await fetch('/derpmap.json', { cache: 'no-store', signal: controller.signal });
      if (response.ok) {
        const map = await response.json();
        const urls = new Map();
        for (const region of Object.values(map?.Regions || {})) {
          for (const node of region?.Nodes || []) {
            const host = typeof node?.HostName === 'string' ? node.HostName.trim() : '';
            const port = Number(node?.STUNPort);
            if (!host || !isIpLiteral(host) || !Number.isInteger(port) || port <= 0 || port > 65535) continue;
            const hostPart = host.includes(':') && !host.startsWith('[') ? `[${host}]` : host;
            const url = `stun:${hostPart}:${port}`;
            if (!urls.size) urls.set(url, { urls: url });
          }
        }
        if (urls.size) return [...urls.values()];
      }
    } finally {
      clearTimeout(timer);
    }
  } catch {}
  return DEFAULT_STUN_URLS.map((urls) => ({ urls }));
}

function parseCandidates(sdp) {
  const out = [];
  for (const line of String(sdp || '').split('\r\n')) {
    if (!line.startsWith('a=candidate:')) continue;
    const parts = line.slice(12).split(/\s+/);
    if (parts.length < 8) continue;
    const port = Number(parts[5]);
    if (!Number.isInteger(port) || port <= 0 || port > 65535) continue;
    const typeIdx = parts.indexOf('typ');
    if (typeIdx < 0 || !parts[typeIdx + 1]) continue;
    out.push({
      foundation: parts[0],
      component: Number(parts[1]) || 0,
      transport: (parts[2] || '').toLowerCase(),
      priority: Number(parts[3]) || 0,
      ip: parts[4],
      port,
      type: parts[typeIdx + 1].toLowerCase(),
      raw: line,
    });
  }
  return out;
}

function analyze(candidates) {
  const srflx = candidates.filter((c) => c.type === 'srflx' && c.component === 1);
  const host = candidates.filter((c) => c.type === 'host' && c.component === 1);
  const byIp = new Map();
  for (const c of srflx) {
    if (c.transport !== 'udp') continue;
    const list = byIp.get(c.ip) || [];
    list.push(c);
    byIp.set(c.ip, list);
  }
  const predictions = [];
  const seenPredictions = new Set();
  for (const [ip, list] of byIp) {
    if (ip.includes(':')) continue;
    const ports = [...new Set(list.map((c) => c.port))].sort((a, b) => a - b);
    const observed = new Set(ports);
    for (const port of ports) {
      for (const delta of [1, 2]) {
        const predicted = port + delta;
        const key = `${ip}:${predicted}`;
        if (predicted > 65535 || observed.has(predicted) || seenPredictions.has(key)) continue;
        seenPredictions.add(key);
        predictions.push({ ip, port: predicted, from: [port], diff: delta });
      }
    }
  }
  return { srflx, host, predictions };
}

function uniqueSrflx(srflx) {
  const seen = new Set();
  const out = [];
  for (const c of srflx) {
    const key = `${c.ip}|${c.port}`;
    if (seen.has(key)) continue;
    seen.add(key);
    out.push(c);
  }
  return out;
}

function formatSrflx(srflx) {
  const list = uniqueSrflx(srflx);
  return list.length ? list.map((c) => `${c.ip}:${c.port}`).join(', ') : 'none';
}

function publicKeys(srflx) {
  return uniqueSrflx(srflx).map((c) => `${c.ip}:${c.port}`).sort();
}

function sameList(a, b) {
  return a.length === b.length && a.every((v, i) => v === b[i]);
}

function renderCandidates(container, items, emptyText, render) {
  container.textContent = '';
  if (!items.length) {
    const li = document.createElement('li');
    li.className = 'empty';
    li.textContent = emptyText;
    container.append(li);
    return;
  }
  for (const item of items) {
    const li = document.createElement('li');
    const tag = document.createElement('span');
    tag.className = 'tag';
    tag.textContent = item.type || '';
    li.append(tag, document.createTextNode(render(item)));
    container.append(li);
  }
}

function waitForIce(pc, timeoutMs, restart = false) {
  return new Promise((resolve) => {
    let done = false;
    const finish = () => {
      if (done) return;
      done = true;
      clearTimeout(timer);
      pc.removeEventListener('icecandidate', onCandidate);
      pc.removeEventListener('icegatheringstatechange', onState);
      resolve();
    };
    const onCandidate = (event) => {
      if (!event.candidate) finish();
    };
    const onState = () => {
      if (pc.iceGatheringState === 'complete') finish();
    };
    const timer = setTimeout(finish, timeoutMs);
    pc.addEventListener('icecandidate', onCandidate);
    pc.addEventListener('icegatheringstatechange', onState);
    if (!restart && pc.iceGatheringState === 'complete') finish();
  });
}

async function gather(iceServers, timeoutMs = GATHER_TIMEOUT_MS, existingPc = null) {
  const started = performance.now();
  const pc = existingPc || new RTCPeerConnection({ iceServers, bundlePolicy: 'max-bundle' });
  if (!existingPc) pc.createDataChannel('demo');
  const iceDone = waitForIce(pc, timeoutMs, Boolean(existingPc));
  const offer = await pc.createOffer({ iceRestart: Boolean(existingPc) });
  await pc.setLocalDescription(offer);
  await iceDone;
  const candidates = parseCandidates(pc.localDescription?.sdp || '');
  return { pc, candidates, elapsedMs: Math.round(performance.now() - started) };
}

function addNextPortCandidates(sdp) {
  const candidates = parseCandidates(sdp);
  const srflx = uniqueSrflx(candidates.filter(
    (c) => c.type === 'srflx' && c.component === 1 && c.transport === 'udp' && !c.ip.includes(':'),
  ));
  if (!srflx.length) return { sdp, additions: [] };
  const lines = sdp.split('\r\n');
  const existing = new Set(candidates.map((c) => `${c.ip}:${c.port}`));
  const templateIndex = lines.findIndex((line) => line === srflx[0].raw);
  if (templateIndex < 0) return { sdp, additions: [] };
  const templateParts = srflx[0].raw.slice(12).split(/\s+/);
  const additions = [];
  for (const candidate of srflx) {
    for (const delta of [1, 2]) {
      const port = candidate.port + delta;
      const key = `${candidate.ip}:${port}`;
      if (port > 65535 || existing.has(key)) continue;
      existing.add(key);
      additions.push({ ip: candidate.ip, port, from: candidate.port, delta });
    }
  }
  const extraLines = additions.map((add, index) => {
    const parts = [...templateParts];
    parts[0] = `${parts[0]}p${add.delta}${index}`;
    parts[5] = String(add.port);
    return `a=candidate:${parts.join(' ')}`;
  });
  lines.splice(templateIndex + 1, 0, ...extraLines);
  return { sdp: lines.join('\r\n'), additions };
}

function hostStep(text, stateClass = '') {
  const li = document.createElement('li');
  li.textContent = text;
  if (stateClass) li.style.color = stateClass;
  $('hostSteps').append(li);
}

function clearHostSteps() {
  $('hostSteps').textContent = '';
}

function closeHostTest() {
  if (state.hostChannel) {
    try { state.hostChannel.close(); } catch {}
    state.hostChannel = null;
  }
  if (state.hostPc) {
    try { state.hostPc.close(); } catch {}
    state.hostPc = null;
  }
  if (state.hostSessionId) {
    const id = state.hostSessionId;
    state.hostSessionId = null;
    fetch('/api/sessions/' + encodeURIComponent(id), { method: 'DELETE', keepalive: true }).catch(() => {});
  }
}

function waitForDataChannel(pc, channel, timeoutMs = 12000) {
  return new Promise((resolve, reject) => {
    let done = false;
    const finish = (error) => {
      if (done) return;
      done = true;
      clearTimeout(timer);
      pc.removeEventListener('connectionstatechange', onState);
      pc.removeEventListener('iceconnectionstatechange', onIce);
      channel.removeEventListener('open', onOpen);
      channel.removeEventListener('error', onError);
      if (error) reject(error);
      else resolve();
    };
    const onOpen = () => finish(null);
    const onError = () => finish(new Error('Data channel error'));
    const onState = () => {
      if (pc.connectionState === 'failed' || pc.connectionState === 'closed') {
        finish(new Error(`PeerConnection ${pc.connectionState} (ice=${pc.iceConnectionState})`));
      }
    };
    const onIce = () => {
      if (pc.iceConnectionState === 'failed') {
        finish(new Error(`ICE failed (conn=${pc.connectionState})`));
      }
    };
    const timer = setTimeout(() => {
      finish(new Error(`Timed out (conn=${pc.connectionState} ice=${pc.iceConnectionState} dc=${channel.readyState})`));
    }, timeoutMs);
    channel.addEventListener('open', onOpen);
    channel.addEventListener('error', onError);
    pc.addEventListener('connectionstatechange', onState);
    pc.addEventListener('iceconnectionstatechange', onIce);
    if (channel.readyState === 'open') finish(null);
  });
}

async function runHostTest() {
  if (state.hostBusy) return;
  state.hostBusy = true;
  $('btnHost').disabled = true;
  $('hostTag').textContent = 'connecting';
  $('hostTag').className = 'pill warn';
  $('hostSummary').textContent = 'Preparing host WebRTC offer...';
  clearHostSteps();
  closeHostTest();
  try {
    const statusResponse = await fetch('/api/status', { cache: 'no-store' });
    if (!statusResponse.ok) throw new Error(`status HTTP ${statusResponse.status}`);
    const hostStatus = await statusResponse.json();
    const display = (hostStatus.displays || []).find((d) => d.primary) || (hostStatus.displays || [])[0];
    if (!display) throw new Error('No display in /api/status');
    hostStep(`host: ${hostStatus.name || 'unknown'} · display ${display.id}`);
    const iceServers = await loadIceServers();
    const pc = new RTCPeerConnection({ iceServers, bundlePolicy: 'max-bundle' });
    state.hostPc = pc;
    const channel = pc.createDataChannel('input', { ordered: true });
    state.hostChannel = channel;
    channel.onmessage = (event) => {
      const text = typeof event.data === 'string' ? event.data : `binary ${event.data?.byteLength || 0}B`;
      hostStep(`recv: ${text.slice(0, 120)}`);
      log(`host recv: ${text.slice(0, 200)}`);
    };
    channel.onclose = () => hostStep('data channel closed');
    pc.addEventListener('iceconnectionstatechange', () => {
      hostStep(`ice: ${pc.iceConnectionState}`);
      log(`host ice=${pc.iceConnectionState} conn=${pc.connectionState}`);
    });
    pc.addEventListener('connectionstatechange', () => {
      hostStep(`conn: ${pc.connectionState}`);
      log(`host conn=${pc.connectionState}`);
    });
    pc.addTransceiver('video', { direction: 'recvonly' });
    const iceDone = waitForIce(pc, 5000);
    const offer = await pc.createOffer();
    await pc.setLocalDescription(offer);
    await iceDone;
    const localSdp = pc.localDescription?.sdp || '';
    const gathered = parseCandidates(localSdp);
    const info = analyze(gathered);
    const unique = uniqueSrflx(info.srflx);
    hostStep(`gathered srflx: ${formatSrflx(info.srflx)}`);
    if (info.predictions.length) {
      hostStep(`predicted: ${info.predictions.map((p) => `${p.ip}:${p.port}`).join(', ')}`);
    }
    const predicted = addNextPortCandidates(localSdp);
    if (predicted.additions.length) {
      hostStep(`offer +predicted: ${predicted.additions.map((p) => `${p.ip}:${p.port}`).join(', ')}`);
    }
    const response = await fetch('/api/offer?stun=1', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        sdp: predicted.sdp,
        displayID: display.id,
        fps: 30,
        audio: false,
        showCursor: false,
        maxBitrateMbps: 3,
        codec: 'H264',
      }),
    });
    const body = await response.json().catch(() => ({}));
    if (!response.ok) throw new Error(body.error || `offer HTTP ${response.status}`);
    state.hostSessionId = body.sessionID || null;
    hostStep(`offer 200 · session ${body.sessionID || '?'}`);
    await pc.setRemoteDescription({ type: 'answer', sdp: body.sdp });
    hostStep(`answer set · conn=${pc.connectionState} ice=${pc.iceConnectionState}`);
    await waitForDataChannel(pc, channel);
    hostStep('data channel OPEN');
    try {
      channel.send('request-keyframe');
    } catch {}
    const tag = 'connected';
    $('hostTag').textContent = tag;
    $('hostTag').className = 'pill ok';
    $('hostSummary').textContent = `Connected via ${unique[0] ? `${unique[0].ip}:${unique[0].port}` : 'observed candidate'} · channel readyState=${channel.readyState}`;
    log(`host data channel open session=${state.hostSessionId}`);
    if (state.hostSessionId) {
      const entry = nextAttempt('host');
      const keys = publicKeys(info.srflx);
      entry.stable = state.lastPublicKey && keys.length ? sameList(state.lastPublicKey, keys) : null;
      state.history.push({ ...entry, keys, predicted: info.predictions, elapsedMs: info.elapsedMs });
      renderHistory();
    }
  } catch (error) {
    const message = error?.message || String(error);
    hostStep(`FAILED: ${message}`, '#f87171');
    $('hostTag').textContent = 'failed';
    $('hostTag').className = 'pill bad';
    $('hostSummary').textContent = message;
    log(`host test failed: ${message}`);
  } finally {
    state.hostBusy = false;
    $('btnHost').disabled = false;
  }
}

function renderResult(kind, info, historyEntry = null) {
  const unique = uniqueSrflx(info.srflx);
  const keys = publicKeys(info.srflx);
  const first = unique[0];
  $('publicAddr').textContent = first ? `${first.ip}:${first.port}` : 'none';
  $('predictedPort').textContent = info.predictions.length
    ? info.predictions.map((p) => `${p.ip}:${p.port}`).join(', ')
    : 'none';
  $('gatherMs').textContent = `${info.elapsedMs} ms`;
  const same = state.lastPublicKey && state.lastPublicKey.length && keys.length
    ? sameList(state.lastPublicKey, keys)
    : null;
  $('sameAsPrev').textContent = same === null ? '—' : same ? 'yes' : 'no';
  $('resultTag').textContent = kind;
  $('resultTag').className = `pill ${same === true ? 'ok' : same === false ? 'warn' : ''}`;
  renderCandidates($('srflxList'), unique, 'No srflx candidate gathered', (c) => `${c.ip}:${c.port}`);
  renderCandidates($('hostList'), info.host, 'No host candidate', (c) => `${c.ip}:${c.port}`);
  if (keys.length) state.lastPublicKey = keys;
  if (historyEntry) {
    state.history.push({ ...historyEntry, keys, predicted: info.predictions, elapsedMs: info.elapsedMs });
    renderHistory();
  }
}

function renderHistory() {
  const tbody = $('history');
  tbody.textContent = '';
  for (const row of [...state.history].reverse()) {
    const tr = document.createElement('tr');
    const cells = [
      row.id,
      row.time,
      row.kind,
      row.keys.join(', ') || 'none',
      row.predicted.length ? row.predicted.map((p) => `${p.ip}:${p.port}`).join(', ') : 'none',
      row.stable === null ? '—' : row.stable ? 'yes' : 'no',
    ];
    for (const value of cells) {
      const td = document.createElement('td');
      const text = String(value);
      if (text.includes(':')) td.className = 'mono';
      td.textContent = text;
      tr.append(td);
    }
    tbody.append(tr);
  }
}

function nextAttempt(kind) {
  state.attempt += 1;
  return {
    id: state.attempt,
    kind,
    time: new Date().toLocaleTimeString(),
  };
}

function setBusy(busy) {
  state.running = busy;
  $('btnNew').disabled = busy;
  $('btnParallel').disabled = busy;
  $('btnRestart').disabled = busy || !state.activePc || state.activePc.connectionState === 'closed';
}

function closeActive() {
  if (state.activePc) {
    try { state.activePc.close(); } catch {}
    state.activePc = null;
  }
  setBusy(false);
}

async function runNewConnection() {
  if (state.running) return;
  closeActive();
  setBusy(true);
  const iceServers = await loadIceServers();
  try {
    log(`new connection with ${iceServers.map((s) => s.urls).join(', ')}`);
    const { pc, candidates, elapsedMs } = await gather(iceServers);
    state.activePc = pc;
    const info = { ...analyze(candidates), elapsedMs };
    const entry = nextAttempt('new');
    const prev = state.lastPublicKey;
    const keys = publicKeys(info.srflx);
    entry.stable = prev && keys.length ? sameList(prev, keys) : null;
    renderResult('new', info, entry);
    log(`new: srflx=${formatSrflx(info.srflx)} predicted=${info.predictions.length ? info.predictions.map((p) => `${p.ip}:${p.port}`).join(', ') : 'none'} (${elapsedMs}ms)`);
  } catch (error) {
    log(`new failed: ${error?.message || error}`);
    $('resultTag').textContent = 'error';
    $('resultTag').className = 'pill bad';
  } finally {
    setBusy(false);
  }
}

async function runIceRestart() {
  if (state.running || !state.activePc) return;
  setBusy(true);
  const iceServers = await loadIceServers();
  try {
    log('ICE restart on existing RTCPeerConnection');
    const { pc, candidates, elapsedMs } = await gather(iceServers, GATHER_TIMEOUT_MS, state.activePc);
    state.activePc = pc;
    const info = { ...analyze(candidates), elapsedMs };
    const entry = nextAttempt('restart');
    const prev = state.lastPublicKey;
    const keys = publicKeys(info.srflx);
    entry.stable = prev && keys.length ? sameList(prev, keys) : null;
    renderResult('restart', info, entry);
    log(`restart: srflx=${formatSrflx(info.srflx)} predicted=${info.predictions.length ? info.predictions.map((p) => `${p.ip}:${p.port}`).join(', ') : 'none'} (${elapsedMs}ms)`);
  } catch (error) {
    log(`restart failed: ${error?.message || error}`);
  } finally {
    setBusy(false);
  }
}

async function runParallel() {
  if (state.running) return;
  setBusy(true);
  const iceServers = await loadIceServers();
  $('parallelTag').textContent = 'running';
  $('parallelTag').className = 'pill warn';
  try {
    log(`parallel probes: ${PARALLEL_COUNT}`);
    const results = await Promise.all(
      Array.from({ length: PARALLEL_COUNT }, () => gather(iceServers).catch((error) => ({ error }))),
    );
    const rows = [];
    for (let i = 0; i < results.length; i++) {
      const result = results[i];
      if (result.error || !result.pc) {
        rows.push({ index: i + 1, error: result.error?.message || 'failed' });
        continue;
      }
      const info = { ...analyze(result.candidates), elapsedMs: result.elapsedMs };
      const unique = uniqueSrflx(info.srflx);
      const primary = unique[0] || null;
      rows.push({ index: i + 1, primary, info });
      const entry = nextAttempt(`p${i + 1}`);
      try { result.pc.close(); } catch {}
      const prev = state.lastPublicKey;
      const keys = publicKeys(info.srflx);
      entry.stable = prev && keys.length ? sameList(prev, keys) : null;
      state.history.push({ ...entry, keys, predicted: info.predictions, elapsedMs: info.elapsedMs });
      if (i === 0) renderResult('parallel', info, null);
    }
    renderHistory();
    const ports = rows.filter((r) => r.primary).map((r) => r.primary.port).sort((a, b) => a - b);
    const deltas = [];
    for (let i = 1; i < ports.length; i++) deltas.push(ports[i] - ports[i - 1]);
    const sequential = ports.length >= 2 && deltas.every((d) => d >= 1 && d <= 2 && d === deltas[0]);
    const predictedNext = sequential ? ports[ports.length - 1] + deltas[0] : null;
    $('parallelSummary').textContent = ports.length
      ? `Ports: ${ports.join(', ')}${deltas.length ? ` · deltas: ${deltas.join(', ')}` : ''} · ${sequential ? `sequential (next ~${predictedNext})` : 'not sequential'}`
      : 'No public ports gathered';
    $('parallelTag').textContent = sequential ? 'sequential' : ports.length ? 'random/mixed' : 'none';
    $('parallelTag').className = `pill ${sequential ? 'ok' : ports.length ? 'warn' : 'bad'}`;
    const list = $('parallelList');
    list.textContent = '';
    for (const row of rows) {
      const li = document.createElement('li');
      if (row.error) {
        li.textContent = `probe ${row.index}: error ${row.error}`;
      } else {
        li.textContent = `probe ${row.index}: ${formatSrflx(row.info.srflx)} (${row.info.elapsedMs}ms)`;
      }
      list.append(li);
    }
    log(`parallel: ports=${ports.join(', ') || 'none'} sequential=${sequential}${predictedNext ? ` next~${predictedNext}` : ''}`);
  } catch (error) {
    log(`parallel failed: ${error?.message || error}`);
  } finally {
    $('btnParallel').disabled = false;
    setBusy(false);
  }
}

function copyReport() {
  const lines = [
    `STUN Stable Port Demo`,
    `UA: ${navigator.userAgent}`,
    `Time: ${new Date().toISOString()}`,
    `Public: ${$('publicAddr').textContent}`,
    `Predicted: ${$('predictedPort').textContent}`,
    `Parallel: ${$('parallelSummary').textContent}`,
    '',
    ...state.history.map((r) => `#${r.id} ${r.time} ${r.kind} srflx=[${r.keys.join(', ')}] predicted=[${r.predicted.map((p) => `${p.ip}:${p.port}`).join(', ')}] stable=${r.stable}`),
  ];
  const text = lines.join('\n');
  if (navigator.clipboard?.writeText) {
    navigator.clipboard.writeText(text).then(() => log('report copied'), () => log('copy failed'));
  } else {
    log('clipboard unavailable');
  }
}

function setPill(id, text, cls = '') {
  const el = $(id);
  el.textContent = text;
  el.className = `pill ${cls}`;
}

async function init() {
  $('ua').textContent = navigator.userAgent;
  const secure = window.isSecureContext;
  setPill('secureState', secure ? 'secure context' : 'insecure context', secure ? 'ok' : 'bad');
  const iceServers = await loadIceServers();
  const servers = $('servers');
  for (const server of iceServers) {
    const row = document.createElement('div');
    row.textContent = server.urls;
    servers.append(row);
  }
  $('btnNew').addEventListener('click', runNewConnection);
  $('btnRestart').addEventListener('click', runIceRestart);
  $('btnParallel').addEventListener('click', runParallel);
  $('btnHost').addEventListener('click', runHostTest);
  $('btnCopy').addEventListener('click', copyReport);
  $('btnClearLog').addEventListener('click', () => { $('log').textContent = ''; });
  log(`ready · WebRTC=${typeof RTCPeerConnection === 'function'} · secure=${secure}`);
  await runNewConnection();
}

init();
