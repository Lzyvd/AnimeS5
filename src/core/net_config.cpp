// AnimeS5 - network configuration shared by the settings pages and start-up.
#include "net_config.hpp"

#include "../api/api.hpp"
#include "logger.hpp"
#include "store.hpp"
#include "util.hpp"

namespace animes5 {

ProxyConfig currentProxyConfig() {
    Settings& settings = Settings::instance();
    ProxyConfig proxy;
    const std::string type = settings.getString(settings::kProxyType, "none");
    if (type == "http") proxy.type = ProxyConfig::Type::Http;
    if (type == "socks5") proxy.type = ProxyConfig::Type::Socks5;
    proxy.host = trim(settings.getString(settings::kProxyHost));
    proxy.port = settings.getInt(settings::kProxyPort, 0);
    proxy.username = settings.getString(settings::kProxyUsername);
    proxy.password = settings.getString(settings::kProxyPassword);
    return proxy;
}

std::string proxySummary() {
    const ProxyConfig proxy = currentProxyConfig();
    if (!proxy.enabled()) return "未启用代理（直连）";
    const std::string type = proxy.type == ProxyConfig::Type::Socks5 ? "SOCKS5" : "HTTP";
    return type + " " + proxy.host + ":" + std::to_string(proxy.port);
}

void applyNetworkSettings() {
    const ProxyConfig proxy = currentProxyConfig();
    HttpClient::instance().setProxy(proxy);
    HttpClient::instance().setCookieJarPath(paths::cacheDirectory() + "/cookies.txt");
    // A changed proxy or port deserves a fresh probe of every source host.
    resetNetworkHealth();
    Logger::instance().info("net", "proxy: " + proxySummary() +
                                       (proxy.enabled() && !proxy.username.empty() ? "（含认证）"
                                                                                   : ""));
}

}  // namespace animes5
