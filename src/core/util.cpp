// AnimeS5 - shared helpers implementation.
#include "util.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <regex>
#include <sstream>

#include <openssl/sha.h>

#include "logger.hpp"

#ifdef PS5
// The native title's crash report breadcrumb; absent in host builds.
extern "C" void wiliwili_mark(const char* stage) __attribute__((weak));
#endif

namespace animes5 {

void markStage(const char* stage) {
#ifdef PS5
    if (wiliwili_mark != nullptr) wiliwili_mark(stage);
#else
    (void)stage;
#endif
}

// ---------------------------------------------------------------- strings ---

std::string trimLeft(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n\f\v");
    return first == std::string::npos ? "" : value.substr(first);
}

std::string trimRight(const std::string& value) {
    const auto last = value.find_last_not_of(" \t\r\n\f\v");
    return last == std::string::npos ? "" : value.substr(0, last + 1);
}

std::string trim(const std::string& value) { return trimRight(trimLeft(value)); }

std::string toLower(const std::string& value) {
    std::string out = value;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return out;
}

std::string toUpper(const std::string& value) {
    std::string out = value;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return std::toupper(c); });
    return out;
}

bool startsWith(const std::string& value, const std::string& prefix) {
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

bool containsIgnoreCase(const std::string& haystack, const std::string& needle) {
    return toLower(haystack).find(toLower(needle)) != std::string::npos;
}

bool equalsIgnoreCase(const std::string& a, const std::string& b) {
    return a.size() == b.size() && toLower(a) == toLower(b);
}

std::vector<std::string> split(const std::string& value, char delimiter) {
    std::vector<std::string> parts;
    std::string current;
    std::istringstream stream(value);
    while (std::getline(stream, current, delimiter)) parts.push_back(current);
    // getline drops a trailing empty field; put it back when the input ended
    // with the delimiter, so "a," splits into {"a", ""}.
    if (!value.empty() && value.back() == delimiter) parts.emplace_back();
    return parts;
}

std::vector<std::string> splitAny(const std::string& value, const std::string& delimiters) {
    std::vector<std::string> parts;
    std::string current;
    for (char c : value) {
        if (delimiters.find(c) != std::string::npos) {
            parts.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }
    parts.push_back(current);
    return parts;
}

std::string join(const std::vector<std::string>& parts, const std::string& separator) {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += separator;
        out += parts[i];
    }
    return out;
}

std::string collapseWhitespace(const std::string& value) {
    std::string out;
    bool inSpace = false;
    for (char c : value) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            inSpace = true;
        } else {
            if (inSpace && !out.empty()) out += ' ';
            inSpace = false;
            out += c;
        }
    }
    return out;
}

std::string removeWhitespace(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
        if (!std::isspace(static_cast<unsigned char>(c))) out += c;
    }
    return out;
}

std::string replaceAll(const std::string& value, const std::string& from,
                       const std::string& to) {
    if (from.empty()) return value;
    std::string out;
    out.reserve(value.size());
    size_t position = 0;
    while (true) {
        const size_t found = value.find(from, position);
        if (found == std::string::npos) {
            out.append(value, position, std::string::npos);
            break;
        }
        out.append(value, position, found - position);
        out += to;
        position = found + from.size();
    }
    return out;
}

namespace {

/// Compiles a pattern, returning false when it is not valid ECMAScript. Every
/// regex entry point goes through this so a bad rule never throws.
bool compileRegex(const std::string& pattern, std::regex& out) {
    try {
        out = std::regex(pattern, std::regex::ECMAScript | std::regex::icase);
        return true;
    } catch (const std::regex_error&) {
        return false;
    }
}

}  // namespace

std::string regexCapture(const std::string& value, const std::string& pattern) {
    std::regex expression;
    if (!compileRegex(pattern, expression)) return "";
    std::smatch match;
    if (!std::regex_search(value, match, expression)) return "";
    // Group 1 when the pattern has one, otherwise the whole match: a rule that
    // writes "第(\d+)集" and one that writes "第\d+集" both do what the author
    // expects.
    return match.size() > 1 ? match[1].str() : match[0].str();
}

