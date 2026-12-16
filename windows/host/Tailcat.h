#pragma once
#include "HostConfig.h"
#include <windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace tv {

struct TailcatStatus {
    bool enabled = false;
    bool running = false;
    int localPort = TailcatConfig::kDefaultLocalPort;
    std::string address;
    std::string executable;
    std::string derpMapUrl;
    std::string error;
};

class TailcatRunner {
public:
    TailcatRunner() = default;
    ~TailcatRunner();
    TailcatRunner(const TailcatRunner&) = delete;
    TailcatRunner& operator=(const TailcatRunner&) = delete;

    void start(const TailcatConfig& cfg);
    void stop(const std::string& error = {});
    TailcatStatus status() const;

private:
    mutable std::mutex mu_;
    TailcatStatus status_;
    HANDLE process_ = nullptr;
    HANDLE job_ = nullptr;
    std::thread reader_;
    std::atomic_bool stopping_{false};
    std::string spec_;
};

} // namespace tv
