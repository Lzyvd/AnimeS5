// AnimeS5 - small shared helpers: strings, time, hashing, thread pool.
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "logger.hpp"

namespace animes5 {

/// Updates the crash-report breadcrumb ("animes5: ...") so a console crash
/// shows which screen or action was active. No-op off the console.
void markStage(const char* stage);

// ---------------------------------------------------------------- strings ---

std::string trim(const std::string& value);
std::string trimLeft(const std::string& value);
std::string trimRight(const std::string& value);
std::string toLower(const std::string& value);
std::string toUpper(const std::string& value);
bool startsWith(const std::string& value, const std::string& prefix);
bool endsWith(const std::string& value, const std::string& suffix);
bool contains(const std::string& haystack, const std::string& needle);
bool containsIgnoreCase(const std::string& haystack, const std::string& needle);
/// Case-insensitive equality, for comparing tags and setting values.
bool equalsIgnoreCase(const std::string& a, const std::string& b);

std::vector<std::string> split(const std::string& value, char delimiter);
std::vector<std::string> splitAny(const std::string& value, const std::string& delimiters);
std::string join(const std::vector<std::string>& parts, const std::string& separator);
/// Collapses every run of whitespace into a single space and trims the ends.
/// Kazumi applies this to episode names so "第 1 集" and "第1集" compare equal.
std::string collapseWhitespace(const std::string& value);
/// Removes every whitespace character, for the same reason.
std::string removeWhitespace(const std::string& value);
std::string replaceAll(const std::string& value, const std::string& from,
                       const std::string& to);

/// Extracts the first capture group of `pattern`, or "" when it does not match.
/// An invalid pattern returns "" instead of throwing.
std::string regexCapture(const std::string& value, const std::string& pattern);
/// Every capture group of every match, flattened.
std::vector<std::string> regexCaptureAll(const std::string& value, const std::string& pattern);
bool regexMatches(const std::string& value, const std::string& pattern);

/// Strips every HTML tag and decodes the entities, for text extracted from a
/// page. Used for titles and episode names that arrive wrapped in markup.
std::string stripHtml(const std::string& value);
/// Decodes the named and numeric entities an anime site is likely to emit.
std::string decodeHtmlEntities(const std::string& value);

/// Number of Unicode code points, so truncation counts characters and not bytes.
size_t utf8Length(const std::string& value);
/// Truncates to `maxCodePoints` code points, appending an ellipsis when cut.
std::string utf8Truncate(const std::string& value, size_t maxCodePoints);

/// Parses an integer, returning `fallback` for anything that is not one.
int parseInt(const std::string& value, int fallback = 0);
double parseDouble(const std::string& value, double fallback = 0.0);
std::string formatDouble(double value, int decimals = 1);

/// Stable 64-bit FNV-1a hash, used for cache file names.
std::string hashHex(const std::string& value);
/// Hex-encoded SHA-256 via OpenSSL, for checksums.
std::string sha256Hex(const std::string& value);

// ------------------------------------------------------------------- time ---

/// "2026-12-13" for a millisecond timestamp.
std::string formatDate(long long milliseconds);
/// "2026-12-13 23:05:41".
std::string formatDateTime(long long milliseconds);
/// Parses "2026-12-13" or "2026-12-13T23:05:41" to milliseconds; 0 on failure.
long long parseDate(const std::string& value);
/// "2026Q4" for a timestamp, the shape Bangumi's season filter uses.
std::string seasonOf(long long milliseconds);
/// Start and end dates of a "2026Q4" season, inclusive-exclusive.
bool seasonRange(const std::string& season, std::string& start, std::string& end);

// ------------------------------------------------------------ thread pool ---

/// A fixed worker pool for network and parsing work. Keeping the UI thread
/// free is what makes a console app feel responsive: every HTTP request and
/// every XPath parse runs here.
class ThreadPool {
public:
    static ThreadPool& instance();

    /// Starts (or grows) the pool. Calling it again with a larger count adds
    /// workers; a smaller count is ignored.
    void start(size_t workers);
    void stop();

    /// Runs `task` on a worker and returns a future for its result.
    std::future<void> post(std::function<void()> task);

    template <typename T>
    std::future<T> postWithResult(std::function<T()> task) {
        auto promise = std::make_shared<std::promise<T>>();
        auto future = promise->get_future();
        enqueue([promise, task]() {
            try {
                promise->set_value(task());
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        });
        return future;
    }

    /// Runs `work` on a worker and then `onDone` with its result, on the same
    /// worker. std::future has no continuation, so the chain is explicit.
    template <typename T>
    void postThen(std::function<T()> work, std::function<void(T)> onDone) {
        enqueue([work = std::move(work), onDone = std::move(onDone)]() {
            try {
                onDone(work());
            } catch (const std::exception& error) {
                Logger::instance().error("pool", std::string("task threw: ") + error.what());
            } catch (...) {
                Logger::instance().error("pool", "task threw an unknown exception");
            }
        });
    }

    size_t workerCount() const;
    size_t pendingCount() const;

private:
    ThreadPool();
    ~ThreadPool();
    void enqueue(std::function<void()> task);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Runs `task` on the pool and delivers the outcome to `onDone` on the
/// caller's thread the next time `drain()` runs. The UI uses this to apply
/// results without locking.
class TaskQueue {
public:
    TaskQueue() = default;

    void post(std::function<void()> work, std::function<void()> onDone);
    /// Runs every completion callback queued so far. Call from the UI thread.
    void drain();
    size_t pending() const;

private:
    mutable std::mutex mutex_;
    std::vector<std::function<void()>> completions_;
};

}  // namespace animes5
