// AnimeS5 - HTTP client implementation (libcurl).
#include "http.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include <curl/curl.h>
#include <iconv.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "logger.hpp"
#include "store.hpp"
#include "util.hpp"

namespace animes5 {
namespace {

/// libcurl wants C callbacks; these carry the state across.
size_t writeBody(char* data, size_t size, size_t count, void* user) {
    auto* out = static_cast<std::string*>(user);
    out->append(data, size * count);
    return size * count;
}

size_t writeHeader(char* data, size_t size, size_t count, void* user) {
    auto* headers = static_cast<std::map<std::string, std::string>*>(user);
    std::string line(data, size * count);
    auto colon = line.find(':');
    if (colon != std::string::npos) {
        std::string name = line.substr(0, colon);
        std::string value = line.substr(colon + 1);
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        // trim both ends of the value
        auto first = value.find_first_not_of(" \t\r\n");
        auto last = value.find_last_not_of(" \t\r\n");
        if (first != std::string::npos) {
            value = value.substr(first, last - first + 1);
        } else {
            value.clear();
        }
        (*headers)[name] = value;
    }
    return size * count;
}

struct ProgressState {
    const HttpProgress* callback = nullptr;
    std::atomic<bool> aborted{false};
};

int progressCallback(void* user, curl_off_t downloaded, curl_off_t total, curl_off_t, curl_off_t) {
    auto* state = static_cast<ProgressState*>(user);
    if (state == nullptr || state->callback == nullptr || !*state->callback) return 0;
    const size_t dl = downloaded > 0 ? static_cast<size_t>(downloaded) : 0;
    const size_t tot = total > 0 ? static_cast<size_t>(total) : 0;
    if (!(*state->callback)(dl, tot)) {
        state->aborted.store(true);
        return 1;  // non-zero aborts the transfer
    }
    return 0;
}

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return value;
}

std::string trimAscii(const std::string& value) {
    auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

/// libcurl is initialised once per process, lazily, so that a static
/// initialisation order problem can never call into an uninitialised library.
void ensureCurlGlobal() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

/// True for a dotted IPv4 literal such as "192.168.1.5".
bool isIpv4Literal(const std::string& host) {
    int dots = 0;
    for (char c : host) {
        if (c == '.') ++dots;
        else if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    }
    return dots == 3;
}

/// Splits "https://host:port/path" into host, port and scheme.
bool parseHostPort(const std::string& url, std::string& host, int& port, bool& https) {
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return false;
    const std::string scheme = lower(url.substr(0, schemeEnd));
    https = scheme == "https";
    const size_t start = schemeEnd + 3;
    const size_t end = url.find_first_of("/?#", start);
    std::string authority = url.substr(start, end == std::string::npos ? std::string::npos
                                                                       : end - start);
    const size_t at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    if (authority.empty() || authority[0] == '[') return false;
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        port = parseInt(authority.substr(colon + 1), 0);
        authority = authority.substr(0, colon);
    } else {
        port = https ? 443 : 80;
    }
    host = lower(authority);
    return !host.empty() && port > 0 && port < 65536;
}

#if defined(PS5)
/// sceNetResolver-backed lookup supplied by scripts/ps5/title/netdb_shims.c.
extern "C" int animes5_resolve_host(const char* host, char* ip_out, int ip_out_size,
                                    int* sce_code);

/// The console's own non-blocking socket option (not in the SDK headers).
constexpr int kConsoleSoNbio = 0x1200;

int consoleSocketOption(void*, curl_socket_t socket, curlsocktype) {
    const int on = 1;
    (void)setsockopt(socket, SOL_SOCKET, kConsoleSoNbio, &on, sizeof(on));
    return CURL_SOCKOPT_OK;
}
#endif

/// Resolves `host` to an IPv4 string with a hard deadline. Logs the first
/// outcome for each host so a console log shows DNS working or failing.
bool dnsResolve(const std::string& host, std::string& ip, int& curlCode, std::string& detail,
                int& elapsedMs, bool useCache = true) {
    const auto started = std::chrono::steady_clock::now();
    bool ok = false;
    curlCode = 0;
    if (host.empty()) {
        curlCode = 6;
        detail = "主机名为空";
    } else if (isIpv4Literal(host)) {
        ip = host;
        ok = true;
    } else {
        // Successful lookups are reused for ten minutes: a page opens several
        // covers and API calls from the same host, and each console lookup
        // creates its own net pool/resolver.
        struct CacheEntry {
            std::string ip;
            std::chrono::steady_clock::time_point expires;
        };
        static std::mutex cacheMutex;
        static std::map<std::string, CacheEntry> cache;
        if (useCache) {
            std::lock_guard<std::mutex> lock(cacheMutex);
            auto it = cache.find(host);
            if (it != cache.end() && it->second.expires > started) {
                ip = it->second.ip;
                elapsedMs = 0;
                return true;
            }
            if (it != cache.end()) cache.erase(it);
        }
        const bool cachedLookup = useCache;
#if defined(PS5)
        char buffer[64] = {0};
        int sceCode = 0;
        const int failed = animes5_resolve_host(host.c_str(), buffer, sizeof(buffer), &sceCode);
        if (failed == 0 && buffer[0] != '\0') {
            ip = buffer;
            ok = true;
        } else {
            curlCode = 6;
            char hex[24] = {0};
            std::snprintf(hex, sizeof(hex), "0x%08X", static_cast<unsigned>(sceCode));
            detail = "错误代码 6（无法解析主机）sceNetResolver 返回 " + std::string(hex);
        }
#else
        struct addrinfo hints {};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* result = nullptr;
        const int failed = getaddrinfo(host.c_str(), nullptr, &hints, &result);
        if (failed == 0 && result != nullptr) {
            const auto* in = reinterpret_cast<const struct sockaddr_in*>(result->ai_addr);
            char buffer[64] = {0};
            if (inet_ntop(AF_INET, &in->sin_addr, buffer, sizeof(buffer)) != nullptr) {
                ip = buffer;
                ok = true;
            }
            freeaddrinfo(result);
        }
        if (!ok) {
            curlCode = 6;
            detail = "错误代码 6（无法解析主机）" + std::string(gai_strerror(failed));
        }
#endif
        if (ok && cachedLookup) {
            std::lock_guard<std::mutex> lock(cacheMutex);
            cache[host] = {ip, started + std::chrono::minutes(10)};
        }
    }
    elapsedMs = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              started)
            .count());
    if (ok) {
        static std::mutex seenMutex;
        static std::set<std::string> seen;
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(seenMutex);
            first = seen.insert(host).second;
        }
        if (first) {
            Logger::instance().info("dns", host + " -> " + ip + "（" +
                                              std::to_string(elapsedMs) + "ms）");
        }
    } else {
        Logger::instance().warn("dns", host + " 解析失败：" + detail + "（" +
                                           std::to_string(elapsedMs) + "ms）");
    }
    return ok;
}

