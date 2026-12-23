#include <winsock2.h>
#include "WsSessionRoute.h"
#include "Json.h"
#include "Service.h"
#include "WinFs.h"
#include <bcrypt.h>
#include <objbase.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

namespace tv::host_detail {
namespace {
using Clock = std::chrono::steady_clock;

std::string toLowerCopy(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool isLoopbackRequest(const Req& r) {
    if (r.remote_addr != "127.0.0.1") return false;
    std::string host = toLowerCopy(r.get_header_value("Host"));
    if (const auto colon = host.find(':'); colon != std::string::npos) host.resize(colon);
    return host == "localhost" || host == "127.0.0.1";
}

bool generateId(std::string& out, std::string* err = nullptr) {
    GUID value{};
    HRESULT hr = CoCreateGuid(&value);
    if (FAILED(hr)) {
        if (err) *err = "Session ID";
        return false;
    }
    wchar_t str[40]{};
    StringFromGUID2(value, str, 40);
    out.clear();
    for (auto c : std::wstring_view(str).substr(1, 36)) out += char(c);
    return true;
}

bool parseFrameRate(JsonVal value, int& out, std::string* err = nullptr) {
    if (value.isInt()) {
        int64_t v = value.i64();
        for (int fps : {30, 60, 90, 120}) if (v == fps) { out = fps; return true; }
    }
    if (err) *err = "Unsupported frame rate";
    return false;
}

bool parseBitrateLimit(JsonVal body, int& out, std::string* err = nullptr) {
    auto value = body["maxBitrateMbps"];
    if (value.isNull()) { out = 50000000; return true; }
    if (!value.isInt()) {
        if (err) *err = "Expected an integer bitrate limit";
        return false;
    }
    out = int(std::clamp(value.num(), 1., 50.)) * 1000000;
    return true;
}

std::string timestamp() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

void appendHostLog(const wchar_t* name, const std::string& line) {
    const std::wstring dir = hostLogsDir();
    if (dir.empty() || !fs::createDirectories(dir)) return;
    const std::wstring path = fs::join(dir, name);
    std::string entry = timestamp() + " " + line + "\n";
    static std::mutex logMutex;
    std::lock_guard lock(logMutex);
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    size_t done = 0;
    while (done < entry.size()) {
        DWORD written = 0;
        DWORD want = static_cast<DWORD>(std::min<size_t>(entry.size() - done, 1024u * 1024u));
        if (!WriteFile(f, entry.data() + done, want, &written, nullptr) || written == 0) break;
        done += written;
    }
    CloseHandle(f);
}

void logWs(const std::string& line) { appendHostLog(L"ws-session.log", line); }
void logControl(const std::string& line) { appendHostLog(L"ws-control.log", line); }
std::atomic<uint64_t> gNextControlId{1};

bool sendAllRaw(SOCKET s, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        int chunk = static_cast<int>(std::min<size_t>(len - off, 1u << 20));
        int n = ::send(s, data + off, chunk, 0);
        if (n == SOCKET_ERROR || n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool base64Encode(const uint8_t* data, size_t len, std::string& out) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    out.clear();
    out.reserve((len + 2) / 3 * 4);
    size_t i = 0;
    while (i + 3 <= len) {
        const uint32_t v = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8) | data[i + 2];
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
        out += kAlphabet[v & 63];
        i += 3;
    }
    if (i < len) {
        uint32_t v = uint32_t(data[i]) << 16;
        if (i + 1 < len) v |= uint32_t(data[i + 1]) << 8;
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += (i + 1 < len) ? kAlphabet[(v >> 6) & 63] : '=';
        out += '=';
    }
    return true;
}

bool sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) != 0) return false;
    DWORD objLen = 0, hashLen = 0, got = 0;
    bool ok = BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen),
                                sizeof(objLen), &got, 0) == 0 &&
              BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen),
                                sizeof(hashLen), &got, 0) == 0 &&
              hashLen == 20;
    std::vector<UCHAR> obj(objLen);
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (ok) ok = BCryptCreateHash(alg, &hash, obj.data(), objLen, nullptr, 0, 0) == 0;
    if (ok && len > 0) {
        ok = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<uint8_t*>(data)),
                            static_cast<ULONG>(len), 0) == 0;
    }
    if (ok) ok = BCryptFinishHash(hash, out, 20, 0) == 0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

