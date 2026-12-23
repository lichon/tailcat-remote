#pragma once
#include "HostInternal.h"

namespace tv::host_detail {
void registerWsSessionRoute(http::Server& srv, bool isDirect, const bool& test, bool allowLocal,
                            bool clientLogs,
                            const std::function<bool(const Req&)>& local,
                            const std::function<std::vector<Display>()>& available,
                            std::mutex& mutex, Rtc& rtc, SessionMap& sessions,
                            DirectConfig& directCfg, std::string& lastSessionError,
                            uint64_t& lastSessionErrorAtMs);
}
