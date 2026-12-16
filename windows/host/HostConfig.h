#pragma once
#include <string>
#include <vector>

namespace tv {

struct TailcatConfig {
    bool enabled = false;
    std::string executable;
    std::string derpMapUrl;
    std::string key;
    std::vector<std::string> allow;
};

struct HostConfig {
    bool allowLocal = true;
    TailcatConfig tailcat;
    std::wstring path;
    bool loaded = false;
    std::string error;
};

std::wstring hostConfigPath();
HostConfig loadHostConfig();
std::wstring findTailcatExecutable(const TailcatConfig& config, const std::wstring& configPath);
std::string wideToUtf8(const std::wstring& value);

} // namespace tv