std::vector<std::string> regexCaptureAll(const std::string& value, const std::string& pattern) {
    std::vector<std::string> results;
    std::regex expression;
    if (!compileRegex(pattern, expression)) return results;
    auto begin = std::sregex_iterator(value.begin(), value.end(), expression);
    const auto end = std::sregex_iterator();
    for (auto it = begin; it != end; ++it) {
        results.push_back(it->size() > 1 ? (*it)[1].str() : (*it)[0].str());
    }
    return results;
}

bool regexMatches(const std::string& value, const std::string& pattern) {
    std::regex expression;
    if (!compileRegex(pattern, expression)) return false;
    return std::regex_search(value, expression);
}

std::string decodeHtmlEntities(const std::string& value) {
    static const std::map<std::string, std::string> named = {
        {"amp", "&"},   {"lt", "<"},    {"gt", ">"},     {"quot", "\""},
        {"apos", "'"},  {"nbsp", " "},  {"copy", "©"},   {"reg", "®"},
        {"hellip", "…"}, {"mdash", "—"}, {"ndash", "–"}, {"laquo", "«"},
        {"raquo", "»"}, {"ldquo", "\""}, {"rdquo", "\""}, {"lsquo", "'"},
        {"rsquo", "'"}, {"middot", "·"},
    };

    std::string out;
    out.reserve(value.size());
    size_t i = 0;
    while (i < value.size()) {
        if (value[i] != '&') {
            out += value[i++];
            continue;
        }
        const size_t semicolon = value.find(';', i + 1);
        // An entity longer than 10 characters is not one; treat '&' as text.
        if (semicolon == std::string::npos || semicolon - i > 10) {
            out += value[i++];
            continue;
        }
        const std::string body = value.substr(i + 1, semicolon - i - 1);
        if (!body.empty() && body[0] == '#') {
            // Numeric entity, decimal or hexadecimal.
            long code = 0;
            try {
                code = body.size() > 1 && (body[1] == 'x' || body[1] == 'X')
                           ? std::stol(body.substr(2), nullptr, 16)
                           : std::stol(body.substr(1), nullptr, 10);
            } catch (const std::exception&) {
                out += value[i++];
                continue;
            }
            if (code <= 0 || code > 0x10FFFF) {
                out += value[i++];
                continue;
            }
            // Encode the code point as UTF-8.
            if (code < 0x80) {
                out += static_cast<char>(code);
            } else if (code < 0x800) {
                out += static_cast<char>(0xC0 | (code >> 6));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else if (code < 0x10000) {
                out += static_cast<char>(0xE0 | (code >> 12));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else {
                out += static_cast<char>(0xF0 | (code >> 18));
                out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            }
            i = semicolon + 1;
            continue;
        }

        const auto it = named.find(toLower(body));
        if (it != named.end()) {
            out += it->second;
            i = semicolon + 1;
        } else {
            out += value[i++];
        }
    }
    return out;
}

std::string stripHtml(const std::string& value) {
    // Tags that end a line: only these contribute a space, so an inline tag
    // like <b> does not split "标题<b>副</b>" into two words.
    static const char* kBlockTags[] = {"p",  "div", "br",  "li",  "tr",  "td",  "th",
                                       "h1", "h2",  "h3",  "h4",  "h5",  "h6",  "ul",
                                       "ol", "table", "section", "article", "header",
                                       "footer", "nav", "aside", "blockquote", "pre"};

    auto isBlockTag = [](const std::string& name) {
        for (const char* block : kBlockTags) {
            if (name == block) return true;
        }
        return false;
    };

    std::string out;
    out.reserve(value.size());
    size_t i = 0;
    while (i < value.size()) {
        if (value[i] != '<') {
            out += value[i++];
            continue;
        }

        const size_t close = value.find('>', i);
        if (close == std::string::npos) {
            // An unterminated tag is text, not markup.
            out += value[i++];
            continue;
        }
        const std::string inner = value.substr(i + 1, close - i - 1);
        const std::string lowered = toLower(trim(inner));
        // The tag name, without a leading slash or a trailing attribute list.
        std::string name = lowered;
        if (!name.empty() && name[0] == '/') name = name.substr(1);
        const size_t space = name.find_first_of(" \t\r\n/");
        if (space != std::string::npos) name = name.substr(0, space);

        if (name == "script" || name == "style") {
            // Skip the element's contents entirely: a title inside a script
            // block is never the visible title.
            const std::string closing = "</" + name;
            const size_t end = toLower(value).find(closing, close);
            i = end == std::string::npos ? value.size() : value.find('>', end) + 1;
            continue;
        }

        if (isBlockTag(name)) out += ' ';
        i = close + 1;
    }
    return collapseWhitespace(decodeHtmlEntities(out));
}

size_t utf8Length(const std::string& value) {
    size_t count = 0;
    for (unsigned char c : value) {
        // Every byte that is not a continuation byte starts a new code point.
        if ((c & 0xC0) != 0x80) ++count;
    }
    return count;
}

std::string utf8Truncate(const std::string& value, size_t maxCodePoints) {
    if (utf8Length(value) <= maxCodePoints) return value;
    size_t count = 0;
    for (size_t i = 0; i < value.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if ((c & 0xC0) != 0x80) {
            if (count == maxCodePoints) return value.substr(0, i) + "…";
            ++count;
        }
    }
    return value;
}

int parseInt(const std::string& value, int fallback) {
    const std::string trimmed = trim(value);
    if (trimmed.empty()) return fallback;
    try {
        size_t consumed = 0;
        const int result = std::stoi(trimmed, &consumed);
        // Reject "12abc": a number with trailing junk is not a number.
        return consumed == trimmed.size() ? result : fallback;
    } catch (const std::exception&) {
        return fallback;
    }
}

double parseDouble(const std::string& value, double fallback) {
    const std::string trimmed = trim(value);
    if (trimmed.empty()) return fallback;
    try {
        size_t consumed = 0;
        const double result = std::stod(trimmed, &consumed);
        return consumed == trimmed.size() ? result : fallback;
    } catch (const std::exception&) {
        return fallback;
    }
}

std::string formatDouble(double value, int decimals) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, value);
    std::string out = buffer;
    // Drop a trailing ".0" so 8.0 prints as "8", the way Kazumi's tokens do.
    if (decimals > 0 && out.find('.') != std::string::npos) {
        while (!out.empty() && out.back() == '0') out.pop_back();
        if (!out.empty() && out.back() == '.') out.pop_back();
    }
    return out;
}