/// Characters that stay literal in application/x-www-form-urlencoded.
bool isUnreserved(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' ||
           c == '.' || c == '~';
}

}  // namespace

bool resolveHost(const std::string& host, std::string& ip, int& curlCode, std::string& detail,
                 int& elapsedMs) {
    return dnsResolve(host, ip, curlCode, detail, elapsedMs, false);
}

std::string HttpResponse::header(const std::string& name) const {
    auto it = headers.find(lower(name));
    return it == headers.end() ? std::string() : it->second;
}

std::string ProxyConfig::toCurlUrl() const {
    if (!enabled()) return "";
    std::string scheme = type == Type::Socks5 ? "socks5h" : "http";
    std::string url = scheme + "://";
    if (!username.empty()) {
        url += urlEncode(username);
        if (!password.empty()) url += ":" + urlEncode(password);
        url += "@";
    }
    url += host + ":" + std::to_string(port);
    return url;
}

struct HttpClient::Impl {
    mutable std::mutex mutex;
    ProxyConfig proxy;
    std::string userAgent =
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";
    std::string cookieJar;
    std::map<std::string, std::string> defaultHeaders;
};

HttpClient::HttpClient() : impl_(new Impl) { ensureCurlGlobal(); }
HttpClient::~HttpClient() = default;

