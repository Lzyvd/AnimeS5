// AnimeS5 - media URL resolver implementation.
#include "media_resolver.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include "../core/http.hpp"
#include "../core/logger.hpp"
#include "../core/util.hpp"

namespace animes5 {
namespace {

using json = nlohmann::json;

std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

bool isValidUtf8(const std::string& text) {
    size_t i = 0;
    const size_t n = text.size();
    auto cont = [&text, n](size_t at) {
        return at < n && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80;
    };
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            ++i;
        } else if (c >= 0xC2 && c <= 0xDF) {
            if (!cont(i + 1)) return false;
            i += 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            if (!cont(i + 1) || !cont(i + 2)) return false;
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0)) return false;
            i += 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            if (!cont(i + 1) || !cont(i + 2) || !cont(i + 3)) return false;
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            if ((c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90)) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

std::string toUtf8IfNeeded(const std::string& body, const std::string& charset) {
    if (lowerAscii(charset) == "utf-8" || lowerAscii(charset) == "utf8") {
        return body;
    }
    const std::string converted = toUtf8(body, charset);
    return isValidUtf8(converted) ? converted : body;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out += static_cast<char>(cp);
    } else if (cp <= 0x7FF) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/// Decodes the JavaScript string escapes that appear in player configs.
std::string decodeJsEscapes(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if (c != '\\' || i + 1 >= value.size()) {
            out += c;
            continue;
        }
        const char n = value[i + 1];
        if (n == 'u' && i + 5 < value.size()) {
            int code = 0;
            bool ok = true;
            for (int k = 0; k < 4; ++k) {
                const int v = hexValue(value[i + 2 + static_cast<size_t>(k)]);
                if (v < 0) {
                    ok = false;
                    break;
                }
                code = (code << 4) | v;
            }
            if (ok) {
                uint32_t cp = static_cast<uint32_t>(code);
                i += 5;
                // Surrogate pair.
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < value.size() &&
                    value[i + 1] == '\\' && value[i + 2] == 'u') {
                    int low = 0;
                    bool lowOk = true;
                    for (int k = 0; k < 4; ++k) {
                        const int v = hexValue(value[i + 3 + static_cast<size_t>(k)]);
                        if (v < 0) {
                            lowOk = false;
                            break;
                        }
                        low = (low << 4) | v;
                    }
                    if (lowOk && low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (static_cast<uint32_t>(low) - 0xDC00);
                        i += 6;
                    }
                }
                appendUtf8(out, cp);
                continue;
            }
        }
        if (n == 'x' && i + 3 < value.size()) {
            const int hi = hexValue(value[i + 2]);
            const int lo = hexValue(value[i + 3]);
            if (hi >= 0 && lo >= 0) {
                appendUtf8(out, static_cast<uint32_t>((hi << 4) | lo));
                i += 3;
                continue;
            }
        }
        switch (n) {
            case '/': out += '/'; break;
            case '\\': out += '\\'; break;
            case '"': out += '"'; break;
            case '\'': out += '\''; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            default: out += n; break;
        }
        ++i;
    }
    return out;
}

/// Percent-decoding for MacCMS's `escape(url)` / `unescape(url)` form. '+' is
/// kept as a literal plus: stream signatures may contain one.
std::string percentDecode(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' && i + 2 < value.size()) {
            const int hi = hexValue(value[i + 1]);
            const int lo = hexValue(value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += value[i];
    }
    return out;
}

std::string base64Decode(const std::string& input) {
    static const int8_t kTable[256] = {
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 62, -1, 62, -1, 63,
        52, 53, 54, 55, 56, 57, 58, 59, 60, 61, -1, -1, -1, -1, -1, -1,
        -1,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14,
        15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, -1, -1, -1, -1, 63,
        -1, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40,
        41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    };
    std::string out;
    int buffer = 0;
    int bits = 0;
    for (unsigned char c : input) {
        if (c == '=') break;
        const int value = kTable[c];
        if (value < 0) continue;
        buffer = (buffer << 6) | value;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((buffer >> bits) & 0xFF);
        }
    }
    return out;
}

/// AES-128-CBC decryption with PKCS#7 padding, used by MacCMS "vxdev" player
/// pages that hand out an encrypted play token.
std::string aes128CbcDecrypt(const std::string& base64Cipher, const std::string& keyHex,
                             const std::string& ivHex) {
    auto hexBytes = [](const std::string& hex) {
        std::string bytes;
        for (size_t i = 0; i + 1 < hex.size(); i += 2) {
            const int hi = hexValue(hex[i]);
            const int lo = hexValue(hex[i + 1]);
            if (hi < 0 || lo < 0) return std::string();
            bytes += static_cast<char>((hi << 4) | lo);
        }
        return bytes;
    };
    const std::string key = hexBytes(keyHex);
    const std::string iv = hexBytes(ivHex);
    const std::string cipher = base64Decode(base64Cipher);
    if (key.size() != 16 || iv.size() != 16 || cipher.empty() || cipher.size() % 16 != 0) {
        return "";
    }
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) return "";
    std::string out(cipher.size() + 16, '\0');
    int written = 0;
    int total = 0;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr,
                                 reinterpret_cast<const unsigned char*>(key.data()),
                                 reinterpret_cast<const unsigned char*>(iv.data())) == 1 &&
              EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(&out[0]), &written,
                                reinterpret_cast<const unsigned char*>(cipher.data()),
                                static_cast<int>(cipher.size())) == 1;
    if (ok) {
        total = written;
        int finalWritten = 0;
        ok = EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(&out[0]) + total,
                                 &finalWritten) == 1;
        total += finalWritten;
    }
    EVP_CIPHER_CTX_free(ctx);
    if (!ok || total <= 0) return "";
    out.resize(static_cast<size_t>(total));
    return out;
}

/// Reads `name=value` from a URL query string.
std::string queryValue(const std::string& url, const std::string& name) {
    const size_t question = url.find('?');
    if (question == std::string::npos) return "";
    const std::string query = url.substr(question + 1);
    size_t start = 0;
    while (start <= query.size()) {
        size_t end = query.find('&', start);
        if (end == std::string::npos) end = query.size();
        const std::string pair = query.substr(start, end - start);
        const size_t equals = pair.find('=');
        if (equals != std::string::npos && lowerAscii(pair.substr(0, equals)) == lowerAscii(name)) {
            return percentDecode(pair.substr(equals + 1));
        }
        if (end == query.size()) break;
        start = end + 1;
    }
    return "";
}

