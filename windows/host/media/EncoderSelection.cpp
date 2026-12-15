#include "Encoder.h"
#include "EncoderSelection.h"
#include "SmallContainers.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <tuple>
#include <d3d10.h>
#include <dxgi1_6.h>

namespace tv {
namespace {
using Clock = std::chrono::steady_clock;
struct Candidate { std::string name, label; ComPtr<ID3D11Device> device; };
struct Measured { Candidate candidate; EncoderMetrics metrics; };
using CacheKey = std::tuple<LONG, DWORD, int, int, int, VideoCodec, H264Profile>;
std::mutex cacheMutex;
FlatMap<CacheKey, std::string> cache;

std::string wideAdapterName(const DXGI_ADAPTER_DESC& info) {
    int len = static_cast<int>(wcsnlen(info.Description, 128));
    int bytes = WideCharToMultiByte(CP_UTF8, 0, info.Description, len, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string out(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, info.Description, len, out.data(), bytes, nullptr, nullptr);
    return out;
}

bool measure(Encoder& enc, ID3D11Texture2D* sample, int fps, bool onCaptureGpu, EncoderMetrics& out, std::string* err) {
    constexpr int kProbeFrames = 16;
    FlatMap<int64_t, Clock::time_point> submits;
    std::vector<double> latency;
    std::vector<double> bufferedFrames;
    bool key = false;
    const auto start = Clock::now();
    for (int i = 0; i < kProbeFrames; ++i) {
        int64_t pts = i * 90000 / fps;
        submits.emplace(pts, Clock::now());
        if (!enc.encode(sample, pts, i == 0 || i == 8, [&](const EncodedPacket& p) {
            key |= p.key;
            if (auto it = submits.find(p.pts); it != submits.end() && p.pts > 0) {
                // Burst-submit probe frames to measure per-frame output latency.
                double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - it->second).count();
                double lagMs = (pts - p.pts) / 90.0;
                latency.push_back(std::max(elapsed, lagMs));
                bufferedFrames.push_back(lagMs * fps / 1000.0);
            }
        }, err)) {
            return false;
        }
    }
    const double totalMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    if (!key || latency.size() < 6) {
        if (err) *err = "No usable low-delay stream";
        return false;
    }
    insertionSort(latency.begin(), latency.end());
    insertionSort(bufferedFrames.begin(), bufferedFrames.end());
    out.latencyP95Ms = latency[size_t(std::ceil(.95 * latency.size())) - 1];
    out.bufferedFramesP95 = bufferedFrames[size_t(std::ceil(.95 * bufferedFrames.size())) - 1];
    out.avgFrameMs = totalMs / kProbeFrames;
    out.onCaptureGpu = onCaptureGpu;
    return true;
}
} // namespace

std::unique_ptr<Encoder> selectEncoder(ID3D11Texture2D* sample, UINT vendor, VideoCodec codec, int fps, int bitrate,
                                      std::string& implementation, const std::vector<std::string>& failed,
                                      std::string* err, H264Profile h264Profile) {
    ComPtr<ID3D11Device> source;
    sample->GetDevice(&source);
    D3D11_TEXTURE2D_DESC desc{};
    sample->GetDesc(&desc);
    ComPtr<IDXGIDevice> dxgi;
    if (!setHrError(source.As(&dxgi), "Identify capture device", err)) return nullptr;
    ComPtr<IDXGIAdapter> adapter;
    if (!setHrError(dxgi->GetAdapter(&adapter), "Identify capture adapter", err)) return nullptr;
    DXGI_ADAPTER_DESC info{};
    if (!setHrError(adapter->GetDesc(&info), "Read capture adapter", err)) return nullptr;
    CacheKey key{info.AdapterLuid.HighPart, info.AdapterLuid.LowPart, int(desc.Width), int(desc.Height), fps, codec, h264Profile};
    std::string cached;
    { std::lock_guard lock(cacheMutex); if (auto i = cache.find(key); i != cache.end()) cached = i->second; }
    std::fprintf(stderr, "[codec-select] capture gpu=%s source=%dx%d fps=%d codec=%s profile=%d bitrate=%d cached=%s\n",
                 wideAdapterName(info).c_str(), int(desc.Width), int(desc.Height), fps,
                 codec == VideoCodec::H265 ? "H265" : "H264", int(h264Profile), bitrate,
                 cached.empty() ? "none" : cached.c_str());
    auto open = [&](const Candidate& choice, std::string* openErr) -> std::unique_ptr<Encoder> {
        auto enc = std::make_unique<Encoder>();
        if (!enc->open(source.Get(), choice.name, desc.Width, desc.Height, fps, bitrate, choice.device.Get(), openErr, h264Profile))
            return nullptr;
        return enc;
    };
    std::vector<Measured> ranked;
    std::unique_ptr<Encoder> ready;
    auto tryCandidate = [&](Candidate c, bool onCaptureGpu) {
        if (std::find(failed.begin(), failed.end(), c.label) != failed.end()) {
            std::fprintf(stderr, "[codec-select] %s skipped (previously failed)\n", c.label.c_str());
            return;
        }
        std::string candErr;
        auto encoder = open(c, &candErr);
        if (!encoder) {
            std::fprintf(stderr, "%s: %s\n", c.label.c_str(), candErr.c_str());
            return;
        }
        if (c.label == cached) {
            std::fprintf(stderr, "[codec-select] %s cache hit -> MFT \"%s\" (captureGpu=%d)\n",
                         c.label.c_str(), encoder->friendlyName().c_str(), onCaptureGpu ? 1 : 0);
            implementation = c.label;
            ready = std::move(encoder);
            return;
        }
        EncoderMetrics metrics{};
        if (!measure(*encoder, sample, fps, onCaptureGpu, metrics, &candErr)) {
            std::fprintf(stderr, "%s: %s\n", c.label.c_str(), candErr.c_str());
            return;
        }
        const bool healthy = isEncoderHealthy(metrics, fps);
        const auto rankKey = encoderRankKey(metrics, fps);
        std::fprintf(stderr, "[codec-select] %s MFT \"%s\" captureGpu=%d avg=%.2fms p95=%.2fms bufferedP95=%.2f fps=%d healthy=%d tier=%d\n",
                     c.label.c_str(), encoder->friendlyName().c_str(), onCaptureGpu ? 1 : 0,
                     metrics.avgFrameMs, metrics.latencyP95Ms, metrics.bufferedFramesP95, fps,
                     healthy ? 1 : 0, std::get<0>(rankKey));
        ranked.push_back({std::move(c), metrics});
    };
    for (auto& name : encoders(vendor, codec)) {
        tryCandidate({name, name, source}, true);
        if (ready) return ready;
    }
    std::vector<EncoderMetrics> captureMetrics;
    captureMetrics.reserve(ranked.size());
    for (const auto& m : ranked) captureMetrics.push_back(m.metrics);
    if (shouldProbeFallbackGpus(captureMetrics, fps)) {
        std::fprintf(stderr, "[codec-select] no healthy capture-GPU encoder at %dfps -> probing fallback GPUs\n", fps);
        ComPtr<IDXGIFactory1> factory;
        if (!setHrError(adapter->GetParent(IID_PPV_ARGS(&factory)), "Enumerate fallback GPUs", err)) return nullptr;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> other;
            if (factory->EnumAdapters1(i, &other) != S_OK) break;
            DXGI_ADAPTER_DESC1 d{};
            other->GetDesc1(&d);
            if ((d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
                (d.AdapterLuid.LowPart == info.AdapterLuid.LowPart && d.AdapterLuid.HighPart == info.AdapterLuid.HighPart))
                continue;
            std::fprintf(stderr, "[codec-select] probing fallback GPU%u \"%ls\" vendor=0x%X\n", i, d.Description, d.VendorId);
            ComPtr<ID3D11Device> device;
            if (FAILED(D3D11CreateDevice(other.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)))
                continue;
            ComPtr<ID3D10Multithread> guard;
            if (SUCCEEDED(device.As(&guard))) guard->SetMultithreadProtected(TRUE);
            for (auto& name : encoders(d.VendorId, codec)) {
                tryCandidate({name, name + " (GPU " + std::to_string(i) + ")", device}, false);
                if (ready) return ready;
            }
        }
    }

    insertionSort(ranked.begin(), ranked.end(), [fps](const Measured& a, const Measured& b) {
        return encoderCandidateBetter(a.metrics, b.metrics, fps);
    });
    auto logRanked = [&] {
        for (size_t i = 0; i < ranked.size(); ++i) {
            const auto& m = ranked[i];
            std::fprintf(stderr, "[codec-select] rank %zu/%zu: %s avg=%.2fms p95=%.2fms bufferedP95=%.2f healthy=%d\n",
                         i + 1, ranked.size(), m.candidate.label.c_str(), m.metrics.avgFrameMs,
                         m.metrics.latencyP95Ms, m.metrics.bufferedFramesP95,
                         isEncoderHealthy(m.metrics, fps) ? 1 : 0);
        }
    };
    logRanked();
    const bool healthyHardware = !ranked.empty() && isEncoderHealthy(ranked.front().metrics, fps);
    Candidate software{"h264_mf_software", "h264_mf_software", source};
    const bool softwareFailed = std::find(failed.begin(), failed.end(), software.label) != failed.end();
    if (!healthyHardware) {
        std::fprintf(stderr, "[codec-select] no hardware encoder sustains %dfps (%zu candidate%s)\n", fps,
                     ranked.size(), ranked.size() == 1 ? "" : "s");
        if (codec == VideoCodec::H264 && !softwareFailed) {
            // A degraded hardware encoder caps the stream below the requested frame rate; use the
            // software encoder when it sustains the target fps better.
            std::string swErr;
            auto swProbe = open(software, &swErr);
            if (!swProbe) {
                std::fprintf(stderr, "%s: %s\n", software.label.c_str(), swErr.c_str());
            } else {
                EncoderMetrics swMetrics{};
                if (measure(*swProbe, sample, fps, false, swMetrics, &swErr)) {
                    const bool swHealthy = isEncoderHealthy(swMetrics, fps);
                    std::fprintf(stderr, "[codec-select] software MFT \"%s\" avg=%.2fms p95=%.2fms healthy=%d\n",
                                 swProbe->friendlyName().c_str(), swMetrics.avgFrameMs,
                                 swMetrics.latencyP95Ms, swHealthy ? 1 : 0);
                    if (swHealthy || ranked.empty() || encoderCandidateBetter(swMetrics, ranked.front().metrics, fps)) {
                        ranked.insert(ranked.begin(), Measured{software, swMetrics});
                        insertionSort(ranked.begin(), ranked.end(), [fps](const Measured& a, const Measured& b) {
                            return encoderCandidateBetter(a.metrics, b.metrics, fps);
                        });
                        std::fprintf(stderr, "[codec-select] software encoder measured better at %dfps\n", fps);
                        logRanked();
                    }
                } else {
                    std::fprintf(stderr, "%s: %s\n", software.label.c_str(), swErr.c_str());
                }
            }
        }
    }
    for (auto& m : ranked) {
        if (auto encoder = open(m.candidate, nullptr)) {
            implementation = m.candidate.label;
            { std::lock_guard lock(cacheMutex); cache[key] = implementation; }
            std::fprintf(stderr, "[codec-select] chosen %s MFT \"%s\" at %dfps\n",
                         implementation.c_str(), encoder->friendlyName().c_str(), fps);
            return encoder;
        }
    }
    if (codec == VideoCodec::H265) {
        std::fprintf(stderr, "[codec-select] no hardware HEVC encoder available at %dfps\n", fps);
        if (err) *err = "No hardware HEVC encoder available";
        return nullptr;
    }
    if (softwareFailed) {
        if (err) *err = "All encoders failed on this output";
        return nullptr;
    }
    std::fprintf(stderr, "[codec-select] falling back to software encoder at %dfps\n", fps);
    auto encoder = open(software, err);
    if (!encoder) return nullptr;
    implementation = software.label;
    std::fprintf(stderr, "[codec-select] chosen %s MFT \"%s\" at %dfps\n",
                 implementation.c_str(), encoder->friendlyName().c_str(), fps);
    return encoder;
}

std::unique_ptr<Encoder> selectSoftwareEncoder(int width, int height, VideoCodec codec, int fps, int bitrate,
                                               std::string& implementation, const std::vector<std::string>& failed,
                                               std::string* err, H264Profile h264Profile) {
    if (codec == VideoCodec::H265) {
        if (err) *err = "No hardware HEVC encoder available";
        return nullptr;
    }
    static constexpr const char* kSoftwareLabel = "h264_mf_software";
    if (std::find(failed.begin(), failed.end(), kSoftwareLabel) != failed.end()) {
        if (err) *err = "All encoders failed on this output";
        return nullptr;
    }
    auto encoder = std::make_unique<Encoder>();
    if (!encoder->open(nullptr, kSoftwareLabel, width, height, fps, bitrate, nullptr, err, h264Profile)) {
        return nullptr;
    }
    implementation = kSoftwareLabel;
    return encoder;
}

bool supportsHardwareHEVC() {
    static std::atomic_bool cachedTrue{false};
    if (cachedTrue.load(std::memory_order_acquire)) return true;
    static std::mutex probeMutex;
    std::lock_guard lock(probeMutex);
    if (cachedTrue.load(std::memory_order_acquire)) return true;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    ComPtr<IDXGIFactory6> factory6;
    factory.As(&factory6);
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        HRESULT hr = factory6
            ? factory6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_MINIMUM_POWER, IID_PPV_ARGS(&adapter))
            : factory->EnumAdapters1(i, &adapter);
        if (hr != S_OK) break;
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(adapter->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        ComPtr<ID3D11Device> device;
        if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)))
            continue;
        ComPtr<ID3D10Multithread> guard;
        if (SUCCEEDED(device.As(&guard))) guard->SetMultithreadProtected(TRUE);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = 1280; desc.Height = 720; desc.Format = DXGI_FORMAT_NV12;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        ComPtr<ID3D11Texture2D> sample;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &sample))) continue;
        std::string impl;
        const bool hevcOk = selectEncoder(sample.Get(), d.VendorId, VideoCodec::H265, 60, 4000000, impl, {}) != nullptr;
        std::fprintf(stderr, "[codec-select] hardware HEVC probe: GPU%u \"%ls\" -> %s (%s)\n",
                     i, d.Description, hevcOk ? "supported" : "unsupported", impl.c_str());
        if (hevcOk) {
            cachedTrue.store(true, std::memory_order_release);
            return true;
        }
    }
    return false;
}
} // namespace tv