HttpClient& HttpClient::instance() {
    static HttpClient client;
    return client;
}

void HttpClient::setProxy(const ProxyConfig& proxy) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->proxy = proxy;
}

ProxyConfig HttpClient::proxy() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->proxy;
}

void HttpClient::setUserAgent(const std::string& ua) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->userAgent = ua;
}

std::string HttpClient::userAgent() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->userAgent;
}

void HttpClient::setCookieJarPath(const std::string& path) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->cookieJar = path;
}

void HttpClient::clearCookies() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->cookieJar.empty()) std::remove(impl_->cookieJar.c_str());
}

void HttpClient::setDefaultHeader(const std::string& name, const std::string& value) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->defaultHeaders[lower(name)] = value;
}

HttpResponse HttpClient::send(const HttpRequest& request) {
    HttpResponse response;
    if (request.url.empty()) {
        response.error = "empty url";
        response.code = -1;
        return response;
    }

    ProxyConfig proxy;
    std::string userAgent;
    std::string cookieJar;
    std::map<std::string, std::string> defaults;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        proxy = impl_->proxy;
        userAgent = impl_->userAgent;
        cookieJar = impl_->cookieJar;
        defaults = impl_->defaultHeaders;
    }

    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        response.error = "curl init failed";
        response.code = -2;
        return response;
    }

    char errorBuffer[CURL_ERROR_SIZE] = {0};
    std::string body;
    std::map<std::string, std::string> headers;
    curl_slist* resolveList = nullptr;
    const auto requestStarted = std::chrono::steady_clock::now();

    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, writeHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headers);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errorBuffer);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    // Only gzip/deflate. The console's static zstd path crashes the title
    // (SIGSEGV into a data section) as soon as a CDN answers
    // `Content-Encoding: zstd` (gh-proxy.org, dm84.top, cyfz video_detail...),
    // so zstd is deliberately not advertised; every server still compresses
    // with gzip when asked for it.
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "gzip, deflate");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(request.timeoutMs));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     static_cast<long>(request.connectTimeoutMs));
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, request.followRedirects ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, static_cast<long>(request.maxRedirects));
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, request.verifyPeer ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, request.verifyPeer ? 2L : 0L);
    // The console ships no usable CA bundle for libcurl (its default points at
    // a host path that does not exist in the title sandbox), so every TLS
    // request verifies against the bundle carried inside the application.
    const std::string caBundle = paths::assetsRoot() + "/cacert.pem";
    {
        std::FILE* probe = std::fopen(caBundle.c_str(), "rb");
        if (probe != nullptr) {
            std::fclose(probe);
            curl_easy_setopt(curl, CURLOPT_CAINFO, caBundle.c_str());
        }
    }
    // Sites behind a CDN hand out a body for a HEAD or a range request that
    // would otherwise be truncated; asking for identity keeps sizes honest.
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
#if defined(PS5)
    // The console leaves curl's sockets blocking unless its own SO_NBIO is
    // set; without it a finished answer waits until the server closes the
    // idle connection and downloads crawl.
    curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, consoleSocketOption);
