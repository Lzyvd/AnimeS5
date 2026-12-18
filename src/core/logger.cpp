// AnimeS5 - logging implementation.
#include "logger.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>

namespace animes5 {

long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string formatTimestamp(long long milliseconds) {
    const std::time_t seconds = static_cast<std::time_t>(milliseconds / 1000);
    std::tm parts{};
    ::localtime_r(&seconds, &parts);
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &parts);
    return buffer;
}

struct Logger::Impl {
    mutable std::mutex mutex;
    LogLevel level = LogLevel::Info;
    std::string path;
    std::FILE* file = nullptr;
    std::deque<LogEntry> entries;
    size_t capacity = 2000;
};

Logger::Logger() : impl_(new Impl) {}

Logger& Logger::instance() {
    static Logger logger;
    return logger;
}

void Logger::setLevel(LogLevel level) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->level = level;
}

LogLevel Logger::level() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->level;
}

void Logger::setFile(const std::string& path) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->file != nullptr) {
        std::fclose(impl_->file);
        impl_->file = nullptr;
    }
    impl_->path = path;
    if (path.empty()) return;
    impl_->file = std::fopen(path.c_str(), "a");
    // A log that cannot be opened is not fatal: the ring buffer still works.
    // The failure is printed to stderr so the console's own log shows why.
    if (impl_->file == nullptr) {
        std::fprintf(stderr, "[AnimeS5] cannot open log file: %s\n", path.c_str());
        std::fflush(stderr);
    }
}

void Logger::flush() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->file != nullptr) std::fflush(impl_->file);
}

const char* Logger::levelName(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info: return "INFO";
        case LogLevel::Warn: return "WARN";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO";
}

std::string Logger::format(const LogEntry& entry) {
    return formatTimestamp(entry.timestampMs) + " [" + levelName(entry.level) + "] " +
           entry.tag + ": " + entry.message;
}

void Logger::log(LogLevel level, const std::string& tag, const std::string& message) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (level < impl_->level) return;

    LogEntry entry;
    entry.level = level;
    entry.tag = tag;
    entry.message = message;
    entry.timestampMs = nowMs();

    impl_->entries.push_back(entry);
    while (impl_->entries.size() > impl_->capacity) impl_->entries.pop_front();

    const std::string line = format(entry) + "\n";
    if (impl_->file != nullptr) {
        std::fwrite(line.data(), 1, line.size(), impl_->file);
        // Every line is flushed: on the console a crash aborts the process
        // without running the usual cleanup, and buffered lines would be lost.
        std::fflush(impl_->file);
    }
    // stderr is redirected by the native title to its own log file; mirroring
    // there keeps the log readable even when the data directory cannot be
    // opened.
    std::fwrite(line.data(), 1, line.size(), stderr);
    std::fflush(stderr);
}

void Logger::debug(const std::string& tag, const std::string& message) {
    log(LogLevel::Debug, tag, message);
}
void Logger::info(const std::string& tag, const std::string& message) {
    log(LogLevel::Info, tag, message);
}
void Logger::warn(const std::string& tag, const std::string& message) {
    log(LogLevel::Warn, tag, message);
}
void Logger::error(const std::string& tag, const std::string& message) {
    log(LogLevel::Error, tag, message);
}

std::vector<LogEntry> Logger::recent(size_t limit) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<LogEntry> result;
    const size_t start = impl_->entries.size() > limit ? impl_->entries.size() - limit : 0;
    for (size_t i = start; i < impl_->entries.size(); ++i) result.push_back(impl_->entries[i]);
    return result;
}

void Logger::clear() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->entries.clear();
}

}  // namespace animes5