/// Finds the JSON object that starts after `needle` and returns its text.
/// Braces inside strings are ignored, so player_aaaa and friends parse safely.
std::string extractJsonObjectAfter(const std::string& text, const std::string& needle,
                                   size_t* matchPos = nullptr) {
    const size_t at = text.find(needle);
    if (at == std::string::npos) return "";
    const size_t start = text.find('{', at + needle.size());
    if (start == std::string::npos) return "";
    int depth = 0;
    char quote = 0;
    bool escaped = false;
    for (size_t i = start; i < text.size(); ++i) {
        const char c = text[i];
        if (quote != 0) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == quote) {
                quote = 0;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth == 0) {
                if (matchPos != nullptr) *matchPos = at;
                return text.substr(start, i - start + 1);
            }
        }
    }
    return "";
}

/// The value of a JavaScript string assignment such as `window.x = "..."`.
std::string extractJsStringAssignment(const std::string& text, const std::string& name) {
    const size_t at = text.find(name);
    if (at == std::string::npos) return "";
    size_t equals = text.find('=', at + name.size());
    if (equals == std::string::npos) return "";
    size_t start = text.find_first_of("\"'", equals + 1);
    if (start == std::string::npos) return "";
    const char quote = text[start];
    std::string raw;
    bool escaped = false;
    for (size_t i = start + 1; i < text.size(); ++i) {
        const char c = text[i];
        if (escaped) {
            raw += '\\';
            raw += c;
            escaped = false;
            continue;
        }
        if (c == '\\') {
            escaped = true;
            continue;
        }
        if (c == quote) break;
        raw += c;
    }
    return decodeJsEscapes(raw);
}

std::string originOf(const std::string& url) {
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos) return "";
    const size_t slash = url.find('/', scheme + 3);
    return slash == std::string::npos ? url : url.substr(0, slash);
}

std::string trimUrlPunctuation(std::string url) {
    while (!url.empty()) {
        const char c = url.back();
        if (c == '"' || c == '\'' || c == ')' || c == '(' || c == ',' || c == ';' || c == ']' ||
            c == '}' || c == '>' || c == ' ' || c == '\r' || c == '\n' || c == '\t') {
            url.pop_back();
        } else {
            break;
        }
    }
    return url;
}

/// Extracts the printable URL from a value that may be JS-escaped or wrapped
/// in quotes, then resolves it against `base`.
std::string cleanUrlCandidate(const std::string& raw, const std::string& base) {
    std::string value = trim(decodeHtmlEntities(decodeJsEscapes(trim(raw))));
    if (value.size() >= 2 &&
        ((value.front() == '"' && value.back() == '"') ||
         (value.front() == '\'' && value.back() == '\''))) {
        value = value.substr(1, value.size() - 2);
    }
    value = trimUrlPunctuation(value);
    if (value.empty() || startsWith(lowerAscii(value), "javascript:") ||
        startsWith(lowerAscii(value), "data:") || startsWith(lowerAscii(value), "about:")) {
        return "";
    }
    if (startsWith(value, "//")) value = "https:" + value;
    if (!startsWith(lowerAscii(value), "http://") && !startsWith(lowerAscii(value), "https://")) {
        if (value.find(".m3u8") == std::string::npos && value.find(".mp4") == std::string::npos &&
            value.find("/play") == std::string::npos && value.find("/api/") == std::string::npos &&
            value.find("player") == std::string::npos) {
            return "";
        }
        value = resolveUrl(base, value);
    }
    return isValidHttpUrl(value) ? value : "";
}

std::string jsonStringValue(const json& object, const char* key) {
    auto it = object.find(key);
    if (it == object.end()) return "";
    if (it->is_string()) return it->get<std::string>();
    return "";
}

int mediaScore(const std::string& url, const std::string& context) {
    const std::string lowered = lowerAscii(url);
    int score = 0;
    if (lowered.find(".m3u8") != std::string::npos) {
        score += 100;
    } else if (lowered.find(".mp4") != std::string::npos) {
        score += 85;
    } else if (lowered.find(".mpd") != std::string::npos) {
        score += 75;
    } else if (lowered.find(".flv") != std::string::npos ||
               lowered.find(".webm") != std::string::npos) {
        score += 65;
    } else {
        return -1;
    }
    // Adverts and posters often sit next to the real stream URL.
    for (const char* bad : {"/ad/", "/ads/", "advert", "doubleclick", "googlesyndication",
                            "tracker", "pixel", "/promo/", "/sample", "/trailer", "poster",
                            "sprite", "thumb"}) {
        if (lowered.find(bad) != std::string::npos) score -= 200;
    }
    const std::string ctx = lowerAscii(context);
    for (const char* good : {"player", "video", "m3u8", "source", "play", "stream", "url"}) {
        if (ctx.find(good) != std::string::npos) {
            score += 8;
            break;
        }
    }
    return score;
}

class Resolver {
public:
    Resolver(std::map<std::string, std::string> headers, const MediaResolveProgress& progress)
        : baseHeaders_(std::move(headers)), progress_(progress) {}

    MediaResolveResult run(const std::string& pageUrl) {
        if (!isValidHttpUrl(pageUrl)) {
            fail("播放页地址无效：" + pageUrl);
        } else {
            addLog("开始解析播放地址: " + pageUrl);
            resolvePage(pageUrl, "", 0);
        }
        MediaResolveResult out;
        out.ok = !media_.empty();
        out.url = media_;
        out.referer = referer_;
        out.error = error_;
        out.log = lines_;
        return out;
    }

private:
    std::map<std::string, std::string> baseHeaders_;
    MediaResolveProgress progress_;
    std::vector<std::string> lines_;
    std::set<std::string> visited_;
    std::string media_;
    std::string referer_;
    std::string error_;
    int httpRequests_ = 0;

    void addLog(const std::string& line) {
        lines_.push_back(line);
        if (progress_) progress_(line);
    }

    void fail(const std::string& reason) {
        if (error_.empty()) error_ = reason;
        addLog("失败: " + reason);
    }

