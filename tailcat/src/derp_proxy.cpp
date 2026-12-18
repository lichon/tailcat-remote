#define SECURITY_WIN32
#include "../include/tailcat.h"
#include "Json.h"
#include <windows.h>
#include <ws2tcpip.h>
#include <sspi.h>
#include <schannel.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace tailcat {

namespace {

bool headerEquals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

} // namespace

bool Request::hasHeader(std::string_view key) const {
    for (const auto& [name, value] : headers) {
        if (headerEquals(name, key)) return true;
    }
    return false;
}

std::string Request::headerValue(std::string_view key) const {
    for (const auto& [name, value] : headers) {
        if (headerEquals(name, key)) return value;
    }
    return {};
}

void Response::setHeader(std::string key, std::string value) {
    for (auto& [name, existing] : headers) {
        if (name == key) {
            existing = std::move(value);
            return;
        }
    }
    headers.emplace_back(std::move(key), std::move(value));
}

std::string Response::headerValue(std::string_view key) const {
    for (const auto& [name, value] : headers) {
        if (headerEquals(name, key)) return value;
    }
    return {};
}

void Response::setContent(std::string data, std::string type) {
    body = std::move(data);
    setHeader("Content-Type", std::move(type));
}

namespace {

std::string toLower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::wstring utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), out.data(), n);
    return out;
}

std::string wideToUtf8(const std::wstring& value) {
    if (value.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return std::string(s);
}

struct DerpTarget {
    std::string host;
    int port = 443;
    bool secure = true;
    std::string endpoint = "/derp";
};

std::mutex mapMutex;
std::atomic<int> activeDerpTunnels{0};
std::atomic<uint64_t> lastDerpActivityMs{0};
std::string cachedMapUrl;
std::string cachedMapBody;
ULONGLONG cachedMapUntil = 0;
std::mutex localMapMutex;
std::string cachedLocalMapKey;
std::string cachedLocalMapSource;
std::string cachedLocalMapBody;

void noteDerpActivity() {
    lastDerpActivityMs.store(GetTickCount64(), std::memory_order_relaxed);
}

struct DerpTunnelGuard {
    DerpTunnelGuard() {
        activeDerpTunnels.fetch_add(1, std::memory_order_relaxed);
        noteDerpActivity();
    }
    ~DerpTunnelGuard() { activeDerpTunnels.fetch_sub(1, std::memory_order_relaxed); }
};

bool fetchRealMap(const std::string& mapUrl, const FetchText& fetchText, std::string& body, std::string& err,
                  bool bypassCache = false) {
    if (mapUrl.empty()) {
        err = "DERP map URL is not configured";
        return false;
    }
    const std::string& url = mapUrl;
    {
        std::lock_guard lock(mapMutex);
        if (!bypassCache && cachedMapUntil && cachedMapUrl == url && GetTickCount64() < cachedMapUntil) {
            body = cachedMapBody;
            return true;
        }
    }
    if (!fetchText) {
        err = "Could not fetch DERP map: no HTTP fetch callback";
        return false;
    }
    if (!fetchText(url, body, err)) {
        err = "Could not fetch DERP map: " + err;
        return false;
    }
    {
        std::lock_guard lock(mapMutex);
        cachedMapUrl = url;
        cachedMapBody = body;
        cachedMapUntil = GetTickCount64() + 60000;
    }
    return true;
}

bool resolveTarget(const std::string& mapUrl, const FetchText& fetchText, DerpTarget& out, std::string& err) {
    std::string body;
    if (!fetchRealMap(mapUrl, fetchText, body, err)) return false;
    auto doc = tv::JsonDoc::parse(body);
    if (!doc || !doc.root().isObject()) {
        err = "Invalid DERP map JSON";
        return false;
    }
    bool found = false;
    doc.root()["Regions"].forEachObject([&](std::string_view, tv::JsonVal region) {
        if (found) return;
        region["Nodes"].forEachArray([&](tv::JsonVal node) {
            if (found) return;
            const std::string host = node.str("HostName");
            if (host.empty()) return;
            int port = node.i32("DERPPort", 443);
            if (port <= 0 || port > 65535) port = 443;
            const std::string endpoint = node.str("Endpoint");
            out.host = host;
            out.port = port;
            out.secure = port != 80;
            out.endpoint = endpoint.empty() ? "/derp" : endpoint;
            found = true;
        });
    });
    if (!found) {
        err = "DERP map has no usable node";
        return false;
    }
    return true;
}

tv::detail::JsonNode* findField(tv::detail::JsonNode* obj, std::string_view key) {
    if (!obj || obj->kind != tv::detail::JsonKind::Object) return nullptr;
    for (auto& kv : obj->obj) {
        if (kv.first == key) return kv.second.get();
    }
    return nullptr;
}

void setField(tv::detail::JsonNode* obj, const char* key, std::unique_ptr<tv::detail::JsonNode> value) {
    if (!obj || obj->kind != tv::detail::JsonKind::Object || !key || !value) return;
    for (auto& kv : obj->obj) {
        if (kv.first == key) {
            kv.second = std::move(value);
            return;
        }
    }
    obj->obj.emplace_back(key, std::move(value));
}

void eraseField(tv::detail::JsonNode* obj, const char* key) {
    if (!obj || obj->kind != tv::detail::JsonKind::Object || !key) return;
    for (auto it = obj->obj.begin(); it != obj->obj.end(); ++it) {
        if (it->first == key) {
            obj->obj.erase(it);
            return;
        }
    }
}

void sendError(Response& res, int status, const std::string& message) {
    res.status = status;
    res.setContent(message, "text/plain; charset=utf-8");
}

bool isHopByHop(const std::string& name) {
    const std::string lower = toLower(name);
    return lower == "connection" || lower == "keep-alive" || lower == "proxy-authenticate" ||
           lower == "proxy-authorization" || lower == "te" || lower == "trailer" ||
           lower == "transfer-encoding" || lower == "upgrade";
}

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() { if (h) WinHttpCloseHandle(h); }
};

