#pragma once
#include "TailHTTP.h"
#include <string>

namespace tv {

void proxyDerpRequest(const http::Request& req, http::Response& res, const std::string& derpMapUrl);
void serveLocalDerpMap(http::Response& res, const std::string& derpMapUrl, uint16_t localPort);

} // namespace tv