    std::map<std::string, std::string> headersFor(const std::string& referer) const {
        std::map<std::string, std::string> headers = baseHeaders_;
        if (!referer.empty()) {
            headers["referer"] = referer;
        } else {
            for (auto it = headers.begin(); it != headers.end();) {
                if (lowerAscii(it->first) == "referer") {
                    it = headers.erase(it);
                } else {
                    ++it;
                }
            }
        }
        return headers;
    }

    /// One bounded GET. Returns false and fills `error` on a transport error or
    /// a non-2xx status; `response` is still filled for the diagnostics log.
    bool fetch(const std::string& url, const std::string& referer, HttpResponse& response,
               int timeoutMs = 12000) {
        if (++httpRequests_ > 12) {
            error_ = "解析跳转次数过多（超过 12 次请求）";
            return false;
        }
        const std::string host = urlHost(url);
        addLog("请求页面: " + (host.empty() ? url : host + urlPath(url)));
        HttpRequest request;
        request.method = "GET";
        request.url = url;
        request.headers = headersFor(referer);
        request.timeoutMs = timeoutMs;
        request.connectTimeoutMs = 6000;
        request.maxRedirects = 5;
        request.useCookies = true;
        response = HttpClient::instance().send(request);
        if (!response.error.empty()) {
            error_ = "页面请求失败：" + response.errorSummary();
            addLog("请求失败: " + error_);
            return false;
        }
        const long long bytes = static_cast<long long>(response.body.size());
        const std::string kb = bytes >= 1024 ? std::to_string(bytes / 1024) + " KB" : std::to_string(bytes) + " B";
        addLog("HTTP " + std::to_string(response.status) + " · " + kb + " · " +
               (response.charset.empty() ? "utf-8" : response.charset));
        if (response.status < 200 || response.status >= 300) {
            error_ = "播放页返回 HTTP " + std::to_string(response.status);
            addLog("请求失败: " + error_);
            return false;
        }
        return true;
    }

    bool postJson(const std::string& url, const std::string& body,
                  const std::map<std::string, std::string>& extraHeaders,
                  const std::string& referer, HttpResponse& response, int timeoutMs = 12000) {
        if (++httpRequests_ > 12) {
            error_ = "解析跳转次数过多（超过 12 次请求）";
            return false;
        }
        addLog("请求解析接口: " + urlHost(url) + urlPath(url));
        HttpRequest request;
        request.method = "POST";
        request.url = url;
        request.body = body;
        request.bodyType = "json";
        request.headers = headersFor(referer);
        for (const auto& entry : extraHeaders) request.headers[entry.first] = entry.second;
        request.timeoutMs = timeoutMs;
        request.connectTimeoutMs = 6000;
        request.useCookies = true;
        response = HttpClient::instance().send(request);
        if (!response.error.empty()) {
            error_ = "解析接口请求失败：" + response.errorSummary();
            addLog("解析接口失败: " + error_);
            return false;
        }
        addLog("解析接口 HTTP " + std::to_string(response.status));
        if (response.status < 200 || response.status >= 300) {
            error_ = "解析接口返回 HTTP " + std::to_string(response.status);
            return false;
        }
        return true;
    }

    void setMedia(const std::string& url, const std::string& referer, const std::string& how) {
        media_ = url;
        referer_ = referer;
        error_.clear();
        addLog(std::string("解析成功（") + how + "）: " + url);
    }

    bool follow(const std::string& nextUrl, const std::string& current, int depth) {
        if (nextUrl.empty()) return false;
        if (depth >= 5) {
            fail("播放页跳转层数过多");
            return false;
        }
        if (visited_.count(nextUrl) != 0) return false;
        addLog("继续解析下一层页面: " + nextUrl);
        return resolvePage(nextUrl, current, depth + 1);
    }

    bool resolvePage(const std::string& url, const std::string& referer, int depth) {
        if (media_.size() > 0) return true;
        if (visited_.count(url) != 0) return false;
        visited_.insert(url);

        if (MediaResolver::isDirectMediaUrl(url)) {
            setMedia(url, referer, "直链");
            return true;
        }
        // Player wrappers such as AtomPlayer carry the real stream in a query
        // parameter (`?url=https%3A%2F%2F...m3u8`).
        for (const char* key : {"url", "video", "file", "src", "play"}) {
            const std::string embedded = queryValue(url, key);
            if (MediaResolver::isDirectMediaUrl(embedded)) {
                addLog("页面参数已是媒体直链（" + std::string(key) + "）");
                setMedia(embedded, url, "页面参数");
                return true;
            }
        }

        HttpResponse response;
        if (!fetch(url, referer, response)) return false;
        if (MediaResolver::isDirectMediaUrl(response.finalUrl)) {
            setMedia(response.finalUrl, referer, "重定向到直链");
            return true;
        }
        const std::string contentType = lowerAscii(response.contentType);
        if (contentType.find("mpegurl") != std::string::npos ||
            contentType.find("video/") != std::string::npos ||
            contentType.find("audio/") != std::string::npos) {
            setMedia(url, referer, "媒体响应");
            return true;
        }
        if (response.finalUrl != url && !response.finalUrl.empty()) {
            visited_.insert(response.finalUrl);
        }

        std::string html = response.text;
        if (!isValidUtf8(html)) {
            std::string converted = toUtf8IfNeeded(response.body, response.charset);
            if (isValidUtf8(converted)) html = std::move(converted);
        }
        if (trim(html).empty()) {
            fail("播放页内容为空");
            return false;
        }
        const std::string trimmedHead = trimLeft(html);
        if (startsWith(trimmedHead, "#EXTM3U")) {
            setMedia(url, referer, "HLS 播放列表");
            return true;
        }
        // A player page is rarely bigger than a few hundred KB; cap regex work
        // on a pathological response.
        if (html.size() > 2 * 1024 * 1024) html.resize(2 * 1024 * 1024);

        // 1. MacCMS player_aaaa (7sefun, cyfz, mifun, dalvdm...).
        if (tryMacCms(html, url, depth)) return true;

        // 2. hhplayer bootstrap -> /api/parse (DM84 uses this).
        if (tryHhPlayer(html, url, response.finalUrl.empty() ? url : response.finalUrl, depth)) {
            return true;
        }

        // 3. xzh's signed playback ticket.
        if (tryXzh(html, url, depth)) return true;

        // 3b. Small parsers used as MacCMS iframes (api.php, vxdev.php).
        if (tryIntermediatePlayer(html, url, depth)) return true;

        // 4. Plain <video>/<source>/og:video tags.
        if (tryMediaTags(html, url, depth)) return true;

        // 5. Any direct media URL embedded in scripts or JSON.
        if (tryGenericMediaUrl(html, url, depth)) return true;

        // 6. A playable iframe.
        if (tryIframe(html, url, depth)) return true;

        // 7. JSON/JS config fields that point at another parser endpoint.
        if (tryConfigUrl(html, url, depth)) return true;

        fail("页面中没有找到可播放的视频地址（可能需要浏览器脚本或该源已失效）");
        return false;
    }