bool rawSendAll(SOCKET s, const char* data, size_t len) {
    while (len > 0) {
        int n = send(s, data, int(std::min<size_t>(len, 65536)), 0);
        if (n <= 0) return false;
        data += n;
        len -= size_t(n);
    }
    return true;
}

struct Upstream {
    SOCKET sock = INVALID_SOCKET;
    bool secure = false;
    bool haveCred = false, haveCtx = false;
    CredHandle cred{};
    CtxtHandle ctx{};
    SecPkgContext_StreamSizes sizes{};
    std::string encPending;
    bool failed = false;
    bool closed = false;

    ~Upstream() { cleanup(); }

    void cleanup() {
        if (haveCtx) {
            DeleteSecurityContext(&ctx);
            haveCtx = false;
        }
        if (haveCred) {
            FreeCredentialsHandle(&cred);
            haveCred = false;
        }
        if (sock != INVALID_SOCKET) {
            closesocket(sock);
            sock = INVALID_SOCKET;
        }
    }

    bool connectTcp(const std::string& host, int port, std::string& err) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* result = nullptr;
        const std::string portText = std::to_string(port);
        if (getaddrinfo(host.c_str(), portText.c_str(), &hints, &result) != 0 || !result) {
            err = "Could not resolve DERP host";
            return false;
        }
        for (addrinfo* ai = result; ai; ai = ai->ai_next) {
            SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (s == INVALID_SOCKET) continue;
            DWORD timeout = 10000;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
            if (connect(s, ai->ai_addr, int(ai->ai_addrlen)) == 0) {
                sock = s;
                break;
            }
            closesocket(s);
        }
        freeaddrinfo(result);
        if (sock == INVALID_SOCKET) {
            err = "Could not connect to DERP host";
            return false;
        }
        return true;
    }

    bool rawReadMore(std::string& out) {
        char buf[16384];
        int n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        out.append(buf, size_t(n));
        return true;
    }

    bool validateServerCert(const std::wstring& hostW, std::string& err) {
        PCCERT_CONTEXT cert = nullptr;
        if (QueryContextAttributesW(&ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &cert) != SEC_E_OK || !cert) {
            err = "Could not get DERP server certificate";
            return false;
        }
        CERT_CHAIN_PARA chainPara{};
        chainPara.cbSize = sizeof(chainPara);
        PCCERT_CHAIN_CONTEXT chain = nullptr;
        if (!CertGetCertificateChain(nullptr, cert, nullptr, nullptr, &chainPara, 0, nullptr, &chain)) {
            CertFreeCertificateContext(cert);
            err = "Could not build DERP server certificate chain";
            return false;
        }
        CERT_CHAIN_POLICY_PARA para{};
        para.cbSize = sizeof(para);
        SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl{};
        ssl.cbSize = sizeof(ssl);
        ssl.dwAuthType = AUTHTYPE_SERVER;
        ssl.pwszServerName = const_cast<wchar_t*>(hostW.c_str());
        para.pvExtraPolicyPara = &ssl;
        CERT_CHAIN_POLICY_STATUS status{};
        status.cbSize = sizeof(status);
        const BOOL ok = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &para, &status);
        CertFreeCertificateChain(chain);
        CertFreeCertificateContext(cert);
        if (!ok || status.dwError != 0) {
            err = "DERP server certificate validation failed";
            return false;
        }
        return true;
    }

    bool handshake(const std::string& host, std::string& err) {
        const std::wstring hostW = utf8ToWide(host);
        SCHANNEL_CRED credData{};
        credData.dwVersion = SCHANNEL_CRED_VERSION;
        credData.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
        credData.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
        if (AcquireCredentialsHandleW(nullptr, const_cast<wchar_t*>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND,
                                      nullptr, &credData, nullptr, nullptr, &cred, nullptr) != SEC_E_OK) {
            err = "Could not initialize TLS credentials";
            return false;
        }
        haveCred = true;

        const DWORD reqFlags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                               ISC_RET_EXTENDED_ERROR | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
        DWORD outFlags = 0;
        SECURITY_STATUS ss = SEC_E_INCOMPLETE_MESSAGE;
        bool needMore = false;
        for (int round = 0; round < 64; ++round) {
            if (needMore) {
                if (!rawReadMore(encPending)) {
                    err = "DERP upstream closed during TLS handshake";
                    return false;
                }
                needMore = false;
            }
            std::string input = encPending;
            encPending.clear();
            SecBuffer inBufs[2] = {
                {DWORD(input.size()), SECBUFFER_TOKEN, input.empty() ? nullptr : input.data()},
                {0, SECBUFFER_EMPTY, nullptr}
            };
            SecBufferDesc inDesc{SECBUFFER_VERSION, input.empty() ? 0u : 2u, inBufs};
            SecBuffer outBuf{SECBUFFER_TOKEN, 0, nullptr};
            SecBufferDesc outDesc{SECBUFFER_VERSION, 1, &outBuf};
            ss = InitializeSecurityContextW(&cred, haveCtx ? &ctx : nullptr, const_cast<wchar_t*>(hostW.c_str()),
                                            reqFlags, 0, 0, input.empty() ? nullptr : &inDesc, 0, &ctx, &outDesc,
                                            &outFlags, nullptr);
            if (!haveCtx && ss != SEC_E_INCOMPLETE_MESSAGE && ss != SEC_E_INVALID_HANDLE) haveCtx = true;
            if (outBuf.cbBuffer > 0 && outBuf.pvBuffer) {
                const bool ok = rawSendAll(sock, static_cast<const char*>(outBuf.pvBuffer), outBuf.cbBuffer);
                FreeContextBuffer(outBuf.pvBuffer);
                if (!ok) {
                    err = "Could not write TLS handshake";
                    return false;
                }
            }
            bool hasExtra = false;
            std::string extraData;
            for (const auto& buf : inBufs) {
                if (buf.BufferType == SECBUFFER_EXTRA && buf.cbBuffer > 0) {
                    const char* base = input.data();
                    const char* ptr = static_cast<const char*>(buf.pvBuffer);
                    if (ptr >= base && ptr + buf.cbBuffer <= base + input.size()) {
                        extraData.assign(ptr, buf.cbBuffer);
                    } else if (buf.cbBuffer <= input.size()) {
                        extraData.assign(input.data() + input.size() - buf.cbBuffer, buf.cbBuffer);
                    }
                    hasExtra = true;
                    break;
                }
            }
            if (ss == SEC_E_OK) {
                if (hasExtra) encPending = std::move(extraData);
                if (!validateServerCert(hostW, err)) return false;
                if (QueryContextAttributesW(&ctx, SECPKG_ATTR_STREAM_SIZES, &sizes) != SEC_E_OK) {
                    err = "Could not query TLS stream sizes";
                    return false;
                }
                return true;
            }
            if (ss == SEC_I_CONTINUE_NEEDED) {
                if (hasExtra) encPending = std::move(extraData);
                needMore = encPending.empty();
                continue;
            }
            if (ss == SEC_E_INCOMPLETE_MESSAGE) {
                encPending = std::move(input);
                needMore = true;
                continue;
            }
            err = "TLS handshake failed (" + std::to_string(static_cast<long>(ss)) + ")";
            return false;
        }
        err = "TLS handshake timed out";
        return false;
    }

    bool sendData(const char* data, size_t len, std::string& err) {
        if (!secure) {
            if (!rawSendAll(sock, data, len)) {
                err = "DERP upstream write failed";
                return false;
            }
            return true;
        }
        const size_t maxMsg = sizes.cbMaximumMessage ? sizes.cbMaximumMessage : 16384;
        size_t off = 0;
        while (off < len) {
            const size_t chunk = std::min(len - off, maxMsg);
            std::vector<unsigned char> buf(size_t(sizes.cbHeader) + chunk + size_t(sizes.cbTrailer));
            std::memcpy(buf.data() + sizes.cbHeader, data + off, chunk);
            SecBuffer bufs[3] = {
                {sizes.cbHeader, SECBUFFER_STREAM_HEADER, buf.data()},
                {DWORD(chunk), SECBUFFER_DATA, buf.data() + sizes.cbHeader},
                {sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, buf.data() + sizes.cbHeader + chunk}
            };
            SecBufferDesc desc{SECBUFFER_VERSION, 3, bufs};
            if (EncryptMessage(&ctx, 0, &desc, 0) != SEC_E_OK) {
                err = "TLS encrypt failed";
                return false;
            }
            if (!rawSendAll(sock, static_cast<const char*>(bufs[0].pvBuffer), bufs[0].cbBuffer) ||
                !rawSendAll(sock, static_cast<const char*>(bufs[1].pvBuffer), bufs[1].cbBuffer) ||
                !rawSendAll(sock, static_cast<const char*>(bufs[2].pvBuffer), bufs[2].cbBuffer)) {
                err = "DERP upstream write failed";
                return false;
            }
            off += chunk;
        }
        return true;
    }

    void decryptPending(std::string& plain) {
        while (!encPending.empty()) {
            std::vector<unsigned char> buf(encPending.begin(), encPending.end());
            SecBuffer bufs[4] = {
                {DWORD(buf.size()), SECBUFFER_DATA, buf.data()},
                {0, SECBUFFER_EMPTY, nullptr},
                {0, SECBUFFER_EMPTY, nullptr},
                {0, SECBUFFER_EMPTY, nullptr}
            };
            SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};
            const SECURITY_STATUS ss = DecryptMessage(&ctx, &desc, 0, nullptr);
            if (ss == SEC_E_OK) {
                std::string data;
                std::string extra;
                for (const auto& b : bufs) {
                    if (b.BufferType == SECBUFFER_DATA && b.cbBuffer > 0 && b.pvBuffer) {
                        data.append(static_cast<const char*>(b.pvBuffer), b.cbBuffer);
                    } else if (b.BufferType == SECBUFFER_EXTRA && b.cbBuffer > 0 && b.pvBuffer) {
                        extra.assign(static_cast<const char*>(b.pvBuffer), b.cbBuffer);
                    }
                }
                plain += data;
                if (extra.empty()) {
                    encPending.clear();
                    break;
                }
                encPending = std::move(extra);
            } else if (ss == SEC_E_INCOMPLETE_MESSAGE) {
                break;
            } else if (ss == SEC_I_CONTEXT_EXPIRED) {
                closed = true;
                encPending.clear();
                break;
            } else {
                failed = true;
                break;
            }
        }
    }

    bool pumpRead(std::string& plain) {
        if (!secure) {
            std::string raw;
            if (!rawReadMore(raw)) return false;
            plain += raw;
            return true;
        }
        std::string raw;
        if (!rawReadMore(raw)) return false;
        encPending += raw;
        decryptPending(plain);
        return !failed;
    }
};

