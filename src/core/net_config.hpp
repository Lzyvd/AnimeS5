// AnimeS5 - network configuration shared by the settings pages and start-up.
#pragma once

#include <string>

#include "http.hpp"

namespace animes5 {

/// Reads the proxy settings and applies them to the process-wide HTTP client
/// (also installs the cookie jar). Call at start-up and after every change to
/// the proxy fields, so switching a proxy on takes effect at once instead of
/// waiting for the next launch.
void applyNetworkSettings();

/// A one-line description of the active proxy, e.g. "HTTP 192.168.1.5:7890"
/// or "未启用代理". Used by the diagnostics page and start-up logs.
std::string proxySummary();

/// The proxy the settings currently describe.
ProxyConfig currentProxyConfig();

}  // namespace animes5