    bool handleResolvedPlayable(const std::string& candidate, const std::string& pageUrl,
                                const std::string& how, int depth) {
        std::string cleaned = cleanUrlCandidate(candidate, pageUrl);
        if (cleaned.empty()) return false;
        if (MediaResolver::isDirectMediaUrl(cleaned)) {
            setMedia(cleaned, pageUrl, how);
            return true;
        }
        if (depth < 4) return follow(cleaned, pageUrl, depth);
        return false;
    }

    bool tryMacCms(const std::string& html, const std::string& url, int depth) {
        const size_t at = html.find("player_aaaa");
        if (at == std::string::npos) return false;
        const std::string objectText = extractJsonObjectAfter(html, "player_aaaa");
        if (objectText.empty()) return false;
        json config;
        try {
            config = json::parse(objectText);
        } catch (const std::exception&) {
            addLog("发现 player_aaaa 但 JSON 解析失败");
            return false;
        }
        std::string raw = jsonStringValue(config, "url");
        int encrypt = 0;
        auto enc = config.find("encrypt");
        if (enc != config.end()) {
            if (enc->is_number_integer()) encrypt = enc->get<int>();
            else if (enc->is_string()) encrypt = parseInt(enc->get<std::string>(), 0);
        }
        addLog("发现 player_aaaa（encrypt=" + std::to_string(encrypt) + "）");
        if (raw.empty()) {
            raw = jsonStringValue(config, "url_next");
            if (!raw.empty()) addLog("当前集 url 为空，尝试 url_next");
        }
        if (raw.empty()) return false;

        std::string decoded = raw;
        if (encrypt == 2) {
            const std::string base = percentDecode(base64Decode(raw));
            if (!base.empty()) decoded = base;
        } else if (encrypt == 1) {
            decoded = percentDecode(raw);
        }
        decoded = decodeJsEscapes(decoded);
        if (decoded == raw && raw.find('%') != std::string::npos) decoded = percentDecode(raw);
        // Some templates lose the `?` of a query string and leave `.m3u8&t=...`.
        // Repair it before deciding whether this is already a media direct link.
        for (const char* ext : {".m3u8&", ".mp4&", ".flv&", ".m4v&"}) {
            const size_t at = decoded.find(ext);
            if (at != std::string::npos && decoded.find('?') == std::string::npos) {
                decoded[at + std::string(ext).size() - 1] = '?';
            }
        }
        std::string candidate = cleanUrlCandidate(decoded, url);
        if (candidate.empty() && !raw.empty()) {
            // Most MacCMS templates put a play token in `url` and build the
            // real iframe URL in page script or in /static/player/<from>.js.
            const std::regex inlineRe(R"re(['"]([^'"]+)['"]\s*\+\s*player_aaaa\.url)re");
            std::smatch inlineMatch;
            if (std::regex_search(html, inlineMatch, inlineRe)) {
                const std::string built = inlineMatch[1].str() + raw;
                addLog("player_aaaa 是播放令牌，页面拼出: " + built);
                if (follow(built, url, depth)) return true;
            }
            std::string from = jsonStringValue(config, "from");
            if (!from.empty()) {
                // Static player JS (e.g. /static/player/vxdev.js) builds an
                // iframe URL from a literal prefix + MacPlayer.PlayUrl.
                HttpResponse scriptResponse;
                const std::string scriptUrl =
                    originOf(url) + "/static/player/" + from + ".js";
                if (fetch(scriptUrl, url, scriptResponse, 8000)) {
                    const std::string& script = scriptResponse.text;
                    const std::regex prefixRe(
                        R"re(['"](https?://[^'"]+)['"]\s*\+\s*MacPlayer\.Parse\s*\+\s*MacPlayer\.PlayUrl)re");
                    std::smatch prefixMatch;
                    if (std::regex_search(script, prefixMatch, prefixRe)) {
                        std::string built = prefixMatch[1].str() + raw;
                        if (script.find("&referer=") != std::string::npos) {
                            built += "&referer=" + urlEncode(url);
                        }
                        addLog("静态播放器脚本拼出: " + built);
                        if (follow(built, url, depth)) return true;
                    }
                    // Online parse services are listed in playerconfig.js:
                    // "<from>": {"ps":"1","parse":"https://.../?url="}.
                    HttpResponse configResponse;
                    if (fetch(originOf(url) + "/static/js/playerconfig.js", url, configResponse,
                              8000) &&
                        !configResponse.text.empty()) {
                        std::string cfgText = configResponse.text;
                        size_t esc = 0;
                        while ((esc = cfgText.find("\\/", esc)) != std::string::npos) {
                            cfgText.replace(esc, 2, "/");
                            esc += 1;
                        }
                        const std::regex entryRe("\"" + from +
                                                 "\"\\s*:\\s*\\{[^}]*?\\\"parse\\\"\\s*:"
                                                 "\\s*\\\"([^\"]*)\\\"");
                        std::smatch entryMatch;
                        if (std::regex_search(cfgText, entryMatch, entryRe)) {
                            const std::string prefix = entryMatch[1].str();
                            if (!prefix.empty()) {
                                const std::string built = prefix + raw;
                                addLog("playerconfig 在线解析拼出: " + built);
                                if (follow(built, url, depth)) return true;
                            }
                        }
                    }
                }
            }
            addLog("player_aaaa 解码后不是有效地址（令牌未能解析）");
            return false;
        }
        if (candidate.empty()) {
            addLog("player_aaaa url 为空");
            return false;
        }
        addLog("player_aaaa 解码得到: " + candidate);
        if (MediaResolver::isDirectMediaUrl(candidate)) {
            setMedia(candidate, url, "player_aaaa");
            return true;
        }
        return follow(candidate, url, depth);
    }

    /// Handles the two common small iframe parsers:
    ///  * `const Url` + `const Sign` + $.ajax('api.php')   (data.m3u8.in)
    ///  * `var vid/t/token/act/play` + $.post('vxdev.php')  (yun.92cj.com)
    bool tryIntermediatePlayer(const std::string& html, const std::string& url, int depth) {
        // artplayer wrapper used by dm.sbdl.cc: a `config` object is posted to
        // api.php and the returned URL is AES-128-CBC encrypted.
        if (html.find("stray.start") != std::string::npos ||
            html.find("setting2.js") != std::string::npos) {
            const std::string configText = extractJsonObjectAfter(html, "var config");
            if (!configText.empty()) {
                try {
                    // The page's object literal has a trailing comma, so pull
                    // the three fields out rather than requiring strict JSON.
                    auto field = [&configText](const char* name) {
                        const std::regex re(std::string("\"") + name +
                                            "\"\\s*:\\s*\"([^\"]*)\"");
                        std::smatch match;
                        if (std::regex_search(configText, match, re)) return match[1].str();
                        return std::string();
                    };
                    const std::string token = field("url");
                    const std::string time = field("time");
                    const std::string key = field("key");
                    if (!token.empty() && !key.empty()) {
                        addLog("发现 dm 解析配置，请求 api.php");
                        const std::string body = "url=" + urlEncode(token) +
                                                 "&time=" + urlEncode(time) +
                                                 "&key=" + urlEncode(key);
                        HttpRequest request;
                        request.method = "POST";
                        request.url = resolveUrl(url, "api.php");
                        request.body = body;
                        request.bodyType = "form";
                        request.headers = headersFor(url);
                        request.timeoutMs = 12000;
                        request.connectTimeoutMs = 6000;
                        request.useCookies = true;
                        const HttpResponse response = HttpClient::instance().send(request);
                        if (response.error.empty() && response.status >= 200 &&
                            response.status < 300) {
                            json parsed;
                            try {
                                parsed = json::parse(response.text);
                            } catch (const std::exception&) {
                                parsed = json();
                            }
                            std::string code;
                            if (parsed.is_object() && parsed.contains("code")) {
                                if (parsed["code"].is_number_integer()) {
                                    code = std::to_string(parsed["code"].get<int>());
                                } else if (parsed["code"].is_string()) {
                                    code = parsed["code"].get<std::string>();
                                }
                            }
                            std::string media = jsonStringValue(parsed, "url");
                            if (code == "200" && !media.empty()) {
                                const std::string decrypted = aes128CbcDecrypt(
                                    media, "70397342764c32674a6b523574576358",
                                    "685a336b4d3766443871523177456156");
                                if (!decrypted.empty()) media = decrypted;
                                addLog("dm api.php 返回地址: " + media);
                                if (MediaResolver::isDirectMediaUrl(media)) {
                                    setMedia(media, url, "dm api.php");
                                    return true;
                                }
                                if (follow(cleanUrlCandidate(media, url), url, depth)) return true;
                            } else {
                                addLog("dm api.php 未返回成功状态");
                            }
                        }
                    }
                } catch (const std::exception&) {
                    addLog("dm 配置 JSON 解析失败");
                }
            }
        }

        auto jsVar = [&html](const std::string& name) -> std::string {
            const std::regex re("(?:const|var|let)\\s+" + name +
                                R"re(\s*=\s*["']([^"']*)["'])re");
            std::smatch match;
            if (std::regex_search(html, match, re)) return match[1].str();
            return "";
        };

        // data.m3u8.in player: api.php?url=...&sign=...
        if (html.find("api.php") != std::string::npos) {
            const std::string tokenUrl = jsVar("Url");
            const std::string sign = jsVar("Sign");
            if (!tokenUrl.empty() && !sign.empty()) {
                const std::string endpoint = resolveUrl(url, "api.php") + "?url=" +
                                             urlEncode(tokenUrl) + "&sign=" + urlEncode(sign);
                addLog("发现 api.php 播放解析参数");
                HttpResponse response;
                if (!fetch(endpoint, url, response, 9000)) return false;
                json parsed;
                try {
                    parsed = json::parse(response.text);
                } catch (const std::exception&) {
                    error_ = "api.php 返回了非 JSON 内容";
                    return false;
                }
                const std::string media = jsonStringValue(parsed, "url");
                if (media.empty()) {
                    error_ = "api.php 没有返回播放地址";
                    addLog(error_);
                    return false;
                }
                addLog("api.php 返回地址: " + media);
                if (MediaResolver::isDirectMediaUrl(media)) {
                    setMedia(media, url, "api.php");
                    return true;
                }
                return follow(cleanUrlCandidate(media, url), url, depth);
            }
        }

        // vxdev player: token is AES-128-CBC encrypted, then posted with vid/t.
        if (html.find("vxdev.php") != std::string::npos) {
            const std::string vid = jsVar("vid");
            const std::string t = jsVar("t");
            const std::string token = jsVar("token");
            const std::string act = jsVar("act");
            const std::string play = jsVar("play");
            if (!vid.empty() && !token.empty()) {
                const std::string decrypted = aes128CbcDecrypt(
                    token, "265f4d5026477a465375384d5f6a6b70", "347763794967682b23674b4476285243");
                if (decrypted.empty()) {
                    addLog("vxdev token 解密失败");
                    return false;
                }
                addLog("发现 vxdev 播放令牌，提交 vxdev.php");
                std::string body = "vid=" + urlEncode(vid);
                if (!t.empty()) body += "&t=" + urlEncode(t);
                body += "&token=" + urlEncode(decrypted);
                body += "&act=" + urlEncode(act.empty() ? "0" : act);
                body += "&play=" + urlEncode(play.empty() ? "1" : play);
                HttpRequest request;
                request.method = "POST";
                request.url = resolveUrl(url, "vxdev.php");
                request.body = body;
                request.bodyType = "form";
                request.headers = headersFor(url);
                request.timeoutMs = 12000;
                request.connectTimeoutMs = 6000;
                request.useCookies = true;
                addLog("请求解析接口: " + urlHost(request.url) + urlPath(request.url));
                const HttpResponse response = HttpClient::instance().send(request);
                if (!response.error.empty()) {
                    error_ = "vxdev.php 请求失败：" + response.errorSummary();
                    return false;
                }
                if (response.status < 200 || response.status >= 300) {
                    error_ = "vxdev.php 返回 HTTP " + std::to_string(response.status);
                    return false;
                }
                json parsed;
                try {
                    parsed = json::parse(response.text);
                } catch (const std::exception&) {
                    error_ = "vxdev.php 返回了非 JSON 内容";
                    return false;
                }
                const std::string media = jsonStringValue(parsed, "url");
                if (media.empty()) {
                    error_ = "vxdev.php 没有返回播放地址";
                    addLog(error_);
                    return false;
                }
                addLog("vxdev.php 返回地址: " + media);
                if (MediaResolver::isDirectMediaUrl(media)) {
                    setMedia(media, url, "vxdev.php");
                    return true;
                }
                return follow(cleanUrlCandidate(media, url), url, depth);
            }
        }
        return false;
    }

    bool tryHhPlayer(const std::string& html, const std::string& pageUrl,
                     const std::string& finalUrl, int depth) {
        if (html.find("__HHJX_BOOTSTRAP__") == std::string::npos) return false;
        const std::string bootstrapText = extractJsonObjectAfter(html, "__HHJX_BOOTSTRAP__");
        if (bootstrapText.empty()) return false;
        json bootstrap;
        try {
            bootstrap = json::parse(bootstrapText);
        } catch (const std::exception&) {
            addLog("发现 hhplayer 配置但 JSON 解析失败");
            return false;
        }
        const std::string token = jsonStringValue(bootstrap, "url");
        const std::string key = jsonStringValue(bootstrap, "key");
        if (token.empty() || key.empty()) return false;
        json body = json::object();
        body["url"] = token;
        if (bootstrap.contains("t")) body["t"] = bootstrap["t"];
        body["key"] = key;
        if (bootstrap.contains("act")) body["act"] = bootstrap["act"];
        addLog("发现 hhplayer 播放配置，请求 /api/parse");

        const std::string endpoint = resolveUrl(finalUrl.empty() ? pageUrl : finalUrl, "/api/parse");
        const std::string origin = originOf(finalUrl.empty() ? pageUrl : finalUrl);
        const std::map<std::string, std::string> extra = {
            {"content-type", "application/json"},
            {"origin", origin},
        };
        HttpResponse response;
        if (!postJson(endpoint, body.dump(), extra, pageUrl, response)) return false;
        json parsed;
        try {
            parsed = json::parse(response.text);
        } catch (const std::exception&) {
            error_ = "hhplayer 解析接口返回了非 JSON 内容";
            addLog(error_);
            return false;
        }
        const std::string media = jsonStringValue(parsed, "url");
        if (media.empty()) {
            const std::string message = jsonStringValue(parsed, "msg");
            error_ = "hhplayer 解析失败" + (message.empty() ? "" : "：" + message);
            addLog(error_);
            return false;
        }
        addLog("hhplayer 返回地址: " + media);
        if (MediaResolver::isDirectMediaUrl(media)) {
            setMedia(media, pageUrl, "hhplayer");
            return true;
        }
        return follow(cleanUrlCandidate(media, pageUrl), pageUrl, depth);
    }

    bool tryXzh(const std::string& html, const std::string& pageUrl, int depth) {
        if (html.find("__BOOT_RAW") == std::string::npos ||
            (html.find("atob(") == std::string::npos &&
             html.find("issue-web-playback") == std::string::npos)) {
            return false;
        }
        const std::string bootRaw = extractJsStringAssignment(html, "__BOOT_RAW");
        if (bootRaw.empty()) return false;
        // /play/<episodeId>
        const size_t playPos = bootRaw.find("/play/");
        if (playPos == std::string::npos) return false;
        size_t numberStart = playPos + 6;
        size_t numberEnd = numberStart;
        while (numberEnd < bootRaw.size() && std::isdigit(static_cast<unsigned char>(bootRaw[numberEnd]))) {
            ++numberEnd;
        }
        if (numberEnd == numberStart) return false;
        const int episodeId = parseInt(bootRaw.substr(numberStart, numberEnd - numberStart), 0);
        if (episodeId <= 0) return false;
        addLog("发现 xzh 票据配置（episode_id=" + std::to_string(episodeId) + "）");

        // Collect API origins. The page's own __zeEpOrigins list and embedded
        // Supabase config both name them; the CDN-safe hosts are tried first
        // because the primary API host is blocked on some networks.
        std::vector<std::string> origins;
        auto addOrigin = [&origins](std::string origin) {
            origin = trim(origin);
            while (!origin.empty() && origin.back() == '/') origin.pop_back();
            if (origin.empty() || !startsWith(lowerAscii(origin), "http")) return;
            if (std::find(origins.begin(), origins.end(), origin) == origins.end()) {
                origins.push_back(origin);
            }
        };
        addOrigin("https://supa.xifanacg.com");
        addOrigin("https://api2.xifandm.net");
        // __d("base64") = decodeURIComponent(escape(atob(...))).
        {
            const std::regex originRe(R"re(__d\("([A-Za-z0-9+/=]+)"\))re");
            for (std::sregex_iterator it(html.begin(), html.end(), originRe), end; it != end; ++it) {
                const std::string decoded = base64Decode((*it)[1].str());
                if (startsWith(lowerAscii(decoded), "http")) addOrigin(originOf(decoded));
            }
        }
        // atob('base64') JSON config {"u":"https://api.../functions/v1/...","k":"..."}
        std::string apiKey;
        {
            const std::regex atobRe(R"re(atob\('([A-Za-z0-9+/=]+)'\))re");
            for (std::sregex_iterator it(html.begin(), html.end(), atobRe), end; it != end; ++it) {
                const std::string decoded = base64Decode((*it)[1].str());
                try {
                    const json cfg = json::parse(decoded);
                    const std::string api = jsonStringValue(cfg, "u");
                    if (!api.empty()) addOrigin(originOf(api));
                    if (apiKey.empty()) apiKey = jsonStringValue(cfg, "k");
                } catch (const std::exception&) {
                }
            }
        }
        addOrigin("https://api.xifanacg.com");
        if (apiKey.empty()) {
            // Public anon key used by the page's player bootstrap.
            apiKey = "sb_publishable_OBIVAWACIX6lPXrO98_z24_HcsmalkA";
        }

        const std::string body = json::object({{"action", "fallback"}, {"episode_id", episodeId}}).dump();
        std::string lastError;
        for (const std::string& origin : origins) {
            const std::string endpoint = origin + "/functions/v1/issue-web-playback";
            HttpResponse response;
            const std::map<std::string, std::string> extra = {
                {"content-type", "application/json"},
                {"apikey", apiKey},
                {"authorization", "Bearer " + apiKey},
                {"x-client-info", "supabase-ssr/0.10.3 createBrowserClient"},
                {"origin", "https://xzhacg.com"},
            };
            // Keep the per-origin timeout short: the first host can black-hole
            // on some networks and the next one answers in a second.
            if (!postJson(endpoint, body, extra, pageUrl, response, 7000)) {
                lastError = error_;
                continue;
            }
            json parsed;
            try {
                parsed = json::parse(response.text);
            } catch (const std::exception&) {
                lastError = "票据接口返回了非 JSON 内容";
                continue;
            }
            const std::string media = jsonStringValue(parsed, "url");
            if (media.empty() || (parsed.contains("ok") && parsed["ok"].is_boolean() &&
                                  !parsed["ok"].get<bool>())) {
                lastError = "票据接口没有返回播放地址";
                continue;
            }
            addLog("票据接口返回地址: " + media);
            if (MediaResolver::isDirectMediaUrl(media)) {
                setMedia(media, pageUrl, "xzh 票据");
                return true;
            }
            if (depth < 4 && follow(cleanUrlCandidate(media, pageUrl), pageUrl, depth)) return true;
            lastError = error_;
        }
        if (!lastError.empty()) {
            error_ = lastError;
            addLog("xzh 解析失败: " + lastError);
        }
        return false;
    }

    static std::string htmlAttr(const std::string& tag, const char* name) {
        const std::string pattern = std::string("\\b") + name +
                                    R"re(\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s>]+)))re";
        try {
            const std::regex re(pattern, std::regex::icase);
            std::smatch match;
            if (std::regex_search(tag, match, re)) {
                for (int i = 1; i <= 3; ++i) {
                    if (match[i].matched) return decodeHtmlEntities(decodeJsEscapes(match[i].str()));
                }
            }
        } catch (const std::exception&) {
        }
        return "";
    }

    bool tryMediaTags(const std::string& html, const std::string& url, int depth) {
        const std::regex tagRe(R"(<(video|source|meta)\b[^>]*>)", std::regex::icase);
        std::string best;
        int bestScore = -1;
        std::string bestHow;
        for (std::sregex_iterator it(html.begin(), html.end(), tagRe), end; it != end; ++it) {
            const std::string tag = (*it)[0].str();
            const std::string name = lowerAscii((*it)[1].str());
            std::string value;
            std::string how;
            if (name == "meta") {
                const std::string property = lowerAscii(htmlAttr(tag, "property") + htmlAttr(tag, "name"));
                if (property.find("og:video") == std::string::npos &&
                    property.find("twitter:player:stream") == std::string::npos) {
                    continue;
                }
                value = htmlAttr(tag, "content");
                how = "meta " + property;
            } else {
                value = htmlAttr(tag, "src");
                if (value.empty()) value = htmlAttr(tag, "data-src");
                how = "<" + name + ">";
            }
            const std::string cleaned = cleanUrlCandidate(value, url);
            if (cleaned.empty()) continue;
            const int score = mediaScore(cleaned, tag);
            if (score > bestScore) {
                bestScore = score;
                best = cleaned;
                bestHow = how;
            }
        }
        if (best.empty()) return false;
        addLog("发现视频标签地址（" + bestHow + "）: " + best);
        return handleResolvedPlayable(best, url, bestHow, depth);
    }

    bool tryGenericMediaUrl(const std::string& original, const std::string& url, int depth) {
        // Unescape the common JS/HTML spellings before looking for URLs.
        std::string text = original;
        for (const auto& pair : std::vector<std::pair<std::string, std::string>>{
                 {"\\/", "/"}, {"\\u0026", "&"}, {"\\u002F", "/"}, {"\\u003F", "?"},
                 {"\\u003D", "="}, {"\\u003A", ":"}, {"&amp;", "&"}}) {
            size_t pos = 0;
            while ((pos = text.find(pair.first, pos)) != std::string::npos) {
                text.replace(pos, pair.first.size(), pair.second);
                pos += pair.second.size();
            }
        }
        const std::regex absoluteRe(
            R"re(((?:https?:)?//[^\s"'<>\\]+?\.(?:m3u8|mp4|flv|webm|mpd|m4v)(?![A-Za-z0-9._-])(?:\?[^\s"'<>\\]*)?))re",
            std::regex::icase);
        const std::regex relativeRe(
            R"re(["']((?:\.{0,2}/|/)[^"']+?\.(?:m3u8|mp4|flv|webm|mpd|m4v)(?![A-Za-z0-9._-])(?:\?[^"']*)?)["'])re",
            std::regex::icase);

        std::string best;
        int bestScore = 0;
        std::string bestHow = "页面媒体地址";
        auto consider = [&](const std::string& raw, size_t position, const std::string& how) {
            std::string candidate = cleanUrlCandidate(raw, url);
            if (candidate.empty()) return;
            const size_t from = position > 100 ? position - 100 : 0;
            const std::string context = original.substr(from, 220);
            const int score = mediaScore(candidate, context);
            if (score > bestScore) {
                bestScore = score;
                best = candidate;
                bestHow = how;
            }
        };
        for (std::sregex_iterator it(text.begin(), text.end(), absoluteRe), end; it != end; ++it) {
            consider((*it)[1].str(), static_cast<size_t>((*it).position()), "页面媒体直链");
        }
        for (std::sregex_iterator it(text.begin(), text.end(), relativeRe), end; it != end; ++it) {
            const std::string relative = (*it)[1].str();
            consider(resolveUrl(url, relative), static_cast<size_t>((*it).position()), "相对媒体地址");
        }
        if (best.empty()) return false;
        addLog("发现媒体地址（" + bestHow + "）: " + best);
        return handleResolvedPlayable(best, url, bestHow, depth);
    }

    bool tryIframe(const std::string& html, const std::string& url, int depth) {
        const std::regex iframeRe(R"(<iframe\b[^>]*>)", std::regex::icase);
        std::vector<std::string> candidates;
        for (std::sregex_iterator it(html.begin(), html.end(), iframeRe), end; it != end; ++it) {
            const std::string tag = (*it)[0].str();
            std::string src = htmlAttr(tag, "src");
            if (src.empty()) src = htmlAttr(tag, "data-src");
            const std::string cleaned = cleanUrlCandidate(src, url);
            if (cleaned.empty()) continue;
            if (std::find(candidates.begin(), candidates.end(), cleaned) == candidates.end()) {
                candidates.push_back(cleaned);
            }
        }
        if (candidates.empty()) return false;
        // Prefer a frame whose URL names a player over an advert frame.
        auto score = [](const std::string& candidate) {
            const std::string lower = lowerAscii(candidate);
            int value = 0;
            for (const char* key : {"player", "play", "vod", "embed", "hhjx", "parse", "video"}) {
                if (lower.find(key) != std::string::npos) value += 10;
            }
            for (const char* bad : {"ad", "banner", "promo"}) {
                if (lower.find(bad) != std::string::npos) value -= 20;
            }
            return value;
        };
        std::stable_sort(candidates.begin(), candidates.end(),
                         [&score](const std::string& a, const std::string& b) {
                             return score(a) > score(b);
                         });
        for (const std::string& candidate : candidates) {
            addLog("发现播放 iframe: " + candidate);
            if (follow(candidate, url, depth)) return true;
        }
        return false;
    }

    bool tryConfigUrl(const std::string& original, const std::string& url, int depth) {
        const std::regex fieldRe(
            R"re("(url|play_url|video_url|videoUrl|src|source|file|link)"\s*:\s*"((?:\\.|[^"\\])*)")re",
            std::regex::icase);
        std::string best;
        int bestScore = -1;
        std::string text = original;
        const std::string escapedNeedle = "\\/";
        size_t pos = 0;
        while ((pos = text.find(escapedNeedle, pos)) != std::string::npos) {
            text.replace(pos, escapedNeedle.size(), "/");
            pos += 1;
        }
        for (std::sregex_iterator it(text.begin(), text.end(), fieldRe), end; it != end; ++it) {
            const std::string key = lowerAscii((*it)[1].str());
            std::string value = (*it)[2].str();
            value = decodeJsEscapes(value);
            const std::string cleaned = cleanUrlCandidate(value, url);
            if (cleaned.empty() || cleaned == url) continue;
            if (MediaResolver::isDirectMediaUrl(cleaned)) {
                const int score = mediaScore(cleaned, original.substr(
                    (*it).position() > 80 ? static_cast<size_t>((*it).position()) - 80 : 0, 200));
                if (score > bestScore) {
                    bestScore = score;
                    best = cleaned;
                }
            } else if (best.empty()) {
                const std::string lower = lowerAscii(cleaned);
                // Only follow config URLs that look like another player/API page.
                if (lower.find("play") != std::string::npos ||
                    lower.find("video") != std::string::npos ||
                    lower.find("vod") != std::string::npos ||
                    lower.find("embed") != std::string::npos ||
                    lower.find("api") != std::string::npos) {
                    best = cleaned;
                    bestScore = 0;
                    (void)key;
                }
            }
        }
        if (best.empty()) return false;
        if (MediaResolver::isDirectMediaUrl(best)) {
            addLog("发现配置中的媒体地址: " + best);
            return handleResolvedPlayable(best, url, "配置字段", depth);
        }
        addLog("发现配置中的播放页: " + best);
        return follow(best, url, depth);
    }
};

}  // namespace

