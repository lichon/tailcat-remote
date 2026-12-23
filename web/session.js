import { createJitterBufferController, setViewerOffer, supportsEfficientHEVC } from './codec.js?v=14';
import { api } from './api.js?v=14';
import { t } from './i18n.js?v=14';
import { inputSender } from './input.js?v=14';
import { createWsTransport } from './ws-transport.js?v=14';
import {
  $,
  clearCompletedUpdateVersion,
  clearSlowConnect,
  completedUpdateVersion,
  hostUpdating,
  receiveHostUpdate,
  resetRemoteCursor,
  setTouchCursorShape,
  showAuth,
  showConnection,
  startSlowConnectDiag,
} from './overlay.js?v=14';

const AUTO_RECONNECT_DELAYS = [250, 500, 1000, 2000, 3500, 5000];
const AUTO_RECONNECT_STEADY_DELAY_MS = 5000;
const AUTO_RECONNECT_MAX_MS = 120000;
const FIRST_CONNECT_TIMEOUT_MS = 15000;
const WS_FALLBACK_FPS = 30;
const WS_FALLBACK_MAX_BITRATE_MBPS = 3;

const DEFAULT_STUN_URLS = [
  'stun:stun.nextcloud.com:443',
  'stun:162.159.207.0:3478',
];

let derpMapPromise = null;

function defaultIceServers() {
  return DEFAULT_STUN_URLS.map((urls) => ({ urls }));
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
  if (!derpMapPromise) {
    derpMapPromise = (async () => {
      const controller = new AbortController();
      const timer = setTimeout(() => controller.abort(), 2000);
      try {
        const response = await fetch('/derpmap.json', { cache: 'no-store', signal: controller.signal });
        if (!response.ok) return defaultIceServers();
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
        return urls.size ? [...urls.values()] : defaultIceServers();
      } catch {
        return defaultIceServers();
      } finally {
        clearTimeout(timer);
      }
    })();
  }
  return derpMapPromise;
}

export function addPredictedSrflxCandidate(sdp) {
  const lines = String(sdp || '').split('\r\n');
  const groups = new Map();
  let section = 0;
  lines.forEach((line, index) => {
    if (line.startsWith('m=')) {
      section++;
      return;
    }
    if (!line.startsWith('a=candidate:')) return;
    const parts = line.slice(12).split(/\s+/);
    if (parts.length < 8) return;
    if (parts[1] !== '1' || parts[2].toLowerCase() !== 'udp') return;
    if (parts[6].toLowerCase() !== 'typ' || parts[7].toLowerCase() !== 'srflx') return;
    if (parts[4].includes(':')) return;
    const port = Number(parts[5]);
    if (!Number.isInteger(port) || port <= 0 || port > 65535) return;
    let group = groups.get(section);
    if (!group) {
      group = { candidates: [], ports: new Map(), insertAt: -1 };
      groups.set(section, group);
    }
    group.candidates.push({ parts, port });
    group.ports.set(port, parts);
    group.insertAt = Math.max(group.insertAt, index + 1);
  });
  if (!groups.size) return lines.join('\r\n');
  for (const group of groups.values()) {
    for (let i = group.insertAt; i < lines.length; i++) {
      if (lines[i].startsWith('m=')) break;
      if (lines[i].startsWith('a=candidate:')) group.insertAt = i + 1;
      else if (lines[i].startsWith('a=end-of-candidates')) {
        group.insertAt = i;
        break;
      }
    }
  }
  const insertions = [];
  for (const group of groups.values()) {
    const observed = new Set(group.ports.keys());
    const extra = [];
    let n = 0;
    for (const [port, template] of group.ports) {
      for (const delta of [1, 2]) {
        const predicted = port + delta;
        if (predicted > 65535 || observed.has(predicted)) continue;
        observed.add(predicted);
        const parts = [...template];
        parts[0] = `${parts[0]}p${delta}${n++}`;
        parts[5] = String(predicted);
        extra.push(`a=candidate:${parts.join(' ')}`);
      }
    }
    if (extra.length) insertions.push({ index: group.insertAt, lines: extra });
  }
  insertions.sort((a, b) => b.index - a.index);
  for (const { index, lines: extra } of insertions) lines.splice(index, 0, ...extra);
  return lines.join('\r\n');
}

function waitForIceGathering(pc, timeoutMs = 2000) {
  if (pc.iceGatheringState === 'complete') return Promise.resolve();
  return new Promise((resolve) => {
    let timer;
    const finish = () => {
      clearTimeout(timer);
      pc.removeEventListener('icegatheringstatechange', onChange);
      resolve();
    };
    const onChange = () => {
      if (pc.iceGatheringState === 'complete') finish();
    };
    timer = setTimeout(finish, timeoutMs);
    pc.addEventListener('icegatheringstatechange', onChange);
  });
}