#endif

    struct curl_slist* headerList = nullptr;
    auto addHeader = [&headerList](const std::string& line) {
        headerList = curl_slist_append(headerList, line.c_str());
    };

    // Default headers first, so a rule's own value replaces ours instead of
    // being sent as a second, conflicting header.
    for (const auto& entry : defaults) {
        addHeader(entry.first + ": " + entry.second);
    }

    std::string method = request.method.empty() ? "GET" : request.method;
    std::transform(method.begin(), method.end(), method.begin(),
                   [](unsigned char c) { return std::toupper(c); });

    if (method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                         static_cast<long>(request.body.size()));
    } else if (method != "GET") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        if (!request.body.empty()) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                             static_cast<long>(request.body.size()));
        }
    }

    if (!request.bodyType.empty()) {
        const char* contentType =
            request.bodyType == "json" ? "application/json" : "application/x-www-form-urlencoded";
        addHeader(std::string("Content-Type: ") + contentType);
    }

    bool hasUserAgent = false;
    for (const auto& entry : request.headers) {
        if (lower(entry.first) == "user-agent") hasUserAgent = true;
        addHeader(entry.first + ": " + entry.second);
    }
    if (!hasUserAgent && !userAgent.empty()) {
        curl_easy_setopt(curl, CURLOPT_USERAGENT, userAgent.c_str());
    }

    if (request.useCookies && !cookieJar.empty()) {
        curl_easy_setopt(curl, CURLOPT_COOKIEFILE, cookieJar.c_str());
        curl_easy_setopt(curl, CURLOPT_COOKIEJAR, cookieJar.c_str());
    }

    // Name resolution on the console: do it here with a hard deadline and
    // hand curl the result, so curl's own resolver thread never hangs on the
    // sandbox's DNS and a failure is reported with its real error code before
    // any socket is opened. A configured proxy is resolved the same way and
    // receives the target hostname itself (HTTP Host / SOCKS5h), so a proxy at
    // an IP address needs no DNS at all.
    ProxyConfig effectiveProxy = proxy;
    if (proxy.enabled()) {
        if (!isIpv4Literal(proxy.host)) {
            std::string ip;
            std::string detail;
            int dnsCode = 0;
            int dnsMs = 0;
            if (dnsResolve(proxy.host, ip, dnsCode, detail, dnsMs)) {
                effectiveProxy.host = ip;
            } else {
                response.code = 5;  // CURLE_COULDNT_RESOLVE_PROXY
                response.error = "无法解析代理主机 " + proxy.host + "：" + detail;
                Logger::instance().warn("http", "proxy lookup failed: " + response.error);
                curl_slist_free_all(resolveList);
                curl_slist_free_all(headerList);
                curl_easy_cleanup(curl);
                return response;
            }
        }
    } else {
        std::string host;
        int port = 0;
        bool https = true;
        if (parseHostPort(request.url, host, port, https) && !isIpv4Literal(host)) {
            std::string ip;
            std::string detail;
            int dnsCode = 0;
            int dnsMs = 0;
            if (!dnsResolve(host, ip, dnsCode, detail, dnsMs)) {
                response.code = 6;  // CURLE_COULDNT_RESOLVE_HOST
                response.error = "无法解析主机 " + host + "：" + detail;
                Logger::instance().warn("http", "host lookup failed: " + response.error);
                curl_slist_free_all(resolveList);
                curl_slist_free_all(headerList);
                curl_easy_cleanup(curl);
                return response;
            }
            const std::string entry = host + ":" + std::to_string(port) + ":" + ip;
            resolveList = curl_slist_append(resolveList, entry.c_str());
        }
    }
    if (resolveList != nullptr) {
        curl_easy_setopt(curl, CURLOPT_RESOLVE, resolveList);
    }

    if (effectiveProxy.enabled()) {
        std::string proxyUrl = effectiveProxy.toCurlUrl();
        curl_easy_setopt(curl, CURLOPT_PROXY, proxyUrl.c_str());
        // A proxy that resolves the name itself is what SOCKS5 users expect.
        if (proxy.type == ProxyConfig::Type::Socks5) {
            curl_easy_setopt(curl, CURLOPT_PROXYTYPE, CURLPROXY_SOCKS5_HOSTNAME);
        }
    }

    ProgressState progressState;
    if (request.progress) {
        progressState.callback = &request.progress;
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progressCallback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progressState);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    }

    if (headerList != nullptr) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headerList);
    }

    // The console's libcurl can sit inside a blocking connect() for its full
    // TCP retry period (75 s observed) even when CONNECTTIMEOUT/TIMEOUT are
    // set, which freezes a page load. The multi interface keeps the transfer
    // non-blocking, and this loop enforces the deadlines itself. A request
    // with timeoutMs == 0 (a large download) is bounded by an idle timeout:
    // no new bytes for 20 s aborts it.
    CURLcode code = CURLE_OK;
    CURLM* multi = curl_multi_init();
    std::string timeoutDetail;
    if (multi == nullptr) {
        code = curl_easy_perform(curl);
    } else {
        curl_multi_add_handle(multi, curl);
        const auto start = std::chrono::steady_clock::now();
        const bool hasTotal = request.timeoutMs > 0;
        const bool hasConnect = request.connectTimeoutMs > 0;
        const auto totalDeadline = start + std::chrono::milliseconds(hasTotal ? request.timeoutMs : 0);
        const auto connectDeadline =
            start + std::chrono::milliseconds(hasConnect ? request.connectTimeoutMs : 0);
        constexpr long long kIdleTimeoutMs = 20000;
        auto lastProgressAt = start;
        curl_off_t lastBytes = -1;
        bool connected = false;
        bool timedOut = false;
        int running = 1;
        while (true) {
            const size_t bodyBefore = body.size();
            const size_t headerBefore = headers.size();
            CURLMcode performCode = curl_multi_perform(multi, &running);
            if (performCode != CURLM_OK && performCode != CURLM_UNKNOWN_OPTION) {
                timeoutDetail = "multi 接口错误 " + std::to_string(static_cast<int>(performCode));
                code = CURLE_FAILED_INIT;
                break;
            }
            if (running == 0) break;
            if (progressState.aborted.load()) break;

            double connectTime = 0.0;
            curl_easy_getinfo(curl, CURLINFO_CONNECT_TIME, &connectTime);
            if (connectTime > 0.0) connected = true;

            const auto now = std::chrono::steady_clock::now();
            curl_off_t bytes = 0;
            curl_easy_getinfo(curl, CURLINFO_SIZE_DOWNLOAD_T, &bytes);
            const bool progressed =
                body.size() != bodyBefore || headers.size() != headerBefore || bytes != lastBytes;
            if (progressed) {
                lastBytes = bytes;
                lastProgressAt = now;
            } else if (!hasTotal) {
                const long long idle = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           now - lastProgressAt)
                                           .count();
                if (idle > kIdleTimeoutMs) {
                    timedOut = true;
                    timeoutDetail = "空闲超时（" + std::to_string(kIdleTimeoutMs / 1000) +
                                    " 秒未收到数据）";
                    break;
                }
            }

            long waitMs = progressed ? 0 : 50;
            if (hasTotal) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(totalDeadline - now).count();
                if (left <= 0) {
                    timedOut = true;
                    timeoutDetail = "请求超时（超过 " + std::to_string(request.timeoutMs) + " ms）";
                    break;
                }
                waitMs = std::min<long>(waitMs, left);
            }
            if (!connected && hasConnect) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(connectDeadline - now).count();
                if (left <= 0) {
                    timedOut = true;
                    timeoutDetail = "连接超时（超过 " + std::to_string(request.connectTimeoutMs) + " ms）";
                    break;
                }
                waitMs = std::min<long>(waitMs, left);
            }
            if (waitMs > 0) {
                curl_multi_poll(multi, nullptr, 0, static_cast<int>(std::max<long>(1, waitMs)), nullptr);
            }
        }

        if (timedOut) {
            code = CURLE_OPERATION_TIMEDOUT;
        } else if (code == CURLE_OK) {
            CURLMsg* message = nullptr;
            int remaining = 0;
            CURLcode result = CURLE_OK;
            while ((message = curl_multi_info_read(multi, &remaining)) != nullptr) {
                if (message->msg == CURLMSG_DONE) {
                    result = message->data.result;
                    break;
                }
            }
            if (progressState.aborted.load()) {
                result = CURLE_ABORTED_BY_CALLBACK;
            }
            code = result;
        }
        curl_multi_remove_handle(multi, curl);
        curl_multi_cleanup(multi);
    }

    if (code != CURLE_OK) {
        response.code = static_cast<int>(code);
        if (code == CURLE_OPERATION_TIMEDOUT) {
            const long limit = request.timeoutMs > 0 ? request.timeoutMs : request.connectTimeoutMs;
            response.error = !timeoutDetail.empty()
                                 ? timeoutDetail
                                 : "Operation timed out after " + std::to_string(limit) + " ms";
        } else if (code == CURLE_ABORTED_BY_CALLBACK && progressState.aborted.load()) {
            response.error = "aborted";
        } else {
            response.error = errorBuffer[0] != '\0' ? errorBuffer : curl_easy_strerror(code);
        }
        if (progressState.aborted.load()) response.error = "aborted";
    }

    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    response.status = status;

    char* effective = nullptr;
    if (curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective) == CURLE_OK &&
        effective != nullptr) {
        response.finalUrl = effective;
    }
    double elapsed = 0.0;
    curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME, &elapsed);
    response.elapsed = elapsed;

    curl_slist_free_all(resolveList);
    curl_slist_free_all(headerList);
    curl_easy_cleanup(curl);

    if (!response.error.empty() && response.error != "aborted") {
        const long long totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - requestStarted)
                                      .count();
        Logger::instance().warn(
            "http", (request.method.empty() ? std::string("GET") : request.method) + " " +
                        urlHost(request.url) + " 失败：" + response.errorSummary() + "（" +
                        std::to_string(totalMs) + "ms" +
                        (proxy.enabled() ? "，代理 " + proxy.host + ":" + std::to_string(proxy.port)
                                         : "") +
                        "）");
    }

    response.headers = std::move(headers);
    response.contentType = response.header("content-type");
    response.body = std::move(body);
    response.charset = detectCharset(response.contentType, response.body);
    response.text = toUtf8(response.body, response.charset);

    return response;
}