std::string wsAcceptKey(const std::string& key) {
    static constexpr std::string_view kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::string input = key + std::string(kGuid);
    uint8_t digest[20]{};
    std::string encoded;
    if (!sha1(reinterpret_cast<const uint8_t*>(input.data()), input.size(), digest)) return {};
    base64Encode(digest, sizeof(digest), encoded);
    return encoded;
}

class WsConn {
public:
    enum class ReadResult { Ok, Timeout, Closed, Error };

    explicit WsConn(SOCKET s) : s_(s) {}

    bool writeText(const std::string& text) {
        std::lock_guard lock(writeMutex_);
        if (closed_) return false;
        return writeFrameLocked(0x1, text.data(), text.size());
    }
    bool writeBinary(const uint8_t* data, size_t len) {
        std::lock_guard lock(writeMutex_);
        if (closed_) return false;
        return writeFrameLocked(0x2, data, len);
    }
    bool writeClose() {
        std::lock_guard lock(writeMutex_);
        if (closeSent_ || closed_) return false;
        closeSent_ = true;
        return writeFrameLocked(0x8, nullptr, 0);
    }
    void markClosed() {
        std::lock_guard lock(writeMutex_);
        closed_ = true;
    }
    bool failed() const { return writeFailed_.load(std::memory_order_relaxed); }

    ReadResult readMessage(std::vector<uint8_t>& payload, uint8_t& opcode, int timeoutMs,
                           const std::atomic<bool>* stop) {
        payload.clear();
        opcode = 0;
        const auto deadline = Clock::now() + std::chrono::milliseconds(std::max(1, timeoutMs));
        for (;;) {
            if (stop && stop->load(std::memory_order_relaxed)) return ReadResult::Closed;
            if (buf_.size() < 2) {
                if (!fillTo(2, deadline, stop)) return idleResult();
                continue;
            }
            const uint8_t b0 = buf_[0];
            const uint8_t b1 = buf_[1];
            const bool fin = (b0 & 0x80u) != 0;
            const uint8_t op = b0 & 0x0fu;
            const bool masked = (b1 & 0x80u) != 0;
            size_t header = 2;
            size_t len = b1 & 0x7fu;
            if (len == 126) {
                if (buf_.size() < 4) {
                    if (!fillTo(4, deadline, stop)) return idleResult();
                    continue;
                }
                len = (size_t(buf_[2]) << 8) | buf_[3];
                header = 4;
            } else if (len == 127) {
                if (buf_.size() < 10) {
                    if (!fillTo(10, deadline, stop)) return idleResult();
                    continue;
                }
                uint64_t v = 0;
                for (int i = 0; i < 8; ++i) v = (v << 8) | buf_[2 + i];
                if (v > (64u << 20)) return ReadResult::Error;
                len = static_cast<size_t>(v);
                header = 10;
            }
            const size_t maskOff = header;
            if (masked) header += 4;
            if (buf_.size() < header + len) {
                if (!fillTo(header + len, deadline, stop)) return idleResult();
                continue;
            }
            std::vector<uint8_t> data(len);
            const uint8_t* src = buf_.data() + header;
            if (masked && len > 0) {
                const uint8_t* mask = buf_.data() + maskOff;
                for (size_t i = 0; i < len; ++i) data[i] = src[i] ^ mask[i & 3u];
            } else if (len > 0) {
                std::memcpy(data.data(), src, len);
            }
            buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(header + len));

            if (op == 0x9) { // ping
                std::lock_guard lock(writeMutex_);
                writeFrameLocked(0xA, data.data(), data.size());
                continue;
            }
            if (op == 0xA) continue; // pong
            if (op == 0x8) {
                std::lock_guard lock(writeMutex_);
                if (!closeSent_) {
                    closeSent_ = true;
                    writeFrameLocked(0x8, nullptr, 0);
                }
                return ReadResult::Closed;
            }
            if (op == 0x0 && !fragmentOpen_) return ReadResult::Error;
            if (op == 0x0) {
                fragmented_.insert(fragmented_.end(), data.begin(), data.end());
                if (fragmented_.size() > (64u << 20)) return ReadResult::Error;
                if (!fin) continue;
                payload = std::move(fragmented_);
                opcode = fragmentOpcode_;
                fragmented_.clear();
                fragmentOpen_ = false;
                return ReadResult::Ok;
            }
            if (op != 0x1 && op != 0x2) return ReadResult::Error;
            if (!fin) {
                fragmentOpen_ = true;
                fragmentOpcode_ = op;
                fragmented_ = std::move(data);
                continue;
            }
            payload = std::move(data);
            opcode = op;
            return ReadResult::Ok;
        }
    }

