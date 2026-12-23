#include "Session.h"
#include "Json.h"
#include "Service.h"
#include "TailHTTP.h"
#include <objbase.h>
#include <timeapi.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <string_view>

namespace tv {
namespace {
constexpr size_t kWsFrameHeader = 13;
constexpr size_t kWsMaxInflightBytes = 8 * 1024 * 1024;
constexpr uint64_t kWsFlowTimeoutUs = 3000000;
constexpr uint64_t kWsDefaultPauseAgeUs = 250000;
constexpr uint64_t kWsDepthWindowUs = 10000000;
constexpr uint64_t kWsViewerHoldLimitUs = 100000;
constexpr uint64_t kWsMaxFrameLimit = 360;

std::string toUpperAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
bool isLoopbackIp(const std::string& ip) {
    return ip == "::1" || ip.rfind("127.", 0) == 0 || ip.rfind("::ffff:127.", 0) == 0;
}
} // namespace

Rtc::Rtc() = default;

Rtc::~Rtc() {
    if (probeThread_.joinable()) probeThread_.join();
}

void Rtc::startHevcProbe() {
    if (probeStarted_.exchange(true, std::memory_order_acq_rel)) return;
    probeThread_ = std::thread([this] {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ensureHevcSupported();
        if (SUCCEEDED(hr)) CoUninitialize();
    });
}

bool Rtc::ensureHevcSupported() {
    if (hevc_.load(std::memory_order_acquire)) return true;
    if (supportsHardwareHEVC()) {
        hevc_.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

Session::Session(Rtc& rtc, Display display, int fps, int maxBitrate, bool showCursor, bool wsMode)
    : rtc_(rtc), display_(std::move(display)), wsMode_(wsMode), input_(display_.bounds),
      fps_(fps), maxBitrate_(maxBitrate), maxBitrateAtomic_(maxBitrate),
      lastTargetBitrate_(std::min(4000000, std::max(300000, maxBitrate))),
      displayId_(display_.id) {
    double width = display_.bounds.right - display_.bounds.left;
    double height = display_.bounds.bottom - display_.bounds.top;
    stats->captureFps.store(fps, std::memory_order_relaxed);
    stats->showCursor.store(showCursor, std::memory_order_relaxed);
    stats->maxBitrate = maxBitrate;
    startBitrate_ = std::clamp(int(width * height * fps * 0.06), 1500000, 16000000);

    if (wsMode_) {
        if (timeBeginPeriod(1) == TIMERR_NOERROR) {
            timerPeriodActive_ = true;
        }
        http::globalTransferPacer().sessionStarted();
        return;
    }

    tailrtc_config_t cfg{};
    cfg.user_data = this;
    cfg.on_connected = &Session::onConnectedCb;
    cfg.on_disconnected = &Session::onDisconnectedCb;
    cfg.on_request_keyframe = &Session::onRequestKeyframeCb;
    cfg.on_target_bitrate = &Session::onTargetBitrateCb;
    cfg.on_datachannel_open = &Session::onDataChannelOpenCb;
    cfg.on_datachannel_message = &Session::onDataChannelMessageCb;
    cfg.min_bitrate_bps = 300000u;
    cfg.max_bitrate_bps = static_cast<uint32_t>(std::max(300000, maxBitrate_));
    cfg.mtu = 1200u;
    cfg.tailscale_only = 1;

    transport_ = tailrtc_create(&cfg);
    if (!transport_) {
        return;
    }
    if (timeBeginPeriod(1) == TIMERR_NOERROR) {
        timerPeriodActive_ = true;
    }
    http::globalTransferPacer().sessionStarted();
}

Session::~Session() {
    const bool hadPacer = (transport_ != nullptr || wsMode_);
    if (hadPacer) http::globalTransferPacer().sessionEnded();
    loopback_.stop();
    std::unique_ptr<VideoPipeline> videoToStop;
    {
        std::lock_guard lock(videoMutex_);
        videoToStop = std::move(video_);
    }
    videoToStop.reset();
    if (transport_) {
        tailrtc_destroy(transport_);
        transport_ = nullptr;
    }
    input_.release();
    if (timerPeriodActive_) {
        timeEndPeriod(1);
        timerPeriodActive_ = false;
    }
}

void Session::addStunServer(const std::string& host, uint16_t port) {
    if (transport_) (void)tailrtc_add_stun_server(transport_, host.c_str(), port);
}

void Session::onConnectedCb(void* ud) {
    auto* self = static_cast<Session*>(ud);
    self->connected_.store(true, std::memory_order_release);
    self->connectedAtMs_.store(GetTickCount64(), std::memory_order_release);
    self->stats->forceKeyFrame.store(true, std::memory_order_release);
}

void Session::onDisconnectedCb(void* ud) {
    auto* self = static_cast<Session*>(ud);
    self->closed_.store(true, std::memory_order_release);
}

void Session::onRequestKeyframeCb(void* ud) {
    auto* self = static_cast<Session*>(ud);
    self->stats->forceKeyFrame.store(true, std::memory_order_release);
}

void Session::onTargetBitrateCb(void* ud, uint32_t bps) {
    auto* self = static_cast<Session*>(ud);
    const int cap = std::max(300000, self->maxBitrateAtomic_.load(std::memory_order_relaxed));
    const int clamped = std::clamp(static_cast<int>(bps), 300000, cap);
    const int prev = self->lastTargetBitrate_.exchange(clamped, std::memory_order_relaxed);
    const int effectivePrev = std::min(prev, cap);
    if (tr_pacer_bitrate_dropped(effectivePrev, clamped)) {
        http::globalTransferPacer().noteCongestion();
    }
    std::lock_guard lock(self->videoMutex_);
    if (self->video_) {
        self->video_->setTargetBitrate(clamped);
    }
}

void Session::onDataChannelOpenCb(void* ud, const char* label) {
    auto* self = static_cast<Session*>(ud);
    if (label && std::strcmp(label, "mouse") == 0) return;
    self->dcOpen_.store(true, std::memory_order_release);
}

void Session::onDataChannelMessageCb(void* ud, const uint8_t* data, size_t len) {
    auto* self = static_cast<Session*>(ud);
    self->handlePeerMessage(data, len);
}

void Session::handlePeerMessage(const uint8_t* data, size_t len) {
    auto* self = this;
    if (!data || len == 0) return;
    self->peerEventCount_.fetch_add(1, std::memory_order_relaxed);
    if (data[0] != '{') {
        if (data[0] >= 0x01 && data[0] <= 0x06) {
            self->input_.receiveBinary(data, len);
            return;
        }
        std::string_view msg(reinterpret_cast<const char*>(data), len);
        if (msg == "request-keyframe") {
            self->requestKeyframeThrottled();
            return;
        }
        return;
    }
    std::string_view msg(reinterpret_cast<const char*>(data), len);
    if (msg.find("\"sas\"") != std::string_view::npos) {
        if (auto doc = JsonDoc::parse(msg); doc && doc["type"].str() == "sas") {
            const uint64_t now = GetTickCount64();
            uint64_t prev = self->lastSasReqMs_.load(std::memory_order_relaxed);
            while (prev == 0 || (now >= prev && (now - prev) >= 500ULL)) {
                const uint64_t next = now == 0 ? 1ULL : now;
                if (self->lastSasReqMs_.compare_exchange_weak(
                        prev, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    self->input_.release();
                    const bool ok = triggerRemoteSas();
                    self->sendMessage(ok ? R"({"type":"sas-result","ok":true})"
                                         : R"({"type":"sas-result","ok":false})");
                    break;
                }
            }
            return;
        }
    }
    self->input_.receive(msg);
}

void Session::requestKeyframeThrottled() {
    const uint64_t now = GetTickCount64();
    uint64_t prev = lastKeyframeReqMs_.load(std::memory_order_relaxed);
    while (prev == 0 || (now >= prev && (now - prev) >= 300ULL)) {
        const uint64_t next = now == 0 ? 1ULL : now;
        if (lastKeyframeReqMs_.compare_exchange_weak(
                prev, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            stats->forceKeyFrame.store(true, std::memory_order_release);
            break;
        }
    }
}

void Session::startVideoLocked(VideoCodec codec, H264Profile h264Profile, CaptureFitPolicy fitPolicy) {
    {
        std::lock_guard lock(videoMutex_);
        if (video_) return;
    }
    const int initialRate = std::min(startBitrate_, maxBitrate_);
    auto pipeline = std::make_unique<VideoPipeline>(
        display_, stats, codec, h264Profile, fitPolicy, initialRate,
        [this](const EncodedPacket& p, uint32_t rtpTs90k) {
            if (!p.data || p.size == 0) return;
            if (wsMode_) {
                wsSendEncoded(p);
                return;
            }
            if (!transport_) return;
            tailrtc_video_frame_t vf{};
            vf.codec = negotiatedCodec_;
            vf.data = p.data;
            vf.len = p.size;
            vf.is_avcc = 0; // WMF outputs Annex-B start-code NAL units
            vf.rtp_timestamp_90khz = rtpTs90k;
            vf.is_keyframe = p.key ? 1 : 0;
            tailrtc_send_video_frame_ex(transport_, &vf);
        },
        [this](RECT b) { input_.setBounds(b); },
        [this] { closed_.store(true, std::memory_order_release); },
        [this](bool embedded) {
            sendMessage(embedded ? R"({"type":"cursor-embedded","embedded":true})"
                                 : R"({"type":"cursor-embedded","embedded":false})");
        },
        [this](const char* shape) {
            sendMessage(std::string(R"({"type":"cursor-shape","cursor":")") + shape + R"("})");
        });
    std::lock_guard lock(videoMutex_);
    video_ = std::move(pipeline);
}

void Session::syncAudioLocked(bool wantAudio) {
    if (wantAudio) {
        if (!loopback_.running()) {
            loopback_.start([this](const uint8_t* opusData, size_t len, uint32_t rtpTs48k) {
                if (!transport_ || !opusData || len == 0) return;
                tailrtc_send_audio_packet(transport_, opusData, len, rtpTs48k);
            });
        }
    } else if (loopback_.running()) {
        loopback_.stop();
    }
}

bool Session::answer(const std::string& offer, const std::vector<std::string>& hostIPs, bool audio,
                     std::string& sdpOut, std::string& errOut,
                     const std::string& codec, const std::string& preferredCodec, bool direct,
                     int hevcLevel, int maxWidth, int maxHeight) {
    std::lock_guard lock(negotiation_);
    if (wsMode_) {
        errOut = "WebSocket session does not accept SDP";
        return false;
    }
    if (!transport_) {
        errOut = "Session is closed";
        return false;
    }
    std::vector<std::string> uniqueIPs;
    for (const auto& hostIP : hostIPs) {
        if (!hostIP.empty() && !isLoopbackIp(hostIP) && uniqueIPs.size() < 8 &&
            std::find(uniqueIPs.begin(), uniqueIPs.end(), hostIP) == uniqueIPs.end()) {
            uniqueIPs.push_back(hostIP);
        }
    }
    if (uniqueIPs.empty()) {
        errOut = direct ? "No local network interface IP available"
                        : "No Tailscale IPv4 address available";
        return false;
    }
    std::vector<const char*> hostIps;
    hostIps.reserve(uniqueIPs.size());
    for (const auto& ip : uniqueIPs) hostIps.push_back(ip.c_str());
    const bool hasLoopback = std::any_of(hostIPs.begin(), hostIPs.end(), [](const std::string& ip) {
        return ip == "127.0.0.1" || ip == "::1";
    });

    auto extractSdpAttr = [](const std::string& sdp, std::string_view key) -> std::string {
        size_t pos = 0;
        while (pos < sdp.size()) {
            size_t end = sdp.find('\n', pos);
            if (end == std::string::npos) end = sdp.size();
            size_t len = end - pos;
            if (len > 0 && sdp[pos + len - 1] == '\r') --len;
            std::string_view line(sdp.data() + pos, len);
            if (line.size() > key.size() && line.substr(0, key.size()) == key) {
                return std::string(line.substr(key.size()));
            }
            pos = end + 1;
        }
        return {};
    };

    std::string answerBuf(32768, '\0');

    if (!offered_.load(std::memory_order_acquire)) {
        const std::string requested = toUpperAscii(codec);
        const bool autoSelect = requested.empty() || requested == "AUTO";
        const std::string prefUpper = toUpperAscii(preferredCodec);
        const bool asksH265 = (!autoSelect && (requested == "H265" || requested == "HEVC")) ||
                              (autoSelect && (prefUpper == "H265" || prefUpper == "HEVC"));
        const bool hasHevc = asksH265 ? rtc_.ensureHevcSupported() : rtc_.hevcSupported();
        const bool wantH265 = asksH265 && hasHevc;
        if (!autoSelect && (requested == "H265" || requested == "HEVC") && !hasHevc) {
            errOut = "Unsupported host codec: " + requested;
            return false;
        }
        if (!autoSelect && requested != "H264" && requested != "H265" && requested != "HEVC") {
            errOut = "Unsupported host codec: " + requested;
            return false;
        }

        tailrtc_set_preferred_codec(transport_, wantH265 ? "H265" : "H264");
        const bool tailscaleOnly = !direct && !hasLoopback;
        tailrtc_set_tailscale_only(transport_, tailscaleOnly ? 1 : 0);
        tailrtc_set_bitrate_limits(transport_, 300000u, static_cast<uint32_t>(std::max(300000, maxBitrate_)));

        int rc = tailrtc_handle_offer(transport_, offer.c_str(), hostIps.data(), hostIps.size(),
                                      answerBuf.data(), answerBuf.size());
        if (rc != 0) {
            errOut = "Invalid SDP offer (code " + std::to_string(rc) + ")";
            return false;
        }
        remoteIceUfrag_ = extractSdpAttr(offer, "a=ice-ufrag:");
        remoteIcePwd_ = extractSdpAttr(offer, "a=ice-pwd:");
        offered_.store(true, std::memory_order_release);
        rateConfigured_ = true;

        tailrtc_stats_t st{};
        tailrtc_get_stats(transport_, &st);
        negotiatedCodec_ = st.negotiated_codec;
        const VideoCodec encCodec = (negotiatedCodec_ == TAILRTC_CODEC_H265) ? VideoCodec::H265 : VideoCodec::H264;
        const H264Profile h264Profile = h264ProfileFromLevelId(st.negotiated_profile_level_id);
        const CaptureLimits limits = (encCodec == VideoCodec::H265)
            ? resolveHevcLimits(st.negotiated_fmtp, hevcLevel)
            : resolveH264Limits(st.negotiated_profile_level_id);
        fitPolicy_ = CaptureFitPolicy{limits, maxWidth, maxHeight};
        const int nativeW = std::max(2, static_cast<int>(std::max<LONG>(0, display_.bounds.right - display_.bounds.left)));
        const int nativeH = std::max(2, static_cast<int>(std::max<LONG>(0, display_.bounds.bottom - display_.bounds.top)));
        const PixelSize fitted = fittedPixelSize(nativeW, nativeH, fps_, fitPolicy_.limits,
                                                 fitPolicy_.maxWidth, fitPolicy_.maxHeight);
        startBitrate_ = std::clamp(int(double(fitted.width) * double(fitted.height) * fps_ * 0.06), 1500000, 16000000);
        startVideoLocked(encCodec, h264Profile, fitPolicy_);
        syncAudioLocked(audio && st.audio_enabled != 0);
    } else {
        const std::string newUfrag = extractSdpAttr(offer, "a=ice-ufrag:");
        const std::string newPwd = extractSdpAttr(offer, "a=ice-pwd:");
        if ((!remoteIceUfrag_.empty() && !newUfrag.empty() && newUfrag != remoteIceUfrag_) ||
            (!remoteIcePwd_.empty() && !newPwd.empty() && newPwd != remoteIcePwd_)) {
            errOut = "ICE restart requires a new session";
            return false;
        }
        int rc = tailrtc_renegotiate_offer(transport_, offer.c_str(), hostIps.data(), hostIps.size(),
                                           answerBuf.data(), answerBuf.size());
        if (rc != 0) {
            errOut = "SDP renegotiation failed (code " + std::to_string(rc) + ")";
            return false;
        }
        tailrtc_stats_t st{};
        tailrtc_get_stats(transport_, &st);
        syncAudioLocked(audio && st.audio_enabled != 0);
    }

    answerBuf.resize(std::strlen(answerBuf.c_str()));
    sdpOut = std::move(answerBuf);
    return true;
}

void Session::configureStream(int fps, int cap) {
    fps_ = fps;
    maxBitrate_ = cap;
    maxBitrateAtomic_.store(cap, std::memory_order_relaxed);
    const int clampedCap = std::max(300000, cap);
    int prevTarget = lastTargetBitrate_.load(std::memory_order_relaxed);
    while (prevTarget > clampedCap &&
           !lastTargetBitrate_.compare_exchange_weak(prevTarget, clampedCap, std::memory_order_relaxed)) {}
    rateConfigured_ = true;
    if (transport_) {
        tailrtc_set_bitrate_limits(transport_, 300000u, static_cast<uint32_t>(clampedCap));
    }
    {
        std::lock_guard lock(videoMutex_);
        if (video_) {
            video_->setTargetBitrate(std::min(startBitrate_, cap));
        }
    }
    std::lock_guard lock(stats->mutex);
    stats->captureFps.store(fps, std::memory_order_relaxed);
    stats->maxBitrate = cap;
}

bool Session::updateStream(std::optional<int> fps, std::optional<int> cap, std::optional<bool> showCursor, std::string* err) {
    std::lock_guard lock(negotiation_);
    if (!rateConfigured_) {
        if (err) *err = "Stream is not ready";
        return false;
    }
    if (showCursor) stats->showCursor.store(*showCursor, std::memory_order_relaxed);
    const int nextFps = fps.value_or(fps_), nextCap = cap.value_or(maxBitrate_);
    if (fps_ != nextFps || maxBitrate_ != nextCap) configureStream(nextFps, nextCap);
    return true;
}

bool Session::switchDisplay(Display display, std::optional<int> fps, std::optional<int> cap,
                            std::optional<bool> showCursor,
                            std::optional<std::string> expectedDisplayId) {
    std::lock_guard lock(negotiation_);
    if (closed_.load(std::memory_order_acquire) || !rateConfigured_) return false;
    if (expectedDisplayId && display_.id != *expectedDisplayId && display_.id != display.id) return true;
    VideoPipeline* vp = nullptr;
    {
        std::lock_guard vlock(videoMutex_);
        vp = video_.get();
    }
    if (!vp) return false;

    const int prevFps = fps_;
    const int prevCap = maxBitrate_;
    const int prevStartBitrate = startBitrate_;
    const bool prevCursor = stats->showCursor.load(std::memory_order_relaxed);

    const int nextFps = fps.value_or(fps_);
    const int nextCap = cap.value_or(maxBitrate_);
    const int nativeW = std::max(2, static_cast<int>(std::max<LONG>(0, display.bounds.right - display.bounds.left)));
    const int nativeH = std::max(2, static_cast<int>(std::max<LONG>(0, display.bounds.bottom - display.bounds.top)));
    const PixelSize fitted = fittedPixelSize(nativeW, nativeH, nextFps, fitPolicy_.limits,
                                             fitPolicy_.maxWidth, fitPolicy_.maxHeight);
    startBitrate_ = std::clamp(int(double(fitted.width) * double(fitted.height) * nextFps * 0.06), 1500000, 16000000);
    const bool rateChanged = (fps_ != nextFps || maxBitrate_ != nextCap || startBitrate_ != prevStartBitrate);
    if (showCursor) stats->showCursor.store(*showCursor, std::memory_order_relaxed);
    if (rateChanged) {
        configureStream(nextFps, nextCap);
    }

    if (!vp->switchDisplay(display)) {
        startBitrate_ = prevStartBitrate;
        stats->showCursor.store(prevCursor, std::memory_order_relaxed);
        if (rateChanged) {
            configureStream(prevFps, prevCap);
        }
        return false;
    }

    display_ = std::move(display);
    {
        std::lock_guard dlock(displayIdMutex_);
        displayId_ = display_.id;
    }
    input_.setBounds(display_.bounds);
    return true;
}

std::string Session::currentDisplayId() const {
    std::lock_guard dlock(displayIdMutex_);
    return displayId_;
}

void Session::displayChanged() {
    sendMessage("display-configuration-changed");
}

void Session::sendMessage(const std::string& text) {
    if (wsMode_) {
        if (closed_.load(std::memory_order_acquire)) return;
        std::function<bool(const char*, size_t)> sender;
        {
            std::lock_guard lock(wsControlMutex_);
            sender = wsControlSender_;
        }
        if (!sender) sender = wsSendText_;
        if (sender) sender(text.data(), text.size());
        return;
    }
    if (!transport_ || !dcOpen_.load(std::memory_order_acquire)) return;
    tailrtc_send_datachannel(transport_, text.data(), text.size());
}

void Session::setWsSender(std::function<bool(const uint8_t*, size_t)> binary,
                          std::function<bool(const char*, size_t)> text) {
    wsSendBinary_ = std::move(binary);
    wsSendText_ = std::move(text);
}

void Session::setWsControlSender(uint64_t id, std::function<bool(const char*, size_t)> text) {
    std::lock_guard lock(wsControlMutex_);
    wsControlId_ = id;
    wsControlSender_ = std::move(text);
}

void Session::clearWsControlSender(uint64_t id) {
    std::lock_guard lock(wsControlMutex_);
    if (wsControlId_ != id) return;
    wsControlId_ = 0;
    wsControlSender_ = nullptr;
}

uint64_t Session::wsNowUs() const {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - wsEpoch_).count());
}

size_t Session::wsFrameLimitLocked() const {
    const uint64_t count = (kWsFlowTimeoutUs * uint64_t(std::max(1, fps_)) + 999999) / 1000000;
    return static_cast<size_t>(std::clamp<uint64_t>(count, 2, kWsMaxFrameLimit));
}

void Session::wsDepthBaseLocked(uint64_t nowUs, bool& have, uint64_t& baseUs,
                                uint64_t& viewerWaitUs) const {
    have = false;
    baseUs = 0;
    viewerWaitUs = 0;
    for (const auto& sample : wsDepth_) {
        if (nowUs - std::min(nowUs, sample.timeUs) > kWsDepthWindowUs) continue;
        if (!have || sample.networkUs < baseUs) baseUs = sample.networkUs;
        have = true;
        viewerWaitUs = std::max(viewerWaitUs, std::min(sample.waitUs, kWsViewerHoldLimitUs));
    }
}

uint64_t Session::wsPauseAgeLocked(uint64_t nowUs) const {
    bool have = false;
    uint64_t baseUs = 0, viewerWaitUs = 0;
    wsDepthBaseLocked(nowUs, have, baseUs, viewerWaitUs);
    if (!have) return kWsDefaultPauseAgeUs;
    const uint64_t intervalUs = (1000000ULL + uint64_t(std::max(1, fps_)) - 1) / uint64_t(std::max(1, fps_));
    return std::min(kWsFlowTimeoutUs, 2 * (baseUs + viewerWaitUs) + 2 * intervalUs);
}

int Session::wsUpdateBitrateLocked(uint64_t nowUs) {
    const int cap = std::max(300000, maxBitrateAtomic_.load(std::memory_order_relaxed));
    const int current = std::clamp(lastTargetBitrate_.load(std::memory_order_relaxed), 300000, cap);
    const uint64_t sampleInterval = wsSampleStartUs_ ? nowUs - std::min(nowUs, wsSampleStartUs_) : 0;
    const bool busy = wsSampleStartUs_ && wsSampleAcks_ >= 8 && wsSampleBytes_ >= 65536;
    if (busy && sampleInterval >= 500000) {
        wsGoodputBps_ = double(wsSampleBytes_) * 8000000.0 / double(sampleInterval);
    }
    bool have = false;
    uint64_t baseUs = 0, viewerWaitUs = 0;
    wsDepthBaseLocked(nowUs, have, baseUs, viewerWaitUs);
    const uint64_t intervalUs = (1000000ULL + uint64_t(std::max(1, fps_)) - 1) / uint64_t(std::max(1, fps_));
    const uint64_t standingWindowUs = std::max(baseUs + viewerWaitUs, 2 * intervalUs);
    uint64_t recentMin = std::numeric_limits<uint64_t>::max();
    for (const auto& sample : wsDepth_) {
        if (nowUs - std::min(nowUs, sample.timeUs) <= standingWindowUs && sample.networkUs < recentMin) {
            recentMin = sample.networkUs;
        }
    }
    const uint64_t baseDepthUs = baseUs + viewerWaitUs;
    const uint64_t pauseQueueUs = have ? baseDepthUs + 2 * intervalUs : kWsDefaultPauseAgeUs;
    const uint64_t standing = (recentMin != std::numeric_limits<uint64_t>::max() && recentMin > baseDepthUs) ? recentMin - baseDepthUs : 0;
    int next = current;
    if (wsFrames_.size() >= 2 &&
        wsBytes_ >= std::min<uint64_t>(uint64_t(current) / 80, 65536) &&
        standing >= pauseQueueUs / 2 && nowUs - wsLastDecreaseUs_ >= 500000) {
        uint64_t reduced = uint64_t(current) * 3 / 4;
        if (busy && sampleInterval >= 500000) {
            reduced = std::min(reduced, uint64_t(wsGoodputBps_ * 0.9));
        }
        next = std::clamp(int(std::max<uint64_t>(300000, reduced)), 300000, cap);
        wsLastDecreaseUs_ = nowUs;
        wsLastIncreaseUs_ = nowUs;
    } else if (busy && sampleInterval >= 1000000 && standing < pauseQueueUs / 4 &&
               nowUs - wsLastIncreaseUs_ >= 1000000 && nowUs - wsLastDecreaseUs_ >= 2000000) {
        next = std::clamp(int(std::min<uint64_t>(uint64_t(cap), uint64_t(current) + uint64_t(current) / 10)),
                          300000, cap);
        wsLastIncreaseUs_ = nowUs;
    }
    if (sampleInterval >= 1000000) {
        wsSampleStartUs_ = nowUs;
        wsSampleBytes_ = 0;
        wsSampleAcks_ = 0;
    }
    if (next == current) return 0;
    return next;
}

void Session::applyWsTargetBitrate(int bps) {
    const int cap = std::max(300000, maxBitrateAtomic_.load(std::memory_order_relaxed));
    const int clamped = std::clamp(bps, 300000, cap);
    lastTargetBitrate_.store(clamped, std::memory_order_relaxed);
    std::lock_guard lock(videoMutex_);
    if (video_) video_->setTargetBitrate(clamped);
}

void Session::wsSendEncoded(const EncodedPacket& packet) {
    if (!wsSendBinary_ || !packet.data || packet.size == 0) return;
    std::vector<uint8_t> frame;
    bool needKey = false;
    {
        std::lock_guard lock(wsFlowMutex_);
        if (closed_.load(std::memory_order_acquire)) return;
        const uint64_t nowUs = wsNowUs();
        while (!wsDepth_.empty() && nowUs - std::min(nowUs, wsDepth_.front().timeUs) > kWsDepthWindowUs) {
            wsDepth_.pop_front();
        }
        const size_t frameBytes = kWsFrameHeader + packet.size;
        const uint64_t oldestAgeUs = wsFrames_.empty() ? 0 : nowUs - std::min(nowUs, wsFrames_.front().capturedUs);
        const bool paused = wsFrames_.size() >= wsFrameLimitLocked() ||
                            wsBytes_ + frameBytes > kWsMaxInflightBytes ||
                            (!wsFrames_.empty() && oldestAgeUs >= wsPauseAgeLocked(nowUs));
        if (paused) {
            ++wsDropped_;
            wsWaitKey_ = true;
        } else if (wsWaitKey_ && !packet.key) {
            ++wsDropped_;
            needKey = true;
        } else {
            uint32_t seq = ++wsSeq_;
            if (seq == 0) seq = ++wsSeq_;
            if (wsFrames_.empty()) wsLastProgressUs_ = nowUs;
            wsFrames_.push_back({seq, frameBytes, nowUs, nowUs});
            wsBytes_ += frameBytes;
            frame.resize(frameBytes);
            frame[0] = packet.key ? 1u : 0u;
            for (int i = 0; i < 4; ++i) frame[1 + i] = static_cast<uint8_t>((seq >> (8 * i)) & 0xffu);
            for (int i = 0; i < 8; ++i) frame[5 + i] = static_cast<uint8_t>((nowUs >> (8 * i)) & 0xffu);
            std::memcpy(frame.data() + kWsFrameHeader, packet.data, packet.size);
            wsWaitKey_ = false;
        }
    }
    if (needKey) requestKeyframeThrottled();
    if (!frame.empty() && wsSendBinary_) wsSendBinary_(frame.data(), frame.size());
}

void Session::handleWsAck(uint32_t seq, uint32_t waitUs) {
    if (!wsMode_) return;
    int target = 0;
    {
        std::lock_guard lock(wsFlowMutex_);
        if (wsFrames_.empty() || wsFrames_.front().seq != seq) return;
        const WsFrame frame = wsFrames_.front();
        wsFrames_.pop_front();
        wsBytes_ -= frame.bytes;
        const uint64_t nowUs = wsNowUs();
        wsLastProgressUs_ = nowUs;
        const uint64_t totalUs = nowUs - std::min(nowUs, frame.capturedUs);
        const uint64_t wait = uint64_t(waitUs) <= totalUs ? uint64_t(waitUs) : 0;
        wsDepth_.push_back({nowUs, totalUs, totalUs - wait, wait});
        while (!wsDepth_.empty() && nowUs - std::min(nowUs, wsDepth_.front().timeUs) > kWsDepthWindowUs) {
            wsDepth_.pop_front();
        }
        const uint64_t intervalUs = (1000000ULL + uint64_t(std::max(1, fps_)) - 1) / uint64_t(std::max(1, fps_));
        if (wsSamplePrevSentUs_ && frame.sentUs > wsSamplePrevSentUs_ &&
            frame.sentUs - wsSamplePrevSentUs_ > 3 * intervalUs) {
            wsSampleStartUs_ = wsSampleBytes_ = wsSampleAcks_ = 0;
        }
        if (!wsSampleStartUs_) wsSampleStartUs_ = frame.sentUs;
        wsSamplePrevSentUs_ = frame.sentUs;
        wsSampleBytes_ += frame.bytes;
        ++wsSampleAcks_;
        target = wsUpdateBitrateLocked(nowUs);
    }
    if (target) applyWsTargetBitrate(target);
}

bool Session::wsFlowTimedOut() const {
    if (!wsMode_) return false;
    std::lock_guard lock(wsFlowMutex_);
    if (wsFrames_.empty()) return false;
    const uint64_t nowUs = wsNowUs();
    return nowUs - std::min(nowUs, wsLastProgressUs_) >= kWsFlowTimeoutUs ||
           nowUs - std::min(nowUs, wsFrames_.front().capturedUs) >= kWsFlowTimeoutUs;
}

void Session::close() {
    closed_.store(true, std::memory_order_release);
}

void Session::startWsStream() {
    std::lock_guard lock(negotiation_);
    if (!wsMode_ || offered_.load(std::memory_order_acquire)) return;
    negotiatedCodec_ = TAILRTC_CODEC_H264;
    fitPolicy_ = CaptureFitPolicy{resolveH264Limits("42e02a"), 1920, 1080};
    const int nativeW = std::max(2, static_cast<int>(std::max<LONG>(0, display_.bounds.right - display_.bounds.left)));
    const int nativeH = std::max(2, static_cast<int>(std::max<LONG>(0, display_.bounds.bottom - display_.bounds.top)));
    const PixelSize fitted = fittedPixelSize(nativeW, nativeH, fps_, fitPolicy_.limits,
                                             fitPolicy_.maxWidth, fitPolicy_.maxHeight);
    wsWidth_ = fitted.width;
    wsHeight_ = fitted.height;
    startBitrate_ = std::clamp(int(double(fitted.width) * double(fitted.height) * fps_ * 0.06), 1500000, 16000000);
    lastTargetBitrate_.store(std::min(startBitrate_, maxBitrate_), std::memory_order_relaxed);
    offered_.store(true, std::memory_order_release);
    rateConfigured_ = true;
    connected_.store(true, std::memory_order_release);
    connectedAtMs_.store(GetTickCount64(), std::memory_order_release);
    dcOpen_.store(true, std::memory_order_release);
    wsEpoch_ = std::chrono::steady_clock::now();
    stats->forceKeyFrame.store(true, std::memory_order_release);
    startVideoLocked(VideoCodec::H264, H264Profile::Baseline, fitPolicy_);
}

bool Session::expired() const {
    if (closed_.load(std::memory_order_acquire)) return true;
    if (wsMode_) return false;
    if (!connected_.load(std::memory_order_acquire)) {
        return std::chrono::steady_clock::now() - created_ > std::chrono::seconds(40);
    }
    if (!transport_) return true;
    tailrtc_stats_t st{};
    tailrtc_get_stats(transport_, &st);
    const uint64_t signals = st.rtcp_rr_received + st.pli_count + st.fir_count + st.nack_count +
                             peerEventCount_.load(std::memory_order_relaxed);
    std::lock_guard lock(livenessMutex_);
    return isActiveStreamPeerTimedOut(liveness_, GetTickCount64(), st.connected != 0,
                                      st.rtcp_rr_received, signals, st.frames_sent);
}

SessionDiag Session::diagnostics() const {
    SessionDiag d;
    if (closed_.load(std::memory_order_acquire)) {
        d.connectionState = "closed";
        d.iceState = "closed";
    } else if (wsMode_) {
        d.connectionState = offered_.load(std::memory_order_acquire) ? "connected" : "new";
        d.iceState = d.connectionState;
    } else if (transport_) {
        tailrtc_stats_t st{};
        tailrtc_get_stats(transport_, &st);
        if (st.connected) {
            d.connectionState = "connected";
            d.iceState = "connected";
        } else if (st.ice_connected) {
            d.connectionState = "connecting";
            d.iceState = "connected";
        } else if (offered_.load(std::memory_order_acquire)) {
            d.connectionState = "connecting";
            d.iceState = "checking";
        } else {
            d.connectionState = "new";
            d.iceState = "new";
        }
    } else {
        d.connectionState = "new";
        d.iceState = "new";
    }
    d.connectedAtMs = connectedAtMs_.load(std::memory_order_relaxed);
    std::lock_guard lock(stats->mutex);
    d.encoder = stats->backend;
    d.capture = stats->capture;
    d.colorConvert = stats->colorConvert;
    d.error = stats->error;
    d.width = stats->width;
    d.height = stats->height;
    d.fps = stats->captureFps.load(std::memory_order_relaxed);
    d.framesEncoded = stats->frames;
    return d;
}

} // namespace tv