HttpResponse HttpClient::get(const std::string& url,
                             const std::map<std::string, std::string>& headers) {
    HttpRequest request;
    request.method = "GET";
    request.url = url;
    request.headers = headers;
    return send(request);
}

HttpResponse HttpClient::postJson(const std::string& url, const std::string& json,
                                  const std::map<std::string, std::string>& headers) {
    HttpRequest request;
    request.method = "POST";
    request.url = url;
    request.body = json;
    request.bodyType = "json";
    request.headers = headers;
    return send(request);
}

HttpResponse HttpClient::postForm(const std::string& url,
                                  const std::map<std::string, std::string>& fields,
                                  const std::map<std::string, std::string>& headers) {
    std::string encoded;
    for (const auto& entry : fields) {
        if (!encoded.empty()) encoded += "&";
        encoded += urlEncode(entry.first) + "=" + urlEncode(entry.second);
    }
    HttpRequest request;
    request.method = "POST";
    request.url = url;
    request.body = encoded;
    request.bodyType = "form";
    request.headers = headers;
    return send(request);
}

bool HttpClient::download(const std::string& url, const std::string& path,
                          const HttpProgress& progress) {
    HttpRequest request;
    request.method = "GET";
    request.url = url;
    request.progress = progress;
    request.timeoutMs = 0;  // a large download must not time out mid-flight
    HttpResponse response = send(request);
    if (!response.ok()) return false;

    FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) return false;
    const size_t written = std::fwrite(response.body.data(), 1, response.body.size(), file);
    std::fclose(file);
    return written == response.body.size();
}