std::string buildTargetPath(const Request& req, const std::string& endpoint) {
    std::string suffix;
    if (req.path.size() > 5) suffix = req.path.substr(5);
    std::string targetPath = endpoint;
    if (!suffix.empty()) {
        if (targetPath.ends_with("/") && suffix.starts_with("/")) targetPath.pop_back();
        else if (!targetPath.ends_with("/") && !suffix.starts_with("/")) targetPath.push_back('/');
        targetPath += suffix;
    }
    if (!req.query.empty()) targetPath += "?" + req.query;
    return targetPath;
}

int parseStatusCode(const std::string& responseHeader) {
    const size_t space = responseHeader.find(' ');
    if (space == std::string::npos) return 0;
    int status = 0;
    if (std::sscanf(responseHeader.c_str() + space + 1, "%d", &status) != 1) return 0;
    return status;
}

bool parseContentLength(const std::string& responseHeader, size_t& out) {
    size_t pos = responseHeader.find("\r\n");
    while (pos != std::string::npos) {
        pos += 2;
        const size_t end = responseHeader.find("\r\n", pos);
        if (end == std::string::npos) break;
        const std::string line = responseHeader.substr(pos, end - pos);
        const size_t colon = line.find(':');
        if (colon != std::string::npos && toLower(trim(std::string_view(line).substr(0, colon))) == "content-length") {
            const std::string value = trim(std::string_view(line).substr(colon + 1));
            out = size_t(std::strtoull(value.c_str(), nullptr, 10));
            return true;
        }
        pos = end;
    }
    return false;
}