bool MediaResolver::isDirectMediaUrl(const std::string& url) {
    if (url.empty()) return false;
    std::string path = lowerAscii(url);
    const size_t scheme = path.find("://");
    if (scheme != std::string::npos) {
        const size_t slash = path.find('/', scheme + 3);
        if (slash == std::string::npos) return false;
        path = path.substr(slash);
    }
    const size_t cut = path.find_first_of("?#");
    if (cut != std::string::npos) path.resize(cut);
    while (!path.empty() && path.back() == '/') path.pop_back();
    for (const char* suffix : {".m3u8", ".mp4", ".m4v", ".flv", ".webm", ".mpd", ".mov"}) {
        const std::string s(suffix);
        if (path.size() >= s.size() && path.compare(path.size() - s.size(), s.size(), s) == 0) {
            return true;
        }
    }
    // Some CDNs (Douyin / BytePlus VOD) hide the file extension behind a
    // path slash and identify the stream in the path or query string instead.
    const std::string full = lowerAscii(url);
    if (full.find("mime_type=video") != std::string::npos ||
        full.find("mime_type=audio") != std::string::npos) {
        return true;
    }
    if (path.find("/video/tos/") != std::string::npos ||
        path.find("/obj/tos-") != std::string::npos) {
        return true;
    }
    // BytePlus / Douyin video CDN hosts serve raw video at extension-less
    // paths. Image-only CDNs (byteimg, pstatp, douyinpic) are deliberately
    // not listed: a cover URL must never be handed to the player.
    const std::string host = urlHost(full);
    for (const char* suffix : {"bytepluscdn.com", "douyinvod.com"}) {
        const std::string s(suffix);
        if (host == s || (host.size() > s.size() &&
                          host.compare(host.size() - s.size(), s.size(), s) == 0 &&
                          host[host.size() - s.size() - 1] == '.')) {
            return true;
        }
    }
    return false;
}

MediaResolveResult MediaResolver::resolve(const std::string& pageUrl,
                                          const std::map<std::string, std::string>& headers,
                                          const MediaResolveProgress& progress) {
    if (isDirectMediaUrl(pageUrl)) {
        MediaResolveResult direct;
        direct.ok = true;
        direct.url = pageUrl;
        direct.referer = originOf(pageUrl);
        direct.log.push_back("播放地址已是媒体直链: " + pageUrl);
        if (progress) progress(direct.log.back());
        return direct;
    }
    try {
        Resolver resolver(headers, progress);
        return resolver.run(pageUrl);
    } catch (const std::exception& error) {
        Logger::instance().error("resolver", std::string("exception: ") + error.what());
        MediaResolveResult failed;
        failed.error = std::string("解析播放地址时出错: ") + error.what();
        return failed;
    } catch (...) {
        MediaResolveResult failed;
        failed.error = "解析播放地址时出现未知错误";
        return failed;
    }
}

}  // namespace animes5
