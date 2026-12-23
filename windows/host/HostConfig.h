#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "tailcat.h"

namespace tv {

using TailcatConfig = tailcat::Config;

bool isValidTailcatLocalPort(int port);

struct HostConfig {
    bool allowLocal = true;
    bool clientLogs = false;
    TailcatConfig tailcat;
    std::wstring path;
    bool loaded = false;
    std::string error;
};

std::wstring hostConfigPath();
std::wstring hostLogsDir();
HostConfig loadHostConfig();
bool saveTailcatConfig(const TailcatConfig& config, std::string* err = nullptr);
std::wstring findTailcatExecutable(const TailcatConfig& config, const std::wstring& configPath);
std::string wideToUtf8(const std::wstring& value);

} // namespace tv