void sendProxyError(SOCKET client, const std::string& err) {
    const std::string body = "DERP proxy error: " + err;
    const std::string response = "HTTP/1.1 502 Bad Gateway\r\nContent-Type: text/plain; charset=utf-8\r\n"
                                 "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    rawSendAll(client, response.data(), response.size());
}

void tunnelUpgrade(SOCKET client, Request req, std::string targetPath, DerpTarget target) {
    std::string err;
    Upstream upstream;
    upstream.secure = target.secure;
    if (!upstream.connectTcp(target.host, target.port, err)) {
        sendProxyError(client, err);
        return;
    }
    if (upstream.secure && !upstream.handshake(target.host, err)) {
        sendProxyError(client, err);
        return;
    }

    std::string request;
    request += req.method + " " + targetPath + " HTTP/1.1\r\n";
    std::string hostHeader = target.host;
    if ((target.secure && target.port != 443) || (!target.secure && target.port != 80))
        hostHeader += ":" + std::to_string(target.port);
    request += "Host: " + hostHeader + "\r\n";
    for (const auto& [key, value] : req.headers) {
        const std::string lower = toLower(key);
        if (lower == "host" || lower == "content-length" || lower == "connection" ||
            lower == "transfer-encoding" || lower == "expect")
            continue;
        request += key + ": " + value + "\r\n";
    }
    if (req.hasHeader("upgrade")) request += "Connection: Upgrade\r\n";
    if (!req.body.empty() || req.method == "POST" || req.method == "PUT" || req.method == "PATCH")
        request += "Content-Length: " + std::to_string(req.body.size()) + "\r\n";
    request += "\r\n";
    request += req.body;
    if (!upstream.sendData(request.data(), request.size(), err)) {
        sendProxyError(client, err);
        return;
    }

    std::string plain;
    upstream.decryptPending(plain);
    size_t headerEnd = plain.find("\r\n\r\n");
    while (headerEnd == std::string::npos) {
        if (!upstream.pumpRead(plain)) {
            sendProxyError(client, "upstream closed before response");
            return;
        }
        headerEnd = plain.find("\r\n\r\n");
        if (plain.size() > 65536) {
            sendProxyError(client, "upstream response header too large");
            return;
        }
    }
    const std::string responseHeader = plain.substr(0, headerEnd + 4);
    std::string leftover = plain.substr(headerEnd + 4);
    const int status = parseStatusCode(responseHeader);
    if (!rawSendAll(client, responseHeader.data(), responseHeader.size())) return;
    if (!leftover.empty()) {
        if (!rawSendAll(client, leftover.data(), leftover.size())) return;
        leftover.clear();
    }
    if (status != 101) {
        size_t contentLength = 0;
        const bool hasLength = parseContentLength(responseHeader, contentLength);
        size_t forwarded = leftover.size();
        if (hasLength && forwarded >= contentLength) return;
        DWORD timeout = 3000;
        setsockopt(upstream.sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        while (upstream.pumpRead(leftover)) {
            forwarded += leftover.size();
            if (!rawSendAll(client, leftover.data(), leftover.size())) break;
            leftover.clear();
            if (upstream.closed) break;
            if (hasLength && forwarded >= contentLength) break;
        }
        return;
    }

    DerpTunnelGuard tunnel;
    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(client, &rfds);
        FD_SET(upstream.sock, &rfds);
        const int sel = select(0, &rfds, nullptr, nullptr, nullptr);
        if (sel <= 0) break;
        bool done = false;
        if (FD_ISSET(client, &rfds)) {
            char buf[16384];
            const int n = recv(client, buf, sizeof(buf), 0);
            if (n <= 0) done = true;
            else if (!upstream.sendData(buf, size_t(n), err)) done = true;
            else noteDerpActivity();
        }
        if (!done && FD_ISSET(upstream.sock, &rfds)) {
            std::string chunk;
            if (!upstream.pumpRead(chunk)) done = true;
            else if (!chunk.empty()) {
                noteDerpActivity();
                if (!rawSendAll(client, chunk.data(), chunk.size())) done = true;
            }
            if (upstream.closed) done = true;
        }
        if (done) break;
    }
}