bool HttpClient::fetchBytes(const std::string& url, std::string& out,
                            const std::map<std::string, std::string>& headers) {
    HttpResponse response = get(url, headers);
    if (!response.ok()) return false;
    out = std::move(response.body);
    return true;
}

std::string urlEncode(const std::string& value) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        if (isUnreserved(static_cast<char>(c))) {
            out += static_cast<char>(c);
        } else if (c == ' ') {
            out += '+';  // form encoding uses '+' for a space
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

std::string urlEncodePath(const std::string& value) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        if (isUnreserved(static_cast<char>(c)) || c == '/') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

bool isValidHttpUrl(const std::string& url) {
    if (url.empty()) return false;
    auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos || schemeEnd == 0) return false;
    std::string scheme = lower(url.substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https") return false;
    auto hostStart = schemeEnd + 3;
    auto hostEnd = url.find_first_of("/?#", hostStart);
    std::string authority = url.substr(hostStart, hostEnd == std::string::npos
                                                      ? std::string::npos
                                                      : hostEnd - hostStart);
    if (authority.empty()) return false;
    // strip userinfo
    auto at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    if (authority.empty()) return false;
    return true;
}

std::string urlHost(const std::string& url) {
    auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return "";
    auto hostStart = schemeEnd + 3;
    auto hostEnd = url.find_first_of("/?#", hostStart);
    std::string authority = url.substr(hostStart, hostEnd == std::string::npos
                                                      ? std::string::npos
                                                      : hostEnd - hostStart);
    auto at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    auto colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(']') == std::string::npos) {
        authority = authority.substr(0, colon);
    }
    return lower(authority);
}

