#include "TailcatBridge.h"
#include "HttpClient.h"
#include "tailcat.h"
#include <windows.h>
#include <cstdint>

namespace tv {
namespace {

std::wstring utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), out.data(), n);
    return out;
}

bool fetchText(const std::string& url, std::string& body, std::string& error) {
    return http::getString(utf8ToWide(url), body, error, L"TailRemote/1.0",
                           L"Accept: application/json\r\nCache-Control: no-cache\r\n",
                           2 * 1024 * 1024, 5000, 10000);
}

tailcat::Request toTailcatRequest(const http::Request& req) {
    tailcat::Request out;
    out.method = req.method;
    out.path = req.path;
    out.query = req.query;
    out.body = req.body;
    out.headers.reserve(req.headers.size());
    for (const auto& [name, value] : req.headers) out.headers.emplace_back(name, value);
    return out;
}

void applyTailcatResponse(const tailcat::Response& src, http::Response& dst) {
    dst.status = src.status;
    for (const auto& [name, value] : src.headers) dst.set_header(name, value);
    dst.body = src.body;
    if (src.hijack) {
        auto hijack = src.hijack;
        dst.hijack = [hijack = std::move(hijack)](SOCKET client) {
            hijack(static_cast<std::intptr_t>(client));
        };
    }
}

} // namespace

std::vector<tailcat::StunServer> fetchStunServers(const std::string& derpMapUrl) {
    return tailcat::getStunServers(derpMapUrl, fetchText);
}

void serveLocalDerpMap(http::Response& res, const std::string& derpMapUrl, uint16_t localPort, bool includeStun) {
    tailcat::Response out;
    tailcat::serveLocalDerpMap(out, derpMapUrl, localPort, includeStun, fetchText);
    applyTailcatResponse(out, res);
}

void proxyDerpRequest(const http::Request& req, http::Response& res, const std::string& derpMapUrl) {
    tailcat::Response out;
    tailcat::proxyDerpRequest(toTailcatRequest(req), out, derpMapUrl, fetchText);
    applyTailcatResponse(out, res);
}

} // namespace tv