static std::string resolveHostToIp(const std::string& host) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || !result) return {};
    std::string ipv6;
    std::string resolved;
    for (struct addrinfo* ai = result; ai; ai = ai->ai_next) {
        char buf[INET6_ADDRSTRLEN] = {};
        if (ai->ai_family == AF_INET) {
            const auto* sin = reinterpret_cast<const struct sockaddr_in*>(ai->ai_addr);
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
                resolved = buf;
                break;
            }
        } else if (ai->ai_family == AF_INET6 && ipv6.empty()) {
            const auto* sin6 = reinterpret_cast<const struct sockaddr_in6*>(ai->ai_addr);
            if (inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf))) ipv6 = buf;
        }
    }
    freeaddrinfo(result);
    return resolved.empty() ? ipv6 : resolved;
}

} // namespace

void resetDerpMapCache() {
    {
        std::lock_guard lock(mapMutex);
        cachedMapUrl.clear();
        cachedMapBody.clear();
        cachedMapUntil = 0;
    }
    {
        std::lock_guard lock(localMapMutex);
        cachedLocalMapKey.clear();
        cachedLocalMapSource.clear();
        cachedLocalMapBody.clear();
    }
}

std::vector<StunServer> getStunServers(const std::string& derpMapUrl, const FetchText& fetchText) {
    std::vector<StunServer> servers;
    std::string body;
    std::string err;
    if (!fetchRealMap(derpMapUrl, fetchText, body, err)) return servers;
    auto parsed = tv::detail::JsonParser(body).parse();
    if (!parsed || parsed->kind != tv::detail::JsonKind::Object) return servers;
    tv::detail::JsonNode* regions = findField(parsed.get(), "Regions");
    if (!regions || regions->kind != tv::detail::JsonKind::Object) return servers;
    for (auto& regionKv : regions->obj) {
        auto& region = regionKv.second;
        if (!region || region->kind != tv::detail::JsonKind::Object) continue;
        tv::detail::JsonNode* nodes = findField(region.get(), "Nodes");
        if (!nodes || nodes->kind != tv::detail::JsonKind::Array) continue;
        for (auto& node : nodes->arr) {
            if (!node || node->kind != tv::detail::JsonKind::Object) continue;
            tv::detail::JsonNode* host = findField(node.get(), "HostName");
            tv::detail::JsonNode* port = findField(node.get(), "STUNPort");
            if (!host || host->kind != tv::detail::JsonKind::String || host->s.empty() || !port) continue;
            int64_t portValue = 0;
            if (port->kind == tv::detail::JsonKind::Int) portValue = port->i;
            else if (port->kind == tv::detail::JsonKind::Uint && port->u <= 65535u) portValue = int64_t(port->u);
            else continue;
            if (portValue <= 0 || portValue > 65535) continue;
            std::string resolved = resolveHostToIp(host->s);
            if (resolved.empty()) resolved = host->s;
            StunServer server{resolved, uint16_t(portValue)};
            bool duplicate = false;
            for (const auto& existing : servers) {
                if (existing.port == server.port && existing.host == server.host) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) servers.push_back(std::move(server));
        }
    }
    return servers;
}