std::string hashHex(const std::string& value) {
    // FNV-1a 64-bit: cheap, stable across runs, and good enough for a cache key.
    unsigned long long hash = 1469598103934665603ULL;
    for (unsigned char c : value) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    char buffer[24];
    std::snprintf(buffer, sizeof(buffer), "%016llx", hash);
    return buffer;
}

std::string sha256Hex(const std::string& value) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(value.data()), value.size(), digest);
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(SHA256_DIGEST_LENGTH * 2);
    for (unsigned char byte : digest) {
        out += hex[byte >> 4];
        out += hex[byte & 0x0F];
    }
    return out;
}

// ------------------------------------------------------------------- time ---

namespace {

std::tm toLocalTime(long long milliseconds) {
    const std::time_t seconds = static_cast<std::time_t>(milliseconds / 1000);
    std::tm parts{};
    ::localtime_r(&seconds, &parts);
    return parts;
}

}  // namespace

std::string formatDate(long long milliseconds) {
    const std::tm parts = toLocalTime(milliseconds);
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d", parts.tm_year + 1900,
                  parts.tm_mon + 1, parts.tm_mday);
    return buffer;
}

std::string formatDateTime(long long milliseconds) {
    const std::tm parts = toLocalTime(milliseconds);
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d:%02d",
                  parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday, parts.tm_hour,
                  parts.tm_min, parts.tm_sec);
    return buffer;
}

long long parseDate(const std::string& value) {
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    // Accept both "2026-12-13" and the ISO "2026-12-13T23:05:41" form.
    const int matched = std::sscanf(value.c_str(), "%d-%d-%dT%d:%d:%d", &year, &month, &day,
                                    &hour, &minute, &second);
    if (matched < 3) return 0;
    if (month < 1 || month > 12 || day < 1 || day > 31) return 0;

    std::tm parts{};
    parts.tm_year = year - 1900;
    parts.tm_mon = month - 1;
    parts.tm_mday = day;
    parts.tm_hour = matched >= 4 ? hour : 0;
    parts.tm_min = matched >= 5 ? minute : 0;
    parts.tm_sec = matched >= 6 ? second : 0;
    parts.tm_isdst = -1;
    const std::time_t seconds = std::mktime(&parts);
    if (seconds == static_cast<std::time_t>(-1)) return 0;
    return static_cast<long long>(seconds) * 1000;
}

