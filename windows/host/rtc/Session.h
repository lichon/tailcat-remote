#pragma once
#include "media/CapturePolicy.h"
#include "Input.h"
#include "Loopback.h"
#include "RtcMedia.h"
#include <tailrtc.h>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace tv {
struct Rtc {
    Rtc();
    ~Rtc();
    Rtc(const Rtc&) = delete;
    Rtc& operator=(const Rtc&) = delete;
    void startHevcProbe();
    bool hevcSupported() const { return hevc_.load(std::memory_order_acquire); }
    bool ensureHevcSupported();
private:
    std::atomic_bool hevc_{false};
    std::atomic_bool probeStarted_{false};
    std::thread probeThread_;
};

struct SessionDiag {
    std::string connectionState;
    std::string iceState;
    std::string encoder;
    std::string capture;
    std::string colorConvert;
    std::string error;
    int width = 0;
    int height = 0;
    int fps = 0;
    int framesEncoded = 0;
    uint64_t connectedAtMs = 0;
};

class Session {
public:
    Session(Rtc&, Display, int fps, int maxBitrate, bool showCursor = false, bool wsMode = false);
    ~Session();
    bool valid() const { return transport_ != nullptr || wsMode_; }
    bool wsMode() const { return wsMode_; }
    void addStunServer(const std::string& host, uint16_t port);

    bool updateStream(std::optional<int> fps, std::optional<int> maxBitrate,
                      std::optional<bool> showCursor = std::nullopt, std::string* err = nullptr);
    bool switchDisplay(Display display, std::optional<int> fps, std::optional<int> maxBitrate,
                       std::optional<bool> showCursor = std::nullopt,
                       std::optional<std::string> expectedDisplayId = std::nullopt);
    std::string currentDisplayId() const;
    bool answer(const std::string& offer, const std::vector<std::string>& hostIPs, bool audio,
                std::string& sdpOut, std::string& errOut,
                const std::string& codec = "", const std::string& preferredCodec = "",
                bool direct = false, int hevcLevel = 0, int maxWidth = 0, int maxHeight = 0);
    std::shared_ptr<StreamStats> stats = std::make_shared<StreamStats>();
    SessionDiag diagnostics() const;
    bool expired() const;
    void displayChanged();
    void sendMessage(const std::string& text);
    void setWsSender(std::function<bool(const uint8_t*, size_t)> binary,
                     std::function<bool(const char*, size_t)> text);
    void setWsControlSender(uint64_t id, std::function<bool(const char*, size_t)> text);
    void clearWsControlSender(uint64_t id);
    void startWsStream();
    void handlePeerMessage(const uint8_t* data, size_t len);
    void handleWsAck(uint32_t seq, uint32_t waitUs);
    bool wsFlowTimedOut() const;
    int currentTargetBitrate() const { return lastTargetBitrate_.load(std::memory_order_relaxed); }
    int wsWidth() const { return wsWidth_; }
    int wsHeight() const { return wsHeight_; }
    void close();

private:
    static void onConnectedCb(void* ud);
    static void onDisconnectedCb(void* ud);
    static void onRequestKeyframeCb(void* ud);
    static void onTargetBitrateCb(void* ud, uint32_t bps);
    static void onDataChannelOpenCb(void* ud, const char* label);
    static void onDataChannelMessageCb(void* ud, const uint8_t* data, size_t len);

    void configureStream(int fps, int maxBitrate);
    void startVideoLocked(VideoCodec codec, H264Profile h264Profile, CaptureFitPolicy fitPolicy);
    void syncAudioLocked(bool wantAudio);
    void requestKeyframeThrottled();
    uint64_t wsNowUs() const;
    size_t wsFrameLimitLocked() const;
    void wsDepthBaseLocked(uint64_t nowUs, bool& have, uint64_t& baseUs, uint64_t& viewerWaitUs) const;
    uint64_t wsPauseAgeLocked(uint64_t nowUs) const;
    int wsUpdateBitrateLocked(uint64_t nowUs);
    void applyWsTargetBitrate(int bps);
    void wsSendEncoded(const EncodedPacket& packet);

    Rtc& rtc_;
    Display display_;
    bool wsMode_ = false;
    struct WsFrame {
        uint32_t seq = 0;
        size_t bytes = 0;
        uint64_t capturedUs = 0;
        uint64_t sentUs = 0;
    };
    struct WsDepthSample {
        uint64_t timeUs = 0;
        uint64_t totalUs = 0;
        uint64_t networkUs = 0;
        uint64_t waitUs = 0;
    };
    std::function<bool(const uint8_t*, size_t)> wsSendBinary_;
    std::function<bool(const char*, size_t)> wsSendText_;
    std::chrono::steady_clock::time_point wsEpoch_ = std::chrono::steady_clock::now();
    int wsWidth_ = 0;
    int wsHeight_ = 0;
    mutable std::mutex wsFlowMutex_;
    std::deque<WsFrame> wsFrames_;
    std::deque<WsDepthSample> wsDepth_;
    size_t wsBytes_ = 0;
    uint32_t wsSeq_ = 0;
    uint64_t wsLastProgressUs_ = 0;
    uint64_t wsLastDecreaseUs_ = 0;
    uint64_t wsLastIncreaseUs_ = 0;
    uint64_t wsSampleStartUs_ = 0;
    uint64_t wsSampleBytes_ = 0;
    uint64_t wsSampleAcks_ = 0;
    uint64_t wsSamplePrevSentUs_ = 0;
    uint64_t wsDropped_ = 0;
    double wsGoodputBps_ = 0;
    bool wsWaitKey_ = false;
    std::mutex wsControlMutex_;
    uint64_t wsControlId_ = 0;
    std::function<bool(const char*, size_t)> wsControlSender_;
    Input input_;
    tailrtc_t* transport_ = nullptr;
    tailrtc_video_codec_t negotiatedCodec_ = TAILRTC_CODEC_H264;
    CaptureFitPolicy fitPolicy_{};
    std::unique_ptr<VideoPipeline> video_;
    Loopback loopback_;

    int fps_, maxBitrate_, startBitrate_;
    std::atomic_bool offered_{false};
    bool rateConfigured_ = false;
    std::string remoteIceUfrag_;
    std::string remoteIcePwd_;
    std::chrono::steady_clock::time_point created_ = std::chrono::steady_clock::now();
    std::atomic_bool connected_{false};
    std::atomic_bool closed_{false};
    std::atomic_bool dcOpen_{false};
    std::atomic<uint64_t> connectedAtMs_{0};
    std::atomic<uint64_t> lastKeyframeReqMs_{0};
    std::atomic<uint64_t> lastSasReqMs_{0};
    std::atomic<uint64_t> peerEventCount_{0};
    bool timerPeriodActive_ = false;
    std::atomic<int> maxBitrateAtomic_{25000000};
    std::atomic<int> lastTargetBitrate_{4000000};
    mutable std::mutex negotiation_;
    std::mutex videoMutex_;
    mutable std::mutex displayIdMutex_;
    mutable std::mutex livenessMutex_;
    mutable ActiveStreamLivenessState liveness_;
    std::string displayId_;
};
} // namespace tv