export function codecName(name) {
  return String(name)
    .replace(/^video\//i, '')
    .replaceAll('.', '')
    .toUpperCase();
}

export function summarizeRtcStats(stats) {
  if (!stats) return null;
  let rxBytes = 0;
  let decFrames = 0;
  let selectedPairId = null;
  let bestPair = null;
  let bestRank = -1;
  const local = new Set();
  const remote = new Set();
  const pairRank = (p) => {
    if (p.selected) return 6;
    if (p.nominated && p.state === 'succeeded') return 5;
    if (p.state === 'succeeded') return 4;
    if (p.nominated) return 3;
    if (p.state === 'in-progress') return 2;
    if (p.state === 'failed') return 1;
    return 0;
  };
  for (const r of stats.values()) {
    if (r.type === 'inbound-rtp' && (r.kind === 'video' || r.mediaType === 'video')) {
      rxBytes = Number(r.bytesReceived || 0);
      decFrames = Number(r.framesDecoded || 0);
    } else if (r.type === 'transport' && r.selectedCandidatePairId) {
      selectedPairId = r.selectedCandidatePairId;
    } else if (r.type === 'candidate-pair') {
      const rank = pairRank(r);
      if (rank > bestRank) {
        bestRank = rank;
        bestPair = r;
      }
    } else if (r.type === 'local-candidate') {
      local.add(`${r.candidateType || '?'}/${r.protocol || '?'}`);
    } else if (r.type === 'remote-candidate') {
      remote.add(`${r.candidateType || '?'}/${r.protocol || '?'}`);
    }
  }
  const pair = (selectedPairId && stats.get?.(selectedPairId)) || bestPair;
  let pairStr = 'none';
  if (pair) {
    const lc = pair.localCandidateId ? stats.get?.(pair.localCandidateId) : null;
    const rc = pair.remoteCandidateId ? stats.get?.(pair.remoteCandidateId) : null;
    const proto = lc?.protocol || rc?.protocol || '?';
    pairStr = `${pair.state || 'unknown'}(${lc?.candidateType || '?'}->${rc?.candidateType || '?'},${proto})`;
  }
  return [
    `rxBytes=${rxBytes}`,
    `decFrames=${decFrames}`,
    `pair=${pairStr}`,
    `local=${local.size ? [...local].join('+') : 'none'}`,
    `remote=${remote.size ? [...remote].join('+') : 'none'}`,
  ].join(', ');
}

export function recordRtcStats(stats, pc = current?.pc) {
  const summary = summarizeRtcStats(stats);
  if (summary && (!current || current.pc === pc)) lastRtcStats = summary;
  return summary;
}

export async function snapshotRtcStats(pc = current?.pc, timeoutMs = 250) {
  if (!pc || pc.connectionState === 'closed') return lastRtcStats;
  let timer;
  try {
    const stats = await Promise.race([
      pc.getStats(),
      new Promise((resolve) => { timer = setTimeout(() => resolve(null), timeoutMs); }),
    ]);
    return (stats ? recordRtcStats(stats, pc) : null) || lastRtcStats;
  } catch {
    return lastRtcStats;
  } finally {
    clearTimeout(timer);
  }
}

export function isHevcDecodeFailure({
  diagBefore,
  diagAfter,
  keyframeRequested,
  codecPref,
  hostSupportsH264,
  alreadyFellBack,
  streamReady,
} = {}) {
  if (!diagBefore || !diagAfter) return false;
  return (
    codecPref === 'auto' &&
    !alreadyFellBack &&
    hostSupportsH264 === true &&
    keyframeRequested === true &&
    /h265|hevc/i.test(diagAfter.codec || '') &&
    !streamReady &&
    diagAfter.framesDecoded === 0 &&
    Math.max(diagBefore.packetsLost || 0, diagAfter.packetsLost || 0) === 0 &&
    (diagAfter.framesReceived || 0) >= 2 &&
    (diagAfter.packetsReceived || 0) >= 30 &&
    (diagAfter.framesReceived || 0) - (diagBefore.framesReceived || 0) >= 2 &&
    (diagAfter.packetsReceived || 0) - (diagBefore.packetsReceived || 0) >= 15
  );
}

export function createHevcFallbackTracker() {
  let zeroDecodeSessions = 0;
  return {
    reset() {
      zeroDecodeSessions = 0;
    },
    get count() {
      return zeroDecodeSessions;
    },
    record(args) {
      zeroDecodeSessions = isHevcDecodeFailure(args) ? zeroDecodeSessions + 1 : 0;
      return zeroDecodeSessions >= 2;
    },
  };
}

export async function readInboundVideoDiag(pc) {
  try {
    const stats = await pc.getStats();
    recordRtcStats(stats, pc);
    for (const report of stats.values()) {
      if (report.type === 'inbound-rtp' && (report.kind === 'video' || report.mediaType === 'video')) {
        const codec = report.codecId ? stats.get?.(report.codecId)?.mimeType || '' : '';
        return {
          framesDecoded: Number(report.framesDecoded || 0),
          framesReceived: Number(report.framesReceived || 0),
          packetsReceived: Number(report.packetsReceived || 0),
          packetsLost: Number(report.packetsLost || 0),
          codec,
        };
      }
    }
  } catch {}
  return null;
}

export let current;
export let lastIceState = 'none';
export let lastConnState = 'none';
export let lastRtcStats = null;
export let clearConnectOverlay;
export let setSuppressAutoReconnect;
export let resetStartupRecovery;
export let resetHevcAutoFallback;
export let claimTab;
export let stopSession;
export let connect;
export let retireOnPageHide;

export function initSession({
  touchViewer,
  getHost,
  getDisplay,
  getPrefs,
  refreshSound,
  scheduleHide,
  onFirstFrame,
  onDisplayChange,
  getInput,
  getTransfer,
}) {
  const video = $('screen');
  const stage = $('stage');
  const panel = $('panel');
  let version = 0;
  let connectOverlayTimer;
  let autoReconnectTimer = null;
  let disconnectTimer = null;
  let connectTimeoutTimer = null;
  let autoReconnectAttempts = 0;
  let autoReconnectStartedAt = 0;
  let pendingReconnect = false;
  let suppressAutoReconnect = false;
  let startupRecoveryAttempts = 0;
  let hevcAutoFallback = false;
  const hevcTracker = createHevcFallbackTracker();
  let foregroundWatchdog = null;
  const transportParam = (() => {
    try {
      return new URLSearchParams(location.search).get('transport');
    } catch {
      return null;
    }
  })();
  let wsFallbackPending = false;
  let wsFallbackMode = false;
  const wsAllowed = () => transportParam !== 'webrtc' && Boolean(getHost()?.wsEnabled);

  function logDiag(tag, data = {}) {
    if (!getHost()?.clientLogs) return;
    try {
      const line = new Date().toISOString() + ' ' + tag + ' ' + JSON.stringify(data);
      console.info('[tr]', line);
      fetch('/api/client-log', {
        method: 'POST',
        headers: { 'Content-Type': 'text/plain' },
        body: line,
        keepalive: true,
      }).catch(() => {});
    } catch {}
  }

  function useWsFallback() {
    if (!wsAllowed()) return false;
    wsFallbackPending = true;
    wsFallbackMode = true;
    return true;
  }

  async function handleHostMessage(session, data) {
    if (session !== current) return;
    if (typeof data === 'string' && data.startsWith('{')) {
      try {
        const msg = JSON.parse(data);
        if (msg?.type === 'host-update-state' && current === session) {
          receiveHostUpdate(msg.update);
          return;
        }
        if (msg?.type === 'direction-switched') {
          session.directionSwitched?.();
          return;
        }
        if (msg?.type === 'sas-result' && current === session) {
          if (msg.ok === false) getTransfer?.()?.showToast(t('sas.requiresUnlock'), 5000);
          return;
        }
        if (msg?.type === 'cursor-embedded' && current === session) {
          stage.classList.toggle('cursor-embedded', !!msg.embedded);
          return;
        }
        if (msg?.type === 'cursor-shape' && current === session && typeof msg.cursor === 'string') {
          const allowed = new Set([
            'default', 'text', 'pointer', 'ew-resize', 'ns-resize', 'nwse-resize',
            'nesw-resize', 'move', 'wait', 'progress', 'crosshair', 'not-allowed', 'grab', 'grabbing',
          ]);
          const nextCursor = allowed.has(msg.cursor) ? msg.cursor : 'default';
          stage.style.cursor = allowed.has(msg.cursor) ? msg.cursor : '';
          setTouchCursorShape(nextCursor);
          return;
        }
        await getTransfer().handleRemoteMessage(msg);
      } catch {
        // Ignore malformed control payload.
      }
      return;
    }
    if (data === 'display-configuration-changed') {
      await session.onDisplayConfigChanged?.();
      return;
    }
    if (data === 'direction-switched') session.directionSwitched?.();
  }

  clearConnectOverlay = () => clearTimeout(connectOverlayTimer);
  function clearConnectTimeout() {
    clearTimeout(connectTimeoutTimer);
    connectTimeoutTimer = null;
  }
  setSuppressAutoReconnect = (value) => { suppressAutoReconnect = value; };
  resetStartupRecovery = () => {
    startupRecoveryAttempts = 0;
    hevcTracker.reset();
  };
  resetHevcAutoFallback = () => {
    hevcAutoFallback = false;
    hevcTracker.reset();
  };

  function clearAutoReconnect(resetAttempts = false) {
    clearTimeout(autoReconnectTimer);
    autoReconnectTimer = null;
    clearTimeout(disconnectTimer);
    disconnectTimer = null;
    pendingReconnect = false;
    if (resetAttempts) {
      autoReconnectAttempts = 0;
      autoReconnectStartedAt = 0;
    }
  }

  function scheduleAutoReconnect(fallbackMessage) {
    if (hostUpdating || suppressAutoReconnect || !getDisplay()) return false;
    clearTimeout(autoReconnectTimer);
    autoReconnectTimer = null;
    clearTimeout(disconnectTimer);
    disconnectTimer = null;
    if (document.visibilityState !== 'visible') {
      pendingReconnect = true;
      return true;
    }
    const now = Date.now();
    if (!autoReconnectStartedAt) autoReconnectStartedAt = now;
    const delay = autoReconnectAttempts < AUTO_RECONNECT_DELAYS.length
      ? AUTO_RECONNECT_DELAYS[autoReconnectAttempts]
      : AUTO_RECONNECT_STEADY_DELAY_MS;
    if (autoReconnectAttempts > 0 && (now - autoReconnectStartedAt) + delay > AUTO_RECONNECT_MAX_MS) {
      clearAutoReconnect(true);
      showConnection(t('conn.lost'), true, {
        context: 'Web Viewer reconnect',
        error: fallbackMessage || 'Auto-reconnect exhausted',
      });
      return false;
    }
    autoReconnectAttempts++;
    logDiag('reconnect-schedule', {
      attempt: autoReconnectAttempts,
      delay,
      preferWs: transportParam === 'ws' || wsFallbackPending,
      message: fallbackMessage || '',
    });
    const host = getHost();
    showConnection(host?.name ? t('conn.connectingTo', { name: host.name }) : t('conn.connecting'), false);
    autoReconnectTimer = setTimeout(() => {
      autoReconnectTimer = null;
      if (!hostUpdating && !suppressAutoReconnect && getDisplay()) connect();
    }, delay);
    return true;
  }

  function clearFirstFrameWatchdog(session, resetAttempts = false) {
    if (session?.firstFrameTimer) {
      clearTimeout(session.firstFrameTimer);
      session.firstFrameTimer = null;
    }
    if (resetAttempts) {
      startupRecoveryAttempts = 0;
      hevcTracker.reset();
    }
  }

  function retire(session, pageExit = false) {
    if (!session) return;
    clearConnectTimeout();
    session.stopJb?.();
    clearFirstFrameWatchdog(session, false);
    session.sendInput?.cancelPending?.();
    if (session === current) getInput().releaseAll({ cancelPaste: true });
    session.pc.close();
    if (session.id) {
      const path = '/api/sessions/' + encodeURIComponent(session.id);
      fetch(path, { method: 'DELETE', keepalive: pageExit }).catch(() => {});
    }
  }

  stopSession = () => {
    wsFallbackMode = false;
    clearSlowConnect();
    clearConnectTimeout();
    clearAutoReconnect(true);
    clearFirstFrameWatchdog(current, true);
    ++version;
    clearTimeout(connectOverlayTimer);
    retire(current);
    current = null;
    resetRemoteCursor();
    video.srcObject = null;
    $('sound').disabled = true;
  };

  retireOnPageHide = () => {
    ++version;
    retire(current, true);
    current = null;
    resetRemoteCursor();
  };

  const tabId = Math.random().toString(36).slice(2);
  const tabChannel = typeof BroadcastChannel === 'function' ? new BroadcastChannel('tailremote.sessions') : null;
  claimTab = (displayId) => tabChannel?.postMessage({ type: 'claim', tabId, displayId });
  if (tabChannel) {
    tabChannel.onmessage = ({ data }) => {
      if (!data || data.type !== 'claim' || data.tabId === tabId) return;
      const display = getDisplay();
      if (!display || data.displayId !== display.id || !current) return;
      suppressAutoReconnect = true;
      clearAutoReconnect(true);
      ++version;
      retire(current);
      current = null;
      resetRemoteCursor();
      video.srcObject = null;
      $('sound').disabled = true;
      showConnection(t('conn.activeOtherTab'), true);
    };
  }

  connect = async (switchDirection = false) => {
    suppressAutoReconnect = false;
    clearAutoReconnect(false);
    const generation = ++version;
    const forcedWs = transportParam === 'ws' || wsFallbackPending || wsFallbackMode;
    wsFallbackPending = false;
    const hadPicture = Boolean(video.srcObject && video.videoWidth > 0 && $('connection').hidden);
    logDiag('connect', { generation, preferWs: forcedWs, switchDirection, hadPicture });
    clearTimeout(connectOverlayTimer);
    retire(current);
    current = null;
    lastRtcStats = null;
    resetRemoteCursor();
    if (!hadPicture) video.srcObject = null;
    $('sound').disabled = true;
    const host = getHost();
    const display = getDisplay();
    const prefs = getPrefs();
    if (!display || !prefs) return;
    claimTab(display.id);
    if (hadPicture) {
      connectOverlayTimer = setTimeout(() => {
        if (generation === version) showConnection(t('conn.connectingTo', { name: host.name }));
      }, 1500);
    } else if (completedUpdateVersion) {
      showConnection(t('update.reconnectingTitle', { version: completedUpdateVersion }));
      $('connectionSub').textContent = t('update.reconnectingSub');
      $('connectionSub').hidden = false;
    } else {
      showConnection(t('conn.connectingTo', { name: host.name }));
    }
    try {
      if (forcedWs && wsAllowed()) {
        await connectWs(generation, host, display, prefs);
        return;
      }
      if (!window.RTCPeerConnection) {
        if (wsAllowed()) {
          wsFallbackMode = true;
          await connectWs(generation, host, display, prefs);
          return;
        }
        throw new Error(t('conn.noWebRTC'));
      }
      const iceServers = await loadIceServers();
      if (generation !== version) return;
      const pc = new RTCPeerConnection({ iceServers, bundlePolicy: 'max-bundle' });
      const channel = pc.createDataChannel('input');
      const mouseChannel = pc.createDataChannel('mouse', { ordered: false, maxRetransmits: 0 });
      const session = {
        pc,
        sendInput: inputSender(channel, mouseChannel),
        sendRaw: (text) => {
          if (channel.readyState !== 'open') return false;
          channel.send(text);
          return true;
        },
        audio: prefs.audio,
        id: null,
      };
      current = session;
      clearConnectTimeout();
      connectTimeoutTimer = setTimeout(() => {
        connectTimeoutTimer = null;
        if (current !== session || hostUpdating || suppressAutoReconnect) return;
        if (pc.connectionState === 'connected') return;
        logDiag('connect-timeout', {
          conn: pc.connectionState,
          ice: pc.iceConnectionState,
          stats: snapshotRtcStats(pc),
        });
        if (useWsFallback()) {
          connect();
          return;
        }
        scheduleAutoReconnect(t('conn.lost'));
      }, FIRST_CONNECT_TIMEOUT_MS);
      startSlowConnectDiag(session);
      const onDisplayConfigChanged = onDisplayChange(session);
      const directionSwitched = () => {
        if (current !== session) return;
        suppressAutoReconnect = true;
        clearAutoReconnect(true);
        clearFirstFrameWatchdog(session, true);
        ++version;
        current = null;
        session.sendInput?.cancelPending?.();
        getInput().releaseAll({ cancelPaste: true });
        session.pc.close();
        video.srcObject = null;
        resetRemoteCursor();
        showConnection(t('conn.directionSwitched'), true);
      };
      session.directionSwitched = directionSwitched;
      session.onDisplayConfigChanged = onDisplayConfigChanged;
      channel.onmessage = ({ data }) => void handleHostMessage(session, data);
      const stream = new MediaStream();
      let firstFrameReady = false;
      const isStreamReady = () => video.srcObject === stream && video.videoWidth > 0 && video.readyState >= 2;
      const markFirstFrameReady = () => {
        if (firstFrameReady) return;
        firstFrameReady = true;
        clearFirstFrameWatchdog(session, true);
        const acknowledge = () => session.sendRaw('video-ready');
        if (channel.readyState === 'open') acknowledge();
        else channel.addEventListener('open', acknowledge, { once: true });
      };
      session.onFirstFrame = () => {
        if (video.srcObject === stream && video.videoWidth > 0) markFirstFrameReady();
      };
      const scheduleFirstFrameWatchdog = () => {
        if (firstFrameReady || session.firstFrameTimer || current !== session ||
            document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
        session.firstFrameTimer = setTimeout(async () => {
          session.firstFrameTimer = null;
          if (current !== session || firstFrameReady || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
          if (isStreamReady()) {
            markFirstFrameReady();
            ensureVideoPlaying();
            return;
          }
          const diagBefore = await readInboundVideoDiag(pc);
          if (current !== session || firstFrameReady || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
          const keyframeRequested = (!diagBefore || diagBefore.framesDecoded === 0) &&
            Boolean(session.sendRaw('request-keyframe'));
          if (!keyframeRequested && (!diagBefore || diagBefore.framesDecoded === 0) && channel.readyState !== 'open') {
            channel.addEventListener('open', () => {
              if (current === session && !firstFrameReady) session.sendRaw('request-keyframe');
            }, { once: true });
          }
          ensureVideoPlaying();
          const retryWaitMs = 2500 + startupRecoveryAttempts * 2000;
          session.firstFrameTimer = setTimeout(async () => {
            session.firstFrameTimer = null;
            if (current !== session || firstFrameReady || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
            if (isStreamReady()) {
              markFirstFrameReady();
              ensureVideoPlaying();
              return;
            }
            const diagAfter = await readInboundVideoDiag(pc);
            if (current !== session || firstFrameReady || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
            const hostCodecs = Array.isArray(getHost()?.codecs) ? getHost().codecs : [];
            const hostSupportsH264 = hostCodecs.length === 0 || hostCodecs.includes('H264');
            logDiag('first-frame-timeout', {
              diagBefore,
              diagAfter,
              keyframeRequested,
              conn: pc.connectionState,
              ice: pc.iceConnectionState,
              attempt: startupRecoveryAttempts,
            });
            if (hevcTracker.record({
              diagBefore,
              diagAfter,
              keyframeRequested,
              codecPref: getPrefs()?.codec,
              hostSupportsH264,
              alreadyFellBack: hevcAutoFallback,
              streamReady: isStreamReady(),
            })) {
              hevcAutoFallback = true;
              hevcTracker.reset();
              startupRecoveryAttempts = 0;
              clearAutoReconnect(false);
              const transfer = getTransfer?.();
              if (transfer && !transfer.hasActionToast?.()) {
                transfer.showToast(t('net.switchedH264'), 6000);
              }
              connect();
              return;
            }
            if (!diagAfter || diagAfter.framesDecoded === 0 || !isStreamReady()) {
              if (startupRecoveryAttempts < 2) {
                startupRecoveryAttempts++;
                clearAutoReconnect(false);
                connect();
              } else {
                stopSession();
                showConnection(t('conn.lost'), true, {
                  context: 'WebRTC video stream',
                  error: 'No video frames decoded after recovery retries',
                });
                const prefsNow = getPrefs();
                if (prefsNow && hostSupportsH264 && (prefsNow.codec !== 'H264' || !prefsNow.dataSaver)) {
                  $('fallbackH264Button').hidden = false;
                }
              }
            } else {
              ensureVideoPlaying();
            }
          }, retryWaitMs);
        }, 1500);
      };
      session.armFirstFrameWatchdog = scheduleFirstFrameWatchdog;
      video.onloadeddata = () => {
        if (current !== session || video.srcObject !== stream || !video.videoWidth) return;
        clearTimeout(connectOverlayTimer);
        video.onloadeddata = null;
        markFirstFrameReady();
      };
      let autoplayBlocked = false;
      const ensureVideoPlaying = () => {
        if (current !== session || video.srcObject !== stream) return;
        video.muted = autoplayBlocked || !getPrefs()?.audio;
        refreshSound();
        video.play().catch(() => {
          if (current === session && !video.muted) {
            autoplayBlocked = true;
            video.muted = true;
            refreshSound();
            video.play().catch(() => {});
          }
        });
      };
      session.applyAudio = () => {
        autoplayBlocked = false;
        ensureVideoPlaying();
        refreshSound();
      };
      session.tryAutoUnmute = () => {
        if (!autoplayBlocked || current !== session || !getPrefs()?.audio || !video.muted || !video.srcObject) return;
        autoplayBlocked = false;
        video.muted = false;
        refreshSound();
        video.play().catch(() => {
          if (current === session) {
            autoplayBlocked = true;
            video.muted = true;
            refreshSound();
          }
        });
      };
      const jb = createJitterBufferController(pc, () => current === session);
      session.stopJb = jb.stop;
      pc.ontrack = ({ track, receiver }) => {
        if (current !== session) return;
        stream.addTrack(track);
        if (track.kind === 'video') {
          jb.setReceiver(receiver);
          video.srcObject = stream;
          ensureVideoPlaying();
          track.onunmute = () => {
            if (current === session && video.paused) ensureVideoPlaying();
          };
        }
      };
      pc.oniceconnectionstatechange = () => {
        if (current !== session) return;
        lastIceState = pc.iceConnectionState || 'none';
        logDiag('pc-ice', {
          ice: lastIceState,
          conn: pc.connectionState || 'none',
          stats: lastIceState === 'failed' || lastIceState === 'disconnected' ? snapshotRtcStats(pc) : undefined,
        });
        if (lastIceState === 'failed' && !hostUpdating && useWsFallback()) {
          logDiag('fallback-ws', { reason: 'ice-failed' });
          connect();
        }
      };
      pc.onconnectionstatechange = () => {
        if (current !== session) return;
        lastConnState = pc.connectionState || 'none';
        lastIceState = pc.iceConnectionState || lastIceState;
        logDiag('pc-state', {
          conn: lastConnState,
          ice: lastIceState,
          stats: lastConnState === 'connected' ? undefined : snapshotRtcStats(pc),
        });
        if (pc.connectionState === 'connected') {
          clearConnectTimeout();
          clearAutoReconnect(true);
          if (!video.srcObject && stream.getVideoTracks().length > 0) video.srcObject = stream;
          ensureVideoPlaying();
          scheduleFirstFrameWatchdog();
          scheduleHide();
          jb.start();
        } else if (pc.connectionState === 'disconnected') {
          jb.stop();
          snapshotRtcStats(pc);
          if (hostUpdating) return;
          clearTimeout(disconnectTimer);
          disconnectTimer = setTimeout(() => {
            if (hostUpdating || current !== session || pc.connectionState !== 'disconnected') return;
            scheduleAutoReconnect(t('conn.lost'));
          }, 1500);
        } else if (pc.connectionState === 'failed') {
          clearConnectTimeout();
          jb.stop();
          snapshotRtcStats(pc);
          if (hostUpdating) return;
          if (useWsFallback()) {
            logDiag('fallback-ws', { reason: 'pc-failed' });
            connect();
            return;
          }
          if (!scheduleAutoReconnect(t('conn.lost'))) {
            video.pause();
            video.srcObject = null;
            showConnection(t('conn.lost'), true, {
              context: 'WebRTC session',
              error: `PeerConnection failed (ice=${pc.iceConnectionState || 'unknown'})`,
            });
          }
        }
      };
      const transceiver = pc.addTransceiver('video', { direction: 'recvonly' });
      const localCodecs = RTCRtpReceiver.getCapabilities?.('video')?.codecs || [];
      const streamGeometry = {
        pixelWidth: Math.max(2, Math.floor(Math.round(display.pixelWidth) / 2) * 2),
        pixelHeight: Math.max(2, Math.floor(Math.round(display.pixelHeight) / 2) * 2),
      };
      const effectiveCodec = hevcAutoFallback && prefs.codec === 'auto' ? 'H264' : prefs.codec;
      const autoHEVC = effectiveCodec === 'auto' &&
        await supportsEfficientHEVC(host.codecs, localCodecs, streamGeometry, prefs.fps);
      const preferred = codecName(effectiveCodec === 'auto' ? (autoHEVC ? 'H265' : 'H264') : effectiveCodec);
      if (localCodecs.length && transceiver.setCodecPreferences) {
        const priority = (c) => {
          const name = codecName(c.mimeType);
          if (name !== preferred) return autoHEVC && name === 'H264' ? 2 : 3;
          // Advertise H.264 High profile packetization-mode 1.
          const fmtp = c.sdpFmtpLine || '';
          return preferred === 'H264' && fmtp.includes('profile-level-id=6400') &&
            fmtp.includes('packetization-mode=1') ? 0 : 1;
        };
        transceiver.setCodecPreferences([...localCodecs].sort((a, b) => priority(a) - priority(b)));
      }
      if (prefs.audio) pc.addTransceiver('audio', { direction: 'recvonly' });
      const offerMeta = await setViewerOffer(pc, streamGeometry, prefs.fps, effectiveCodec);
      if (iceServers.length) await waitForIceGathering(pc);
      // The browser connects to the private UDP candidate in the host answer.
      if (generation !== version) return;
      const localSdp = pc.localDescription?.sdp || '';
      const srflx = (localSdp.match(/ typ srflx\b/g) || []).length;
      const offerSdp = addPredictedSrflxCandidate(localSdp);
      if (wsAllowed() && srflx === 0) {
        logDiag('fallback-ws', {
          reason: 'no-stun-prediction',
          iceGathering: pc.iceGatheringState,
          candidates: (localSdp.match(/a=candidate:/g) || []).length,
          srflx,
        });
        if (useWsFallback()) {
          connect();
          return;
        }
      }
      const request = {
        sdp: offerSdp,
        displayID: display.id,
        fps: prefs.fps,
        audio: prefs.audio,
        showCursor: false,
      };
      if (prefs.dataSaver) request.maxBitrateMbps = 3;
      if (prefs.codec !== 'auto') request.codec = prefs.codec;
      if (autoHEVC) request.preferredCodec = 'H265';
      else if (hevcAutoFallback && prefs.codec === 'auto') request.preferredCodec = 'H264';
      if (offerMeta?.hevcLevel) request.hevcLevel = offerMeta.hevcLevel;
      if (switchDirection) request.switchDirection = true;
      const answer = await api('/api/offer?stun=1', 'POST', request);
      session.id = answer.sessionID;
      if (generation !== version) {
        retire(session);
        return;
      }
      await pc.setRemoteDescription({ type: 'answer', sdp: answer.sdp });
      if (generation !== version) return;
      $('sound').disabled = false;
      ensureVideoPlaying();
    } catch (error) {
      if (generation !== version) return;
      logDiag('connect-error', {
        message: error?.message || String(error),
        status: error?.status || null,
        code: error?.code || null,
        preferWs: forcedWs,
      });
      retire(current);
      current = null;
      resetRemoteCursor();
      if (error.status === 401 || error.authRequired) {
        suppressAutoReconnect = true;
        clearAutoReconnect(true);
        showAuth();
      } else if (error.code === 'reverse-control') {
        suppressAutoReconnect = true;
        clearAutoReconnect(true);
        showConnection(t('conn.reverseControl', { name: host.name }), true);
        $('reconnect').hidden = $('addVirtualButton').hidden = true;
        $('switchDirection').hidden = $('keepDirection').hidden = false;
      } else if (error.status && error.status >= 400 && error.status < 500) {
        suppressAutoReconnect = true;
        clearAutoReconnect(true);
        showConnection(t('conn.failed'), true, {
          context: 'WebRTC signaling',
          error: error.message || `HTTP ${error.status}`,
        });
      } else if (!scheduleAutoReconnect(error.message)) {
        showConnection(t('conn.failed'), true, {
          context: 'WebRTC signaling',
          error: error.message || String(error),
        });
      }
    }
  };

  async function connectWs(generation, host, display, prefs) {
    const wsFps = Math.min(Number(prefs.fps) || 60, WS_FALLBACK_FPS);
    const wsMaxBitrateMbps = WS_FALLBACK_MAX_BITRATE_MBPS;
    logDiag('ws-connect', {
      generation,
      display: display.id,
      fps: wsFps,
      maxBitrateMbps: wsMaxBitrateMbps,
      lowProfile: true,
      ua: navigator.userAgent,
      secure: window.isSecureContext,
      videoDecoder: typeof VideoDecoder === 'function',
      webSocket: typeof WebSocket === 'function',
    });
    if (typeof WebSocket !== 'function' || typeof VideoDecoder !== 'function') {
      throw new Error('WebSocket fallback unavailable: WebCodecs requires HTTPS or localhost');
    }
    const session = {
      pc: null,
      kind: 'ws',
      audio: false,
      id: null,
      sendInput: null,
      sendRaw: () => false,
    };
    let transport;
    let ensureVideoPlaying = () => {};
    let scheduleWsWatchdog = () => {};
    const directionSwitched = () => {
      if (current !== session) return;
      suppressAutoReconnect = true;
      clearAutoReconnect(true);
      clearFirstFrameWatchdog(session, true);
      ++version;
      current = null;
      session.sendInput?.cancelPending?.();
      getInput().releaseAll({ cancelPaste: true });
      session.pc.close();
      video.srcObject = null;
      resetRemoteCursor();
      showConnection(t('conn.directionSwitched'), true);
    };
    const onDisplayConfigChanged = onDisplayChange(session);
    session.directionSwitched = directionSwitched;
    session.onDisplayConfigChanged = onDisplayConfigChanged;
    transport = createWsTransport({
      onLog: (tag, data) => logDiag('ws-' + tag, data),
      offer: {
        displayID: display.id,
        fps: wsFps,
        maxBitrateMbps: wsMaxBitrateMbps,
        showCursor: false,
        codec: 'H264',
        audio: false,
      },
      onReady: (msg) => {
        if (current !== session) return;
        session.id = msg.sessionID || null;
        logDiag('ws-ready-session', { sessionID: msg.sessionID, fps: msg.fps, targetBitrate: msg.targetBitrate });
      },
      onText: (text) => {
        void handleHostMessage(session, text);
      },
      onState: (state) => {
        if (current !== session) return;
        logDiag('ws-state', { state });
        pc.connectionState = state;
        pc.iceConnectionState =
          state === 'connected' ? 'connected' : state === 'failed' ? 'failed' : state === 'closed' ? 'closed' : 'disconnected';
        lastConnState = pc.connectionState;
        lastIceState = pc.iceConnectionState;
        pc.onconnectionstatechange?.();
      },
      onFirstFrame: () => {
        if (current !== session) return;
        logDiag('ws-first-frame', transport.getStats());
        clearFirstFrameWatchdog(session, true);
        if (video.srcObject !== transport.stream) video.srcObject = transport.stream;
        ensureVideoPlaying();
      },
      onError: (error) => {
        if (current !== session) return;
        logDiag('ws-fatal', { error: error.message || String(error), code: error.code || null });
        clearConnectTimeout();
        transport.close();
        pc.connectionState = 'failed';
        pc.iceConnectionState = 'failed';
        lastConnState = 'failed';
        lastIceState = 'failed';
        if (error.status === 401 || error.authRequired) {
          suppressAutoReconnect = true;
          clearAutoReconnect(true);
          showAuth();
        } else if (error.code === 'reverse-control') {
          suppressAutoReconnect = true;
          clearAutoReconnect(true);
          showConnection(t('conn.reverseControl', { name: host.name }), true);
          $('reconnect').hidden = $('addVirtualButton').hidden = true;
          $('switchDirection').hidden = $('keepDirection').hidden = false;
        } else if (!scheduleAutoReconnect(error.message)) {
          showConnection(t('conn.failed'), true, {
            context: 'WebSocket fallback',
            error: error.message || String(error),
          });
        }
      },
      onRequestKeyframe: () => session.sendRaw('request-keyframe'),
    });
    const stream = transport.stream;
    const pc = {
      connectionState: 'connecting',
      iceConnectionState: 'checking',
      iceGatheringState: 'complete',
      onconnectionstatechange: null,
      oniceconnectionstatechange: null,
      close: () => transport.close(),
      getStats: async () => {
        const s = transport.getStats();
        const map = new Map();
        map.set('ws-in', {
          id: 'ws-in',
          type: 'inbound-rtp',
          kind: 'video',
          mediaType: 'video',
          bytesReceived: s.bytesReceived,
          packetsReceived: s.framesReceived,
          packetsLost: 0,
          framesDecoded: s.framesDecoded,
          framesReceived: s.framesReceived,
          framesDropped: s.framesDropped,
          framesPerSecond: s.fps,
          codecId: 'ws-codec',
          timestamp: s.now,
        });
        map.set('ws-codec', { id: 'ws-codec', type: 'codec', mimeType: 'video/H264', codec: 'avc1' });
        return map;
      },
    };
    session.pc = pc;
    session.sendRaw = (text) => transport.sendRaw(text);
    session.sendInput = inputSender(transport.channel, null, { moveIntervalMs: 16, wheelIntervalMs: 16 });
    session.stopJb = () => {};
    session.armFirstFrameWatchdog = () => scheduleWsWatchdog();
    session.onFirstFrame = () => {
      if (current !== session) return;
      clearFirstFrameWatchdog(session, true);
      session.sendRaw('video-ready');
    };
    session.applyAudio = () => {};
    session.tryAutoUnmute = () => {};
    current = session;
    clearConnectTimeout();
    connectTimeoutTimer = setTimeout(() => {
      connectTimeoutTimer = null;
      if (current !== session || hostUpdating || suppressAutoReconnect) return;
      if (pc.connectionState === 'connected') return;
      logDiag('ws-connect-timeout', { conn: pc.connectionState, stats: transport.getStats() });
      if (!scheduleAutoReconnect(t('conn.lost'))) {
        showConnection(t('conn.failed'), true, {
          context: 'WebSocket fallback',
          error: 'WebSocket connect timeout',
        });
      }
    }, FIRST_CONNECT_TIMEOUT_MS);
    startSlowConnectDiag(session);
    ensureVideoPlaying = () => {
      if (current !== session || video.srcObject !== stream) return;
      video.muted = true;
      $('sound').disabled = true;
      video.play().catch(() => {});
    };
    scheduleWsWatchdog = (delayMs = 1500) => {
      if (session.firstFrameTimer || current !== session || document.visibilityState !== 'visible' ||
          hostUpdating || suppressAutoReconnect) return;
      session.firstFrameTimer = setTimeout(() => {
        session.firstFrameTimer = null;
        if (current !== session || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
        if (video.readyState >= 2 && video.videoWidth > 0 && !video.paused) return;
        session.sendRaw('request-keyframe');
        ensureVideoPlaying();
        logDiag('ws-first-frame-timeout', {
          attempt: startupRecoveryAttempts,
          stats: transport.getStats(),
          readyState: video.readyState,
          videoWidth: video.videoWidth,
          paused: video.paused,
        });
        if (startupRecoveryAttempts < 2) {
          const retryWaitMs = 2500 + startupRecoveryAttempts * 2000;
          startupRecoveryAttempts++;
          scheduleWsWatchdog(retryWaitMs);
        } else {
          stopSession();
          showConnection(t('conn.lost'), true, {
            context: 'WebSocket video stream',
            error: 'No video frames decoded over WebSocket fallback',
          });
        }
      }, delayMs);
    };
    pc.onconnectionstatechange = () => {
      if (current !== session) return;
      if (pc.connectionState === 'connected') {
        clearConnectTimeout();
        clearAutoReconnect(true);
        if (video.srcObject !== stream) video.srcObject = stream;
        ensureVideoPlaying();
        scheduleWsWatchdog();
        scheduleHide();
      } else if (pc.connectionState === 'disconnected') {
        clearTimeout(disconnectTimer);
        disconnectTimer = setTimeout(() => {
          if (hostUpdating || current !== session || pc.connectionState !== 'disconnected') return;
          scheduleAutoReconnect(t('conn.lost'));
        }, 1500);
      } else if (pc.connectionState === 'failed') {
        clearConnectTimeout();
        if (hostUpdating) return;
        if (!scheduleAutoReconnect(t('conn.lost'))) {
          video.pause();
          video.srcObject = null;
          showConnection(t('conn.lost'), true, {
            context: 'WebSocket session',
            error: 'WebSocket connection failed',
          });
        }
      }
    };
  }

  const unlockAutoplayAudio = () => current?.tryAutoUnmute?.();
  stage.addEventListener('pointerdown', unlockAutoplayAudio, { capture: true, passive: true });
  window.addEventListener('keydown', unlockAutoplayAudio, { capture: true, passive: true });

  video.onplaying = () => {
    if (hostUpdating) return;
    current?.onFirstFrame?.();
    clearAutoReconnect(true);
    if (completedUpdateVersion !== null) {
      getTransfer().showToast(t('update.completedToast', { version: completedUpdateVersion }), 5000);
      clearCompletedUpdateVersion();
    }
    clearTimeout(connectOverlayTimer);
    clearSlowConnect();
    $('connection').hidden = true;
    refreshSound();
    if (!panel.open) stage.focus({ preventScroll: true });
    onFirstFrame();
  };

  const recoverConnection = (event) => {
    if (document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect || !getDisplay()) return;
    const state = current?.pc?.connectionState;
    if (pendingReconnect || !current || state === 'disconnected' || state === 'failed' || state === 'closed') {
      clearAutoReconnect(true);
      connect();
      return;
    }
    if (state === 'connected') {
      current.armFirstFrameWatchdog?.();
    }
    if (state === 'connected' && video.srcObject) {
      const session = current;
      const playVideo = () => {
        if (current !== session) return;
        video.play().catch(() => {
          if (current === session && !video.muted) {
            video.muted = true;
            refreshSound();
            video.play().catch(() => {});
          }
        });
      };
      if (event?.type === 'visibilitychange') {
        session.sendRaw('request-keyframe');
        if (touchViewer) {
          const activeStream = video.srcObject;
          video.srcObject = null;
          requestAnimationFrame(() => {
            if (current !== session || document.visibilityState !== 'visible') return;
            if (!video.srcObject) video.srcObject = activeStream;
            playVideo();
          });
        } else if (video.paused) {
          playVideo();
        }
        clearTimeout(foregroundWatchdog);
        readDecodedFrames(session.pc).then((before) => {
          if (before === null || current !== session) return;
          foregroundWatchdog = setTimeout(async () => {
            if (current !== session || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
            const after = await readDecodedFrames(session.pc);
            if (current !== session || document.visibilityState !== 'visible') return;
            if (after !== null && after <= before) {
              clearAutoReconnect(true);
              connect();
            }
          }, 1200);
        });
      } else if (video.paused) {
        playVideo();
      }
    }
  };
  document.addEventListener('visibilitychange', recoverConnection);
  window.addEventListener('online', recoverConnection);
}
