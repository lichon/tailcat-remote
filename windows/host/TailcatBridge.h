#pragma once
#include "TailHTTP.h"
#include "tailcat.h"
#include <string>
#include <vector>

namespace tv {

std::vector<tailcat::StunServer> fetchStunServers(const std::string& derpMapUrl);
void proxyDerpRequest(const http::Request& req, http::Response& res, const std::string& derpMapUrl);
void serveLocalDerpMap(http::Response& res, const std::string& derpMapUrl, uint16_t localPort, bool includeStun);

} // namespace tv