std::string urlPath(const std::string& url) {
    auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return url;
    auto pathStart = url.find('/', schemeEnd + 3);
    if (pathStart == std::string::npos) return "/";
    return url.substr(pathStart);
}

std::string resolveUrl(const std::string& base, const std::string& relative) {
    if (relative.empty()) return base;
    // An absolute URL wins outright.
    if (relative.find("://") != std::string::npos) return relative;
    // Protocol-relative: keep the base's scheme.
    if (relative.rfind("//", 0) == 0) {
        auto schemeEnd = base.find("://");
        if (schemeEnd == std::string::npos) return "https:" + relative;
        return base.substr(0, schemeEnd) + ":" + relative;
    }

    auto schemeEnd = base.find("://");
    if (schemeEnd == std::string::npos) return relative;
    auto authorityStart = schemeEnd + 3;
    auto pathStart = base.find('/', authorityStart);
    std::string authority = base.substr(authorityStart, pathStart == std::string::npos
                                                        ? std::string::npos
                                                        : pathStart - authorityStart);
    std::string scheme = base.substr(0, schemeEnd);

    if (relative[0] == '/') {
        return scheme + "://" + authority + relative;
    }
    if (relative[0] == '?') {
        std::string basePath = pathStart == std::string::npos ? "/" : base.substr(pathStart);
        auto queryPos = basePath.find('?');
        if (queryPos != std::string::npos) basePath = basePath.substr(0, queryPos);
        return scheme + "://" + authority + basePath + relative;
    }
    if (relative[0] == '#') {
        return base + relative;
    }

    // Relative to the base's directory.
    std::string basePath = pathStart == std::string::npos ? "/" : base.substr(pathStart);
    auto queryPos = basePath.find_first_of("?#");
    if (queryPos != std::string::npos) basePath = basePath.substr(0, queryPos);
    auto lastSlash = basePath.rfind('/');
    std::string directory = lastSlash == std::string::npos ? "/" : basePath.substr(0, lastSlash + 1);
    std::string combined = directory + relative;

    // Normalise "." and ".." segments.
    std::vector<std::string> segments;
    std::string segment;
    std::istringstream stream(combined);
    bool trailingSlash = !combined.empty() && combined.back() == '/';
    while (std::getline(stream, segment, '/')) {
        if (segment.empty() || segment == ".") continue;
        if (segment == "..") {
            if (!segments.empty()) segments.pop_back();
            continue;
        }
        segments.push_back(segment);
    }
    std::string path = "/";
    for (size_t i = 0; i < segments.size(); ++i) {
        path += segments[i];
        if (i + 1 < segments.size()) path += "/";
    }
    if (trailingSlash && path.back() != '/') path += "/";
    return scheme + "://" + authority + path;
}

std::string detectCharset(const std::string& contentType, const std::string& body) {
    // 1. The Content-Type header, which is what a well-behaved server sends.
    auto lowered = lower(contentType);
    auto charsetPos = lowered.find("charset=");
    if (charsetPos != std::string::npos) {
        std::string value = contentType.substr(charsetPos + 8);
        auto end = value.find_first_of(";\"' \t\r\n");
        if (end != std::string::npos) value = value.substr(0, end);
        value = trimAscii(value);
        if (!value.empty()) return lower(value);
    }

    // 2. A <meta charset> or http-equiv declaration in the first 2 KiB.
    const size_t head = std::min<size_t>(body.size(), 2048);
    std::string headText = lower(body.substr(0, head));
    auto metaPos = headText.find("charset");
    if (metaPos != std::string::npos) {
        auto equals = headText.find_first_of("=:", metaPos);
        if (equals != std::string::npos && equals - metaPos < 16) {
            std::string value = body.substr(equals + 1, 64);
            // skip optional quotes and whitespace
            auto start = value.find_first_not_of(" \t\"'");
            if (start != std::string::npos) {
                value = value.substr(start);
                auto end = value.find_first_of("\"' \t\r\n>;");
                if (end != std::string::npos) value = value.substr(0, end);
                value = trimAscii(value);
                if (!value.empty()) return lower(value);
            }
        }
    }

    // 3. A BOM is unambiguous.
    if (body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF &&
        static_cast<unsigned char>(body[1]) == 0xBB &&
        static_cast<unsigned char>(body[2]) == 0xBF) {
        return "utf-8";
    }
    if (body.size() >= 2 && static_cast<unsigned char>(body[0]) == 0xFF &&
        static_cast<unsigned char>(body[1]) == 0xFE) {
        return "utf-16le";
    }
    if (body.size() >= 2 && static_cast<unsigned char>(body[0]) == 0xFE &&
        static_cast<unsigned char>(body[1]) == 0xFF) {
        return "utf-16be";
    }
    return "utf-8";
}

