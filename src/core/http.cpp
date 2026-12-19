// AnimeS5 - HTTP client implementation (libcurl).
#include "http.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <sstream>

#include <curl/curl.h>
#include <iconv.h>

#include "store.hpp"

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

std::string trim(const std::string& value) {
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

/// Characters that stay literal in application/x-www-form-urlencoded.
bool isUnreserved(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' ||
           c == '.' || c == '~';
}

}  // namespace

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

    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, writeHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headers);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errorBuffer);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");  // gzip/deflate/br/zstd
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

    if (proxy.enabled()) {
        std::string proxyUrl = proxy.toCurlUrl();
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
    // non-blocking, and this loop enforces both deadlines itself.
    CURLcode code = CURLE_OK;
    CURLM* multi = curl_multi_init();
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
        bool connected = false;
        bool timedOut = false;
        int running = 1;
        while (true) {
            CURLMcode performCode = curl_multi_perform(multi, &running);
            if (performCode != CURLM_OK && performCode != CURLM_UNKNOWN_OPTION) {
                break;
            }
            if (running == 0) break;
            if (progressState.aborted.load()) break;

            double connectTime = 0.0;
            curl_easy_getinfo(curl, CURLINFO_CONNECT_TIME, &connectTime);
            if (connectTime > 0.0) connected = true;

            const auto now = std::chrono::steady_clock::now();
            long waitMs = 100;
            if (hasTotal) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(totalDeadline - now).count();
                if (left <= 0) {
                    timedOut = true;
                    break;
                }
                waitMs = std::min<long>(waitMs, left);
            }
            if (!connected && hasConnect) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(connectDeadline - now).count();
                if (left <= 0) {
                    timedOut = true;
                    break;
                }
                waitMs = std::min<long>(waitMs, left);
            }
            curl_multi_poll(multi, nullptr, 0, static_cast<int>(std::max<long>(1, waitMs)), nullptr);
        }

        if (timedOut) {
            code = CURLE_OPERATION_TIMEDOUT;
        } else {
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
            // No DONE message yet (loop broke on an error) is treated as ok if
            // the handle was not reported failed; otherwise report its code.
            code = result;
        }
        curl_multi_remove_handle(multi, curl);
        curl_multi_cleanup(multi);
    }

    if (code != CURLE_OK) {
        response.code = static_cast<int>(code);
        if (code == CURLE_OPERATION_TIMEDOUT) {
            const long limit = request.timeoutMs > 0 ? request.timeoutMs : request.connectTimeoutMs;
            response.error = "Operation timed out after " + std::to_string(limit) + " ms";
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

    curl_slist_free_all(headerList);
    curl_easy_cleanup(curl);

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
        value = trim(value);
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
                value = trim(value);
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