void serveLocalDerpMap(Response& res, const std::string& derpMapUrl, uint16_t localPort, bool includeStun, const FetchText& fetchText) {
    const int localApiPort = localPort ? int(localPort) : int(Config::kDefaultLocalPort);
    const std::string cacheKey = derpMapUrl + "|" + std::to_string(localApiPort);
    std::string body;
    std::string err;
    if (!fetchRealMap(derpMapUrl, fetchText, body, err, true)) {
        if (includeStun) {
            std::lock_guard lock(localMapMutex);
            if (cachedLocalMapKey == cacheKey && !cachedLocalMapBody.empty()) {
                res.status = 200;
                res.setContent(cachedLocalMapBody, "application/json");
                return;
            }
        }
        sendError(res, 502, err);
        return;
    }
    if (includeStun) {
        std::lock_guard lock(localMapMutex);
        if (cachedLocalMapKey == cacheKey && cachedLocalMapSource == body && !cachedLocalMapBody.empty()) {
            res.status = 200;
            res.setContent(cachedLocalMapBody, "application/json");
            return;
        }
    }
    auto parsed = tv::detail::JsonParser(body).parse();
    if (!parsed || parsed->kind != tv::detail::JsonKind::Object) {
        sendError(res, 502, "Invalid upstream DERP map JSON");
        return;
    }
    tv::detail::JsonNode* regions = findField(parsed.get(), "Regions");
    if (!regions || regions->kind != tv::detail::JsonKind::Object) {
        sendError(res, 502, "Upstream DERP map has no Regions");
        return;
    }
    for (auto& regionKv : regions->obj) {
        auto& region = regionKv.second;
        if (!region || region->kind != tv::detail::JsonKind::Object) continue;
        tv::detail::JsonNode* nodes = findField(region.get(), "Nodes");
        if (!nodes || nodes->kind != tv::detail::JsonKind::Array) continue;
        for (auto& node : nodes->arr) {
            if (!node || node->kind != tv::detail::JsonKind::Object) continue;
            tv::detail::JsonNode* host = findField(node.get(), "HostName");
            if (!host || host->kind != tv::detail::JsonKind::String || host->s.empty()) continue;
            tv::detail::JsonNode* stunOnly = findField(node.get(), "STUNOnly");
            if (includeStun && stunOnly && stunOnly->kind == tv::detail::JsonKind::Bool && stunOnly->b) {
                const std::string resolved = resolveHostToIp(host->s);
                if (!resolved.empty()) setField(node.get(), "HostName", tv::detail::JsonNode::makeString(resolved));
                continue;
            }
            setField(node.get(), "HostName", tv::detail::JsonNode::makeString("127.0.0.1"));
            setField(node.get(), "DERPPort", tv::detail::JsonNode::makeInt(localApiPort));
            setField(node.get(), "Endpoint", tv::detail::JsonNode::makeString("/derp"));
            setField(node.get(), "IPv4", tv::detail::JsonNode::makeString("127.0.0.1"));
            setField(node.get(), "IPv6", tv::detail::JsonNode::makeString("none"));
            setField(node.get(), "STUNPort", tv::detail::JsonNode::makeInt(-1));
            eraseField(node.get(), "STUNOnly");
        }
    }
    std::string output = tv::detail::dumpJson(*parsed, false);
    if (includeStun) {
        std::lock_guard lock(localMapMutex);
        if (cachedLocalMapKey != cacheKey || cachedLocalMapSource != body || cachedLocalMapBody.empty()) {
            cachedLocalMapKey = cacheKey;
            cachedLocalMapSource = body;
            cachedLocalMapBody = output;
        } else {
            output = cachedLocalMapBody;
        }
    }
    res.status = 200;
    res.setContent(std::move(output), "application/json");
}