std::string seasonOf(long long milliseconds) {
    const std::tm parts = toLocalTime(milliseconds);
    const int quarter = parts.tm_mon / 3 + 1;
    return std::to_string(parts.tm_year + 1900) + "Q" + std::to_string(quarter);
}

bool seasonRange(const std::string& season, std::string& start, std::string& end) {
    int year = 0, quarter = 0;
    if (std::sscanf(season.c_str(), "%dQ%d", &year, &quarter) != 2) return false;
    if (quarter < 1 || quarter > 4 || year < 1900 || year > 2999) return false;
    const int startMonth = (quarter - 1) * 3 + 1;
    // The end is exclusive, matching Bangumi's "<end" filter.
    const int endMonth = startMonth + 3;
    char buffer[24];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-01", year, startMonth);
    start = buffer;
    if (endMonth > 12) {
        std::snprintf(buffer, sizeof(buffer), "%04d-01-01", year + 1);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%04d-%02d-01", year, endMonth);
    }
    end = buffer;
    return true;
}

// ------------------------------------------------------------ thread pool ---

struct ThreadPool::Impl {
    mutable std::mutex mutex;
    std::condition_variable condition;
    std::queue<std::function<void()>> tasks;
    std::vector<std::thread> workers;
    bool running = false;
};

ThreadPool::ThreadPool() : impl_(new Impl) {}

ThreadPool::~ThreadPool() { stop(); }

ThreadPool& ThreadPool::instance() {
    static ThreadPool pool;
    return pool;
}

void ThreadPool::start(size_t workers) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->running = true;
    while (impl_->workers.size() < workers) {
        impl_->workers.emplace_back([this]() {
            while (true) {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lock(impl_->mutex);
                    impl_->condition.wait(lock, [this]() {
                        return !impl_->running || !impl_->tasks.empty();
                    });
                    if (!impl_->running && impl_->tasks.empty()) return;
                    task = std::move(impl_->tasks.front());
                    impl_->tasks.pop();
                }
                try {
                    task();
                } catch (const std::exception& error) {
                    // A task that throws must not take the worker down with it.
                    Logger::instance().error("pool",
                                             std::string("task threw: ") + error.what());
                } catch (...) {
                    Logger::instance().error("pool", "task threw an unknown exception");
                }
            }
        });
    }
}

void ThreadPool::stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->running) return;
        impl_->running = false;
    }
    impl_->condition.notify_all();
    for (auto& worker : impl_->workers) {
        if (worker.joinable()) worker.join();
    }
    impl_->workers.clear();
}

void ThreadPool::enqueue(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->tasks.push(std::move(task));
    }
    impl_->condition.notify_one();
}

std::future<void> ThreadPool::post(std::function<void()> task) {
    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future();
    enqueue([promise, task]() {
        try {
            task();
            promise->set_value();
        } catch (...) {
            promise->set_exception(std::current_exception());
        }
    });
    return future;
}

size_t ThreadPool::workerCount() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->workers.size();
}

size_t ThreadPool::pendingCount() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->tasks.size();
}

void TaskQueue::post(std::function<void()> work, std::function<void()> onDone) {
    ThreadPool::instance().post([work = std::move(work), onDone = std::move(onDone), this]() {
        try {
            work();
        } catch (const std::exception& error) {
            Logger::instance().error("task", std::string("work threw: ") + error.what());
        } catch (...) {
            Logger::instance().error("task", "work threw an unknown exception");
        }
        std::lock_guard<std::mutex> lock(mutex_);
        completions_.push_back(std::move(onDone));
    });
}

void TaskQueue::drain() {
    std::vector<std::function<void()>> pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending.swap(completions_);
    }
    for (auto& callback : pending) {
        if (callback) callback();
    }
}

size_t TaskQueue::pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return completions_.size();
}

}  // namespace animes5
