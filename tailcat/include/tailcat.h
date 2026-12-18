#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace tailcat {

struct Config {
    static constexpr uint16_t kDefaultLocalPort = 17581;
    static constexpr uint64_t kConnectionLostRestartMs = 60000;
    bool enabled = false;
    uint16_t localPort = kDefaultLocalPort;
    std::string executable;
    std::string derpMapUrl;
    std::string key;
    std::vector<std::string> allow;
};

bool isValidLocalPort(int port);
std::wstring findExecutable(const Config& config, const std::wstring& configPath);
std::string defaultDerpMapUrl(const std::wstring& executable);

struct Status {
    bool enabled = false;
    bool running = false;
    int localPort = Config::kDefaultLocalPort;
    std::string address;
    std::string executable;
    std::string derpMapUrl;
    std::string error;
};

class Runner {
public:
    using ConfigLoader = std::function<bool(Config&, std::wstring&)>;

    Runner() = default;
    ~Runner();
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;

    void setConfigLoader(ConfigLoader loader);
    void start(const Config& cfg, const std::wstring& configPath = {});
    void regenerate(const Config& cfg, const std::wstring& configPath = {});
    void stop(const std::string& error = {});
    void tick();
    Status status() const;

private:
    std::recursive_mutex opMu_;
    mutable std::mutex mu_;
    Status status_;
    Config config_;
    std::wstring configPath_;
    ConfigLoader configLoader_;
    uint64_t disconnectedSinceMs_ = 0;
    void* process_ = nullptr;
    void* job_ = nullptr;
    std::thread reader_;
    std::atomic_bool stopping_{false};
    std::string spec_;
};

struct Request {
    std::string method;
    std::string path;
    std::string query;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;

    bool hasHeader(std::string_view key) const;
    std::string headerValue(std::string_view key) const;
};

struct Response {
    int status = 200;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::function<void(std::intptr_t)> hijack;

    void setHeader(std::string key, std::string value);
    std::string headerValue(std::string_view key) const;
    void setContent(std::string data, std::string type);
};

using FetchText = std::function<bool(const std::string& url, std::string& body, std::string& error)>;

struct StunServer {
    std::string host;
    uint16_t port = 0;
};

void resetDerpMapCache();
std::vector<StunServer> getStunServers(const std::string& derpMapUrl, const FetchText& fetchText);
void serveLocalDerpMap(Response& res, const std::string& derpMapUrl, uint16_t localPort, bool includeStun, const FetchText& fetchText);
void proxyDerpRequest(const Request& req, Response& res, const std::string& derpMapUrl, const FetchText& fetchText);
bool derpProxyConnected();

} // namespace tailcat