void proxyDerpRequest(const Request& req, Response& res, const std::string& derpMapUrl, const FetchText& fetchText) {
    DerpTarget target;
    std::string err;
    if (!resolveTarget(derpMapUrl, fetchText, target, err)) {
        sendError(res, 502, err);
        return;
    }
    const std::string targetPath = buildTargetPath(req, target.endpoint);
    if (req.hasHeader("upgrade")) {
        res.hijack = [req, targetPath, target](std::intptr_t client) {
            tunnelUpgrade(static_cast<SOCKET>(client), req, targetPath, target);
        };
        return;
    }

    Handle session{WinHttpOpen(L"TailRemote/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (!session.h) {
        session.h = WinHttpOpen(L"TailRemote/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!session.h) {
        sendError(res, 502, "WinHTTP init failed");
        return;
    }
    WinHttpSetTimeouts(session.h, 5000, 5000, 10000, 15000);
    const std::wstring hostW = utf8ToWide(target.host);
    Handle conn{WinHttpConnect(session.h, hostW.c_str(), static_cast<INTERNET_PORT>(target.port), 0)};
    if (!conn.h) {
        sendError(res, 502, "Could not connect to DERP host");
        return;
    }
    const std::wstring methodW = utf8ToWide(req.method.empty() ? std::string("GET") : req.method);
    const std::wstring pathW = utf8ToWide(targetPath);
    Handle request{WinHttpOpenRequest(conn.h, methodW.c_str(), pathW.c_str(), nullptr, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, target.secure ? WINHTTP_FLAG_SECURE : 0)};
    if (!request.h) {
        sendError(res, 502, "Could not create DERP proxy request");
        return;
    }
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects));

    std::string headerBlock;
    for (const auto& [key, value] : req.headers) {
        const std::string lower = toLower(key);
        if (lower == "host" || lower == "content-length" || lower == "expect" ||
            lower == "connection" || lower == "transfer-encoding")
            continue;
        headerBlock += key + ": " + value + "\r\n";
    }
    const bool hasBody = !req.body.empty();
    const std::wstring headerBlockW = utf8ToWide(headerBlock);
    const wchar_t* headers = headerBlockW.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headerBlockW.c_str();
    if (!WinHttpSendRequest(request.h, headers, headerBlockW.empty() ? 0 : DWORD(headerBlockW.size()),
                            hasBody ? const_cast<char*>(req.body.data()) : WINHTTP_NO_REQUEST_DATA,
                            DWORD(req.body.size()), DWORD(req.body.size()), 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        sendError(res, 502, "DERP upstream request failed (error " + std::to_string(GetLastError()) + ")");
        return;
    }

    DWORD status = 0, statusSize = sizeof(status);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
    if (status == 101) {
        sendError(res, 502, "DERP proxy protocol upgrade is not supported");
        return;
    }

    std::string contentType = "application/octet-stream";
    DWORD headerBytes = 0;
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                        nullptr, &headerBytes, WINHTTP_NO_HEADER_INDEX);
    if (headerBytes > 0) {
        std::vector<wchar_t> raw(headerBytes / sizeof(wchar_t) + 2, L'\0');
        if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                                raw.data(), &headerBytes, WINHTTP_NO_HEADER_INDEX)) {
            const std::string headerText = wideToUtf8(std::wstring(raw.data()));
            size_t pos = headerText.find("\r\n");
            if (pos != std::string::npos) pos += 2;
            else pos = 0;
            while (pos < headerText.size()) {
                size_t end = headerText.find("\r\n", pos);
                if (end == std::string::npos) end = headerText.size();
                const std::string line = headerText.substr(pos, end - pos);
                pos = end + 2;
                if (line.empty()) break;
                const size_t colon = line.find(':');
                if (colon == std::string::npos) continue;
                const std::string name = line.substr(0, colon);
                const std::string value = trim(std::string_view(line).substr(colon + 1));
                if (name.empty() || value.empty() || isHopByHop(name)) continue;
                if (toLower(name) == "content-length") continue;
                if (toLower(name) == "content-type") {
                    contentType = value;
                    continue;
                }
                res.setHeader(name, value);
            }
        }
    }

    std::string body;
    char buffer[16384];
    DWORD read = 0;
    constexpr size_t kMaxBody = 16 * 1024 * 1024;
    while (WinHttpReadData(request.h, buffer, sizeof(buffer), &read) && read > 0) {
        if (body.size() + read > kMaxBody) {
            sendError(res, 502, "DERP upstream response too large");
            return;
        }
        body.append(buffer, read);
    }
    res.status = int(status);
    res.setHeader("Content-Type", contentType);
    res.body = std::move(body);
}

bool derpProxyConnected() {
    if (activeDerpTunnels.load(std::memory_order_relaxed) <= 0) return false;
    const uint64_t last = lastDerpActivityMs.load(std::memory_order_relaxed);
    const uint64_t now = GetTickCount64();
    return last != 0 && now >= last && now - last <= Config::kConnectionLostRestartMs;
}

} // namespace tailcat
