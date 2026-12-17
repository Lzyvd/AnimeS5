// AnimeS5 - logging.
//
// One log file under the data directory plus an in-memory ring buffer the
// "logs" page reads. Writes are serialised so concurrent downloads and rule
// searches cannot interleave lines.
#pragma once

#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace animes5 {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

/// A single log line as the logs page shows it.
struct LogEntry {
    LogLevel level = LogLevel::Info;
    std::string tag;
    std::string message;
    long long timestampMs = 0;
};

class Logger {
public:
    static Logger& instance();

    void setLevel(LogLevel level);
    LogLevel level() const;

    /// Opens `path` for appending. An empty path keeps logging in memory only,
    /// which is what a unit test wants.
    void setFile(const std::string& path);
    void flush();

    void log(LogLevel level, const std::string& tag, const std::string& message);
    void debug(const std::string& tag, const std::string& message);
    void info(const std::string& tag, const std::string& message);
    void warn(const std::string& tag, const std::string& message);
    void error(const std::string& tag, const std::string& message);

    /// The most recent entries, newest last.
    std::vector<LogEntry> recent(size_t limit = 500) const;
    void clear();

    /// Text of one entry, for the export and the log page.
    static std::string format(const LogEntry& entry);
    static const char* levelName(LogLevel level);

private:
    Logger();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Milliseconds since the Unix epoch.
long long nowMs();
/// "2026-12-13 23:05:41" in local time.
std::string formatTimestamp(long long milliseconds);

}  // namespace animes5
