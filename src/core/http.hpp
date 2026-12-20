// AnimeS5 - HTTP client built on libcurl.
//
// Wraps libcurl with the pieces every Kazumi-compatible rule needs: custom
// User-Agent / Referer, cookie jar, proxy (HTTP / SOCKS5), redirects, timeouts,
// retries and charset handling.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace animes5 {

/// One HTTP response. `body` is already decoded from the transfer encoding;
/// `charset` is what the server declared (or what we sniffed), and `text`
/// holds the body transcoded to UTF-8 when that is possible.
struct HttpResponse {
    long status = 0;
    std::string body;
    std::string text;       ///< body transcoded to UTF-8
    std::string charset;    ///< detected / declared charset
    std::string finalUrl;   ///< after redirects
    std::string contentType;
    std::map<std::string, std::string> headers;  ///< lower-cased keys
    std::string error;      ///< transport error, empty on success
    /// libcurl result code (CURLE_*), 0 on success, negative for local
    /// validation errors (empty url, curl init failed).
    int code = 0;
    double elapsed = 0.0;   ///< seconds

    bool ok() const { return error.empty() && status >= 200 && status < 300; }
    std::string header(const std::string& name) const;

    /// A short, user-facing code such as "错误代码 6（无法解析主机）" or
    /// "HTTP 404", so a failure on the console can be reported verbatim.
    std::string errorCodeText() const;
    /// errorCodeText() followed by the transport detail when there is one.
    std::string errorSummary() const;
};

/// Human readable Chinese label for a libcurl error code.
std::string curlErrorText(int code);

/// Resolves `host` to an IPv4 string with a bounded lookup (sceNetResolver on
/// the console, getaddrinfo elsewhere). Returns false and fills `curlCode` (6)
/// and `detail` on failure; `elapsedMs` reports how long it took either way.
bool resolveHost(const std::string& host, std::string& ip, int& curlCode, std::string& detail,
                 int& elapsedMs);

/// Progress callback: returns false to abort the transfer.
using HttpProgress = std::function<bool(size_t downloaded, size_t total)>;

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::map<std::string, std::string> headers;
    std::string body;
    std::string bodyType;  ///< "json" | "form" | "" (none)
    int timeoutMs = 20000;
    int connectTimeoutMs = 10000;
    int maxRedirects = 5;
    bool followRedirects = true;
    bool verifyPeer = true;
    bool useCookies = true;
    HttpProgress progress;
};

/// A proxy as the settings page stores it.
struct ProxyConfig {
    enum class Type { None, Http, Socks5 };
    Type type = Type::None;
    std::string host;
    int port = 0;
    std::string username;
    std::string password;

    bool enabled() const { return type != Type::None && !host.empty() && port > 0; }
    /// The URL libcurl expects, e.g. "socks5h://user:pass@1.2.3.4:1080".
    std::string toCurlUrl() const;
};

/// Process-wide HTTP client. Thread safe: each call runs on its own easy
/// handle, and the shared state (cookie jar, proxy) is guarded.
class HttpClient {
public:
    static HttpClient& instance();

    HttpResponse send(const HttpRequest& request);

    /// Convenience wrappers.
    HttpResponse get(const std::string& url,
                     const std::map<std::string, std::string>& headers = {});
    HttpResponse postJson(const std::string& url, const std::string& json,
                          const std::map<std::string, std::string>& headers = {});
    HttpResponse postForm(const std::string& url,
                          const std::map<std::string, std::string>& fields,
                          const std::map<std::string, std::string>& headers = {});

    /// Downloads to a file. Returns true on success.
    bool download(const std::string& url, const std::string& path,
                  const HttpProgress& progress = nullptr);

    /// Fetches into memory, for images and small assets.
    bool fetchBytes(const std::string& url, std::string& out,
                    const std::map<std::string, std::string>& headers = {});

    void setProxy(const ProxyConfig& proxy);
    ProxyConfig proxy() const;

    void setUserAgent(const std::string& ua);
    std::string userAgent() const;

    /// Cookie jar persisted under the data directory, so a site that hands out
    /// a clearance cookie keeps recognising us between launches.
    void setCookieJarPath(const std::string& path);
    void clearCookies();

    /// Global default headers merged into every request (rule-supplied ones win).
    void setDefaultHeader(const std::string& name, const std::string& value);

private:
    HttpClient();
    ~HttpClient();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Percent-encodes for use in a query string (application/x-www-form-urlencoded).
std::string urlEncode(const std::string& value);
/// Encodes one path segment (keeps '/' out of the escaping).
std::string urlEncodePath(const std::string& value);
/// Resolves `relative` against `base`, the way a browser would. Kazumi rules
/// return both absolute and relative episode links, so this runs on every one.
std::string resolveUrl(const std::string& base, const std::string& relative);
/// True when `url` is a syntactically valid absolute http(s) URL.
bool isValidHttpUrl(const std::string& url);
/// Host part of `url`, lower-cased, without the port.
std::string urlHost(const std::string& url);
/// Path + query of `url`, for building Referer values.
std::string urlPath(const std::string& url);

/// Decodes `bytes` from `charset` to UTF-8. Unknown charsets return `bytes`
/// unchanged, which is what a rule would have seen anyway.
std::string toUtf8(const std::string& bytes, const std::string& charset);
/// Best-effort charset detection from a Content-Type header or an HTML meta tag.
std::string detectCharset(const std::string& contentType, const std::string& body);

}  // namespace animes5