std::string toUtf8(const std::string& bytes, const std::string& charset) {
    std::string from = lower(charset);
    if (from.empty() || from == "utf-8" || from == "utf8" || from == "us-ascii" ||
        from == "ascii") {
        return bytes;
    }
    // The names Chinese sites use for the two encodings we actually meet.
    if (from == "gb2312" || from == "gbk" || from == "gb18030" || from == "cp936" ||
        from == "x-gbk" || from == "ms936") {
        from = "gb18030";  // a superset, so every GB2312/GBK byte stays valid
    }

    iconv_t handle = iconv_open("UTF-8", from.c_str());
    if (handle == reinterpret_cast<iconv_t>(-1)) return bytes;

    std::string out;
    out.reserve(bytes.size() * 2);
    char* input = const_cast<char*>(bytes.data());
    size_t inputLeft = bytes.size();
    char buffer[4096];

    while (inputLeft > 0) {
        char* output = buffer;
        size_t outputLeft = sizeof(buffer);
        const size_t result = iconv(handle, &input, &inputLeft, &output, &outputLeft);
        out.append(buffer, sizeof(buffer) - outputLeft);
        if (result == static_cast<size_t>(-1)) {
            if (errno == E2BIG) continue;  // buffer full, loop again
            // An invalid byte: copy it through and move on, so one bad byte
            // never costs us the rest of the page.
            out += *input;
            ++input;
            --inputLeft;
        }
    }
    iconv_close(handle);
    return out;
}


std::string curlErrorText(int code) {
    switch (code) {
        case 1: return "不支持的协议";
        case 3: return "URL 格式错误";
        case 5: return "无法解析代理主机";
        case 6: return "无法解析主机";
        case 7: return "无法连接服务器";
        case 8: return "服务器响应异常";
        case 12: return "连接超时";
        case 18: return "传输数据不完整";
        case 23: return "写入数据失败";
        case 27: return "内存分配失败";
        case 28: return "请求超时";
        case 35: return "TLS 握手失败";
        case 51: return "证书校验失败";
        case 52: return "服务器未返回数据";
        case 55: return "网络发送失败";
        case 56: return "接收数据失败";
        case 58: return "本地证书错误";
        case 60: return "证书校验失败";
        case 77: return "CA 证书文件错误";
        case 90: return "证书名称不匹配";
        case -1: return "请求地址为空";
        case -2: return "网络模块初始化失败";
        default: return "网络错误";
    }
}

std::string HttpResponse::errorCodeText() const {
    if (code > 0) {
        return "错误代码 " + std::to_string(code) + "（" + curlErrorText(code) + "）";
    }
    if (code < 0) return "错误代码 " + std::to_string(code) + "（" + curlErrorText(code) + "）";
    if (status >= 300) return "HTTP " + std::to_string(status);
    if (!error.empty()) {
        if (error == "aborted") return "错误代码 42（请求已取消）";
        return "错误代码 0（" + error + "）";
    }
    return "";
}

std::string HttpResponse::errorSummary() const {
    const std::string label = errorCodeText();
    if (!error.empty() && label.find(error) == std::string::npos) {
        return label.empty() ? error : label + " " + error;
    }
    return label;
}

}  // namespace animes5