private:
    ReadResult idleResult() const {
        if (ioError_) return ReadResult::Error;
        if (peerClosed_) return ReadResult::Closed;
        return ReadResult::Timeout;
    }

    bool waitReadable(Clock::time_point deadline, const std::atomic<bool>* stop) {
        for (;;) {
            if (stop && stop->load(std::memory_order_relaxed)) {
                peerClosed_ = true;
                return false;
            }
            const auto now = Clock::now();
            if (now >= deadline) return false;
            const auto remainMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const long sliceMs = static_cast<long>(std::max<long long>(1, std::min<long long>(remainMs, 100)));
            fd_set set{};
            FD_ZERO(&set);
            FD_SET(s_, &set);
            timeval tv{static_cast<long>(sliceMs / 1000), static_cast<long>((sliceMs % 1000) * 1000)};
            const int r = ::select(0, &set, nullptr, nullptr, &tv);
            if (r > 0) return true;
            if (r == SOCKET_ERROR) {
                ioError_ = true;
                return false;
            }
        }
    }

    bool fillTo(size_t need, Clock::time_point deadline, const std::atomic<bool>* stop) {
        while (buf_.size() < need) {
            if (Clock::now() >= deadline) return false;
            if (!waitReadable(deadline, stop)) return false;
            uint8_t tmp[8192];
            const int n = ::recv(s_, reinterpret_cast<char*>(tmp), sizeof(tmp), 0);
            if (n == 0) {
                peerClosed_ = true;
                return false;
            }
            if (n == SOCKET_ERROR) {
                const int err = WSAGetLastError();
                if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) continue;
                ioError_ = true;
                return false;
            }
            buf_.insert(buf_.end(), tmp, tmp + n);
        }
        return true;
    }

    bool writeFrameLocked(uint8_t opcode, const void* data, size_t len) {
        uint8_t header[10];
        size_t hlen = 0;
        header[hlen++] = static_cast<uint8_t>(0x80u | (opcode & 0x0fu));
        if (len <= 125) {
            header[hlen++] = static_cast<uint8_t>(len);
        } else if (len <= 0xffff) {
            header[hlen++] = 126;
            header[hlen++] = static_cast<uint8_t>((len >> 8) & 0xff);
            header[hlen++] = static_cast<uint8_t>(len & 0xff);
        } else {
            header[hlen++] = 127;
            for (int i = 7; i >= 0; --i) header[hlen++] = static_cast<uint8_t>((uint64_t(len) >> (8 * i)) & 0xff);
        }
        if (!sendAllRaw(s_, reinterpret_cast<const char*>(header), hlen)) {
            writeFailed_.store(true, std::memory_order_relaxed);
            return false;
        }
        if (len > 0 && data && !sendAllRaw(s_, static_cast<const char*>(data), len)) {
            writeFailed_.store(true, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    SOCKET s_;
    std::atomic<bool> writeFailed_{false};
    std::mutex writeMutex_;
    bool closeSent_ = false;
    bool closed_ = false;
    std::vector<uint8_t> buf_;
    std::vector<uint8_t> fragmented_;
    bool fragmentOpen_ = false;
    uint8_t fragmentOpcode_ = 0;
    bool ioError_ = false;
    bool peerClosed_ = false;
};

void sendWsError(std::shared_ptr<WsConn>& conn, const std::string& message, const char* code = nullptr) {
    auto doc = MutJsonDoc::object();
    doc.root().set("type", "ws-error").set("error", message);
    if (code && *code) doc.root().set("code", code);
    conn->writeText(doc.dump());
    conn->writeClose();
}

void runWsSession(SOCKET sock, Req req, bool isDirect, bool test, bool allowLocal, std::string owner,
                  const std::function<std::vector<Display>()>& available,
                  std::mutex& mutex, Rtc& rtc, SessionMap& sessions, DirectConfig& directCfg,
                  std::string& lastSessionError, uint64_t& lastSessionErrorAtMs,
                  const std::atomic<bool>* stopFlag, const std::string& accept) {
    const std::string response = "HTTP/1.1 101 Switching Protocols\r\n"
                                 "Upgrade: websocket\r\n"
                                 "Connection: Upgrade\r\n"
                                 "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
    if (!sendAllRaw(sock, response.data(), response.size())) return;
    auto conn = std::make_shared<WsConn>(sock);
    logWs("connect owner=" + owner + " direct=" + (isDirect ? "1" : "0") +
          " remote=" + req.remote_addr + ":" + std::to_string(req.remote_port));

    std::vector<uint8_t> payload;
    uint8_t opcode = 0;
    auto init = conn->readMessage(payload, opcode, 10000, stopFlag);
    if (init != WsConn::ReadResult::Ok || opcode != 0x1) {
        sendWsError(conn, "Expected ws-offer");
        return;
    }
    auto offerDoc = JsonDoc::parse(std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()));
    if (!offerDoc || !offerDoc.root().isObject() || offerDoc["type"].str() != "ws-offer") {
        sendWsError(conn, "Invalid ws-offer");
        return;
    }
    auto offer = offerDoc.root();
    if (!offer["displayID"].isString()) {
        sendWsError(conn, "Missing displayID");
        return;
    }
    const std::string displayID = offer.str("displayID");
    int fps = 60, cap = 50000000;
    std::string parseErr;
    if (!offer["fps"].isNull() && !parseFrameRate(offer["fps"], fps, &parseErr)) {
        sendWsError(conn, parseErr);
        return;
    }
    if (!parseBitrateLimit(offer, cap, &parseErr)) {
        sendWsError(conn, parseErr);
        return;
    }
    const bool showCursor = offer.boolean("showCursor", false);
    logWs("offer owner=" + owner + " display=" + displayID + " fps=" + std::to_string(fps) +
          " cap=" + std::to_string(cap) + " cursor=" + (showCursor ? "1" : "0"));
    if (!test) wakeDisplay();

    std::string key, idErr;
    if (!generateId(key, &idErr)) {
        sendWsError(conn, idErr);
        return;
    }
    if (isDirect && (!directCfg.enabled || !isDirectCookieValid(req, directCfg.token))) {
        sendWsError(conn, "Authentication required.", "auth-required");
        return;
    }

    std::vector<Display> outputs;
    bool limitReached = false;
    {
        std::lock_guard lock(mutex);
        limitReached = sessions.size() >= 8;
        if (!limitReached) outputs = available();
    }
    if (limitReached) {
        sendWsError(conn, "Host session limit reached");
        return;
    }
    auto displayIt = std::find_if(outputs.begin(), outputs.end(),
                                  [&](const auto& d) { return d.id == displayID; });
    if (displayIt == outputs.end()) {
        sendWsError(conn, "Display unavailable");
        return;
    }
    const Display targetDisplay = *displayIt;

    auto session = std::make_shared<Session>(rtc, targetDisplay, fps, cap, showCursor, true);
    if (!session->valid()) {
        sendWsError(conn, "Session initialization failed");
        return;
    }
    session->setWsSender(
        [conn](const uint8_t* data, size_t len) { return conn->writeBinary(data, len); },
        [conn](const char* data, size_t len) { return conn->writeText(std::string(data, len)); });
    int rejectStatus = 0;
    const char* rejectMsg = nullptr;
    std::vector<std::shared_ptr<Session>> staleSessions;
    {
        std::lock_guard lock(mutex);
        for (auto it = sessions.begin(); it != sessions.end();) {
            const auto diag = it->second.session ? it->second.session->diagnostics() : SessionDiag{};
            const bool liveSession = diag.connectionState == "connected" && it->second.session &&
                                     !it->second.session->expired();
            if (!liveSession && it->second.owner == owner && it->second.direct == isDirect &&
                it->second.displayID == targetDisplay.id) {
                staleSessions.push_back(std::move(it->second.session));
                it = sessions.erase(it);
            } else {
                ++it;
            }
        }
        if (sessions.size() >= 8) {
            rejectStatus = 429;
            rejectMsg = "Host session limit reached";
        } else if (isDirect && (!directCfg.enabled || !isDirectCookieValid(req, directCfg.token))) {
            rejectStatus = 401;
            rejectMsg = "Authentication required.";
        } else {
            sessions.emplace(key, Active{owner, targetDisplay.id, {}, isDirect, session});
        }
    }
    staleSessions.clear();
    if (rejectStatus != 0) {
        logWs("reject session=" + key + " status=" + std::to_string(rejectStatus) + " error=" + rejectMsg);
        sendWsError(conn, rejectMsg);
        return;
    }

    session->startWsStream();
    auto ready = MutJsonDoc::object();
    ready.root().set("type", "ws-ready")
              .set("sessionID", key)
              .set("fps", fps)
              .set("width", session->wsWidth())
              .set("height", session->wsHeight())
              .set("targetBitrate", session->currentTargetBitrate());
    if (!conn->writeText(ready.dump())) {
        logWs("ready-write-failed session=" + key);
        std::lock_guard lock(mutex);
        sessions.erase(key);
        return;
    }
    logWs("ready session=" + key + " targetBitrate=" + std::to_string(session->currentTargetBitrate()));

    const char* closeReason = "unknown";
    while (true) {
        if (session->expired()) { closeReason = "session-closed"; break; }
        if (session->wsFlowTimedOut()) { closeReason = "flow-timeout"; break; }
        if (stopFlag && stopFlag->load(std::memory_order_relaxed)) { closeReason = "server-stop"; break; }
        auto res = conn->readMessage(payload, opcode, 250, stopFlag);
        if (res == WsConn::ReadResult::Timeout) continue;
        if (res == WsConn::ReadResult::Closed) { closeReason = "peer-close"; break; }
        if (res != WsConn::ReadResult::Ok) { closeReason = "read-error"; break; }
        if (opcode == 0x1) {
            std::string_view text(reinterpret_cast<const char*>(payload.data()), payload.size());
            bool intercepted = false;
            if (!text.empty() && text.front() == '{' && text.find("\"ws-") != std::string_view::npos) {
                if (auto doc = JsonDoc::parse(text); doc && doc.root().isObject()) {
                    const std::string type = doc.root().str("type");
                    if (type == "ws-ack") {
                        const int64_t seq = doc.root()["seq"].i64();
                        const int64_t waitUs = doc.root()["waitUs"].i64();
                        if (seq > 0 && seq <= 0xffffffffLL) {
                            session->handleWsAck(static_cast<uint32_t>(seq),
                                                 static_cast<uint32_t>(std::clamp<int64_t>(waitUs, 0, 0xffffffffLL)));
                        }
                        intercepted = true;
                    }
                }
            }
            if (!intercepted) session->handlePeerMessage(payload.data(), payload.size());
        } else if (opcode == 0x2) {
            session->handlePeerMessage(payload.data(), payload.size());
        }
    }

    auto diag = session->diagnostics();
    logWs("close session=" + key + " reason=" + closeReason + " writeFailed=" + (conn->failed() ? "1" : "0") +
          " framesEncoded=" + std::to_string(diag.framesEncoded) + " state=" + diag.connectionState +
          " error=" + diag.error);
    {
        std::lock_guard lock(mutex);
        if (auto it = sessions.find(key); it != sessions.end() && it->second.session == session) {
            sessions.erase(it);
        }
    }
    session->close();
    session.reset();
    conn->writeClose();
    conn->markClosed();
}

void runWsControl(SOCKET sock, Req req, bool isDirect, bool test, std::string owner,
                  const std::function<std::vector<Display>()>& available,
                  std::mutex& mutex, Rtc& rtc, SessionMap& sessions,
                  DirectConfig& directCfg, const std::atomic<bool>* stopFlag, const std::string& accept) {
    const std::string response = "HTTP/1.1 101 Switching Protocols\r\n"
                                 "Upgrade: websocket\r\n"
                                 "Connection: Upgrade\r\n"
                                 "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
    if (!sendAllRaw(sock, response.data(), response.size())) return;
    auto conn = std::make_shared<WsConn>(sock);
    logControl("connect owner=" + owner + " direct=" + (isDirect ? "1" : "0") +
               " remote=" + req.remote_addr + ":" + std::to_string(req.remote_port));

    std::vector<uint8_t> payload;
    uint8_t opcode = 0;
    auto init = conn->readMessage(payload, opcode, 10000, stopFlag);
    if (init != WsConn::ReadResult::Ok || opcode != 0x1) {
        sendWsError(conn, "Expected control-offer");
        return;
    }
    auto offerDoc = JsonDoc::parse(std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()));
    if (!offerDoc || !offerDoc.root().isObject() || offerDoc.root()["type"].str() != "control-offer") {
        sendWsError(conn, "Invalid control-offer");
        return;
    }
    const std::string sessionID = offerDoc.root().str("sessionID");
    const std::string displayID = offerDoc.root().str("displayID");
    std::shared_ptr<Session> session;
    bool standalone = false;
    if (!sessionID.empty()) {
        std::lock_guard lock(mutex);
        auto it = sessions.find(sessionID);
        if (it == sessions.end() || !it->second.session) {
            sendWsError(conn, "Unknown session", "unknown-session");
            return;
        }
        session = it->second.session;
    } else if (!displayID.empty()) {
        std::vector<Display> outputs = available();
        auto displayIt = std::find_if(outputs.begin(), outputs.end(), [&](const auto& d) { return d.id == displayID; });
        if (displayIt == outputs.end()) {
            sendWsError(conn, "Display unavailable");
            return;
        }
        if (!test) wakeDisplay();
        session = std::make_shared<Session>(rtc, *displayIt, 60, 50000000, false, true);
        if (!session->valid()) {
            sendWsError(conn, "Session initialization failed");
            return;
        }
        standalone = true;
    } else {
        sendWsError(conn, "Missing sessionID or displayID");
        return;
    }

    const uint64_t controlId = gNextControlId.fetch_add(1, std::memory_order_relaxed);
    session->setWsControlSender(controlId, [conn](const char* data, size_t len) {
        return conn->writeText(std::string(data, len));
    });
    auto ready = MutJsonDoc::object();
    ready.root().set("type", "control-ready");
    if (!sessionID.empty()) ready.root().set("sessionID", sessionID);
    conn->writeText(ready.dump());
    logControl("ready control=" + std::to_string(controlId) +
               (standalone ? " display=" + displayID : " session=" + sessionID));

    const char* closeReason = "unknown";
    while (true) {
        if (session->expired()) { closeReason = "session-closed"; break; }
        if (stopFlag && stopFlag->load(std::memory_order_relaxed)) { closeReason = "server-stop"; break; }
        auto res = conn->readMessage(payload, opcode, 250, stopFlag);
        if (res == WsConn::ReadResult::Timeout) continue;
        if (res == WsConn::ReadResult::Closed) { closeReason = "peer-close"; break; }
        if (res != WsConn::ReadResult::Ok) { closeReason = "read-error"; break; }
        if (opcode == 0x1 || opcode == 0x2) {
            session->handlePeerMessage(payload.data(), payload.size());
        }
    }
    session->clearWsControlSender(controlId);
    logControl("close control=" + std::to_string(controlId) + " reason=" + closeReason +
               " writeFailed=" + (conn->failed() ? "1" : "0"));
    if (standalone) session->close();
    session.reset();
    conn->writeClose();
    conn->markClosed();
}

} // namespace

