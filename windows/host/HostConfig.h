#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace tv {

struct TailcatConfig {
    static constexpr uint16_t kDefaultLocalPort = 17581;
    bool enabled = false;
    uint16_t localPort = kDefaultLocalPort;
    std::string executable;
    std::string derpMapUrl;
    std::string key;
    std::vector<std::string> allow;
};

bool isValidTailcatLocalPort(int port);

struct HostConfig {
    bool allowLocal = true;
    TailcatConfig tailcat;
    std::wstring path;
    bool loaded = false;
    std::string error;
};

std::wstring hostConfigPath();
HostConfig loadHostConfig();
bool saveTailcatConfig(const TailcatConfig& config, std::string* err = nullptr);
std::wstring findTailcatExecutable(const TailcatConfig& config, const std::wstring& configPath);
std::string wideToUtf8(const std::wstring& value);

} // namespace tv