void registerWsSessionRoute(http::Server& srv, bool isDirect, const bool& test, bool allowLocal,
                            const std::function<bool(const Req&)>& local,
                            const std::function<std::vector<Display>()>& available,
                            std::mutex& mutex, Rtc& rtc, SessionMap& sessions,
                            DirectConfig& directCfg, std::string& lastSessionError,
                            uint64_t& lastSessionErrorAtMs) {
    srv.Get("/ws/session", [&, isDirect, test, allowLocal](const Req& r, Res& res) {
        if (!isLoopbackRequest(r)) {
            return replyError(res, "WebSocket transport is only available on localhost", 403);
        }
        const bool localRequest = !isDirect && local(r);
        if (!test && !allowLocal && localRequest) {
            return replyError(res, "Open TailRemote from another tailnet device", 403);
        }
        const std::string upgrade = toLowerCopy(r.get_header_value("Upgrade"));
        const std::string key = r.get_header_value("Sec-WebSocket-Key");
        if (upgrade.find("websocket") == std::string::npos || key.empty()) {
            return replyError(res, "WebSocket upgrade required", 426);
        }
        if (isDirect) {
            bool directEnabled = false;
            std::string directToken;
            {
                std::lock_guard lock(mutex);
                directEnabled = directCfg.enabled;
                directToken = directCfg.token;
            }
            if (!directEnabled || directToken.empty() || !isDirectCookieValid(r, directToken)) {
                return replyError(res, "Authentication required.", 401);
            }
        }
        const std::string accept = wsAcceptKey(key);
        if (accept.empty()) return replyError(res, "WebSocket handshake failed", 500);
        Req reqCopy = r;
        std::string owner = isDirect ? directPeerIP(r) : peerIP(r);
        const std::atomic<bool>* stopFlag = res.stopFlag;
        res.hijack = [&, reqCopy, isDirect, test, owner, accept, stopFlag](SOCKET sock) {
            runWsSession(sock, reqCopy, isDirect, test, allowLocal, owner, available, mutex, rtc, sessions,
                         directCfg, lastSessionError, lastSessionErrorAtMs, stopFlag, accept);
        };
    });
    srv.Get("/control", [&, isDirect, test, allowLocal](const Req& r, Res& res) {
        if (!isLoopbackRequest(r)) {
            return replyError(res, "WebSocket transport is only available on localhost", 403);
        }
        const bool localRequest = !isDirect && local(r);
        if (!test && !allowLocal && localRequest) {
            return replyError(res, "Open TailRemote from another tailnet device", 403);
        }
        const std::string upgrade = toLowerCopy(r.get_header_value("Upgrade"));
        const std::string key = r.get_header_value("Sec-WebSocket-Key");
        if (upgrade.find("websocket") == std::string::npos || key.empty()) {
            return replyError(res, "WebSocket upgrade required", 426);
        }
        if (isDirect) {
            bool directEnabled = false;
            std::string directToken;
            {
                std::lock_guard lock(mutex);
                directEnabled = directCfg.enabled;
                directToken = directCfg.token;
            }
            if (!directEnabled || directToken.empty() || !isDirectCookieValid(r, directToken)) {
                return replyError(res, "Authentication required.", 401);
            }
        }
        const std::string accept = wsAcceptKey(key);
        if (accept.empty()) return replyError(res, "WebSocket handshake failed", 500);
        Req reqCopy = r;
        std::string owner = isDirect ? directPeerIP(r) : peerIP(r);
        const std::atomic<bool>* stopFlag = res.stopFlag;
        res.hijack = [&, reqCopy, isDirect, test, owner, accept, stopFlag](SOCKET sock) {
            runWsControl(sock, reqCopy, isDirect, test, owner, available, mutex, rtc, sessions,
                         directCfg, stopFlag, accept);
        };
    });
    srv.Post("/api/client-log", [&, isDirect](const Req& r, Res& res) {
        std::string line = r.body.substr(0, 8192);
        for (auto& c : line) {
            if (c == '\r' || c == '\n') c = ' ';
        }
        const std::string owner = isDirect ? directPeerIP(r) : peerIP(r);
        appendHostLog(L"client.log", owner + " " + line);
        replyEmpty(res);
    });
}

} // namespace tv::host_detail
