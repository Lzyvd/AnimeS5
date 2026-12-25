// AnimeS5 - settings and data storage implementation.
#include "store.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "logger.hpp"

namespace animes5 {
namespace {

std::string g_dataRoot = "/data/AnimeS5";
std::string g_assetsRoot = "/app0/resources";
std::mutex g_pathMutex;

std::string join(const std::string& base, const std::string& leaf) {
    if (base.empty()) return leaf;
    if (base.back() == '/') return base + leaf;
    return base + "/" + leaf;
}

}  // namespace

// ---------------------------------------------------------------- fsutil ---

bool fsutil::ensureDirectory(const std::string& path) {
    if (path.empty()) return false;
    // Create every component in turn; mkdir fails on an existing directory,
    // which is exactly the state we want.
    std::string current;
    size_t index = 0;
    while (index <= path.size()) {
        const size_t slash = path.find('/', index);
        const size_t end = slash == std::string::npos ? path.size() : slash;
        current = path.substr(0, end);
        if (!current.empty()) {
            if (::mkdir(current.c_str(), 0777) != 0 && errno != EEXIST) {
                // A parent that is a file, or a read-only volume.
                struct stat info {};
                if (::stat(current.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
                    return false;
                }
            }
        }
        if (slash == std::string::npos) break;
        index = slash + 1;
    }
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool fsutil::exists(const std::string& path) {
    struct stat info {};
    return ::stat(path.c_str(), &info) == 0;
}

bool fsutil::remove(const std::string& path) { return ::unlink(path.c_str()) == 0; }

size_t fsutil::fileSize(const std::string& path) {
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0) return 0;
    return static_cast<size_t>(info.st_size);
}

bool fsutil::readFile(const std::string& path, std::string& out) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return false;
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    out = buffer.str();
    return true;
}

bool fsutil::writeFileAtomic(const std::string& path, const std::string& content) {
    if (path.empty()) return false;
    // The temporary file has to sit in the same directory, otherwise the
    // rename would cross a file system boundary and stop being atomic.
    const std::string temporary = path + ".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream) {
            Logger::instance().error("store", "cannot open " + temporary + " for writing");
            return false;
        }
        stream.write(content.data(), static_cast<std::streamsize>(content.size()));
        stream.flush();
        if (!stream.good()) {
            Logger::instance().error("store", "write to " + temporary + " failed");
            return false;
        }
    }
    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        Logger::instance().error("store", "rename " + temporary + " -> " + path + " failed");
        ::unlink(temporary.c_str());
        return false;
    }
    return true;
}

std::vector<std::string> fsutil::listDirectory(const std::string& path) {
    std::vector<std::string> names;
    errno = 0;
    DIR* dir = ::opendir(path.c_str());
    if (dir == nullptr) {
        Logger::instance().warn("fs", "opendir " + path + " failed: errno " +
                                           std::to_string(errno));
        return names;
    }
    while (struct dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        names.push_back(name);
    }
    ::closedir(dir);
    std::sort(names.begin(), names.end());
    return names;
}

void fsutil::removeBySuffix(const std::string& path, const std::string& suffix) {
    for (const auto& name : listDirectory(path)) {
        if (name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            ::unlink(join(path, name).c_str());
        }
    }
}

size_t fsutil::directorySize(const std::string& path) {
    size_t total = 0;
    for (const auto& name : listDirectory(path)) {
        const std::string full = join(path, name);
        struct stat info {};
        if (::stat(full.c_str(), &info) != 0) continue;
        if (S_ISDIR(info.st_mode)) {
            total += directorySize(full);
        } else {
            total += static_cast<size_t>(info.st_size);
        }
    }
    return total;
}

// ----------------------------------------------------------------- paths ---

const std::string& paths::dataRoot() {
    std::lock_guard<std::mutex> lock(g_pathMutex);
    return g_dataRoot;
}

void paths::setDataRoot(const std::string& root) {
    std::lock_guard<std::mutex> lock(g_pathMutex);
    g_dataRoot = root;
}

std::string paths::assetsRoot() {
    std::lock_guard<std::mutex> lock(g_pathMutex);
    return g_assetsRoot;
}

void paths::setAssetsRoot(const std::string& root) {
    std::lock_guard<std::mutex> lock(g_pathMutex);
    g_assetsRoot = root;
}

std::string paths::settingsFile() { return join(dataRoot(), "settings.json"); }
std::string paths::rulesDirectory() { return join(dataRoot(), "rules"); }
std::string paths::cacheDirectory() { return join(dataRoot(), "cache"); }
std::string paths::imageCacheDirectory() { return join(cacheDirectory(), "images"); }
std::string paths::collectFile() { return join(dataRoot(), "collect.json"); }
std::string paths::historyFile() { return join(dataRoot(), "history.json"); }
std::string paths::downloadsDirectory() { return join(dataRoot(), "downloads"); }
std::string paths::logFile() { return join(dataRoot(), "animes5.log"); }

// -------------------------------------------------------------- Settings ---

struct Settings::Impl {
    mutable std::mutex mutex;
    json values = json::object();
    bool loaded = false;
    std::function<void(const std::string&)> listener;
};

Settings::Settings() : impl_(new Impl) {}
Settings::~Settings() = default;

Settings& Settings::instance() {
    static Settings settings;
    return settings;
}

void Settings::load() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->values = json::object();
    std::string content;
    if (fsutil::readFile(paths::settingsFile(), content) && !content.empty()) {
        try {
            json parsed = json::parse(content);
            if (parsed.is_object()) impl_->values = parsed;
        } catch (const std::exception& error) {
            // A corrupt settings file must not stop the application: keep the
            // defaults and leave the bad file behind for inspection.
            Logger::instance().error("settings",
                                     std::string("settings.json is not valid JSON: ") +
                                         error.what());
        }
    }
    impl_->loaded = true;
}

void Settings::save() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    fsutil::ensureDirectory(paths::dataRoot());
    const std::string content = impl_->values.dump(2);
    if (!fsutil::writeFileAtomic(paths::settingsFile(), content)) {
        Logger::instance().error("settings", "could not write settings.json");
    }
}

bool Settings::has(const std::string& key) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->values.contains(key);
}

std::string Settings::getString(const std::string& key, const std::string& fallback) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->values.find(key);
    if (it == impl_->values.end()) return fallback;
    if (it->is_string()) return it->get<std::string>();
    if (it->is_boolean()) return it->get<bool>() ? "true" : "false";
    if (it->is_number()) return it->dump();
    return fallback;
}

int Settings::getInt(const std::string& key, int fallback) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->values.find(key);
    if (it == impl_->values.end()) return fallback;
    if (it->is_number_integer() || it->is_number_unsigned()) return it->get<int>();
    if (it->is_number_float()) return static_cast<int>(it->get<double>());
    if (it->is_string()) {
        try {
            return std::stoi(it->get<std::string>());
        } catch (const std::exception&) {
            return fallback;
        }
    }
    if (it->is_boolean()) return it->get<bool>() ? 1 : 0;
    return fallback;
}

double Settings::getDouble(const std::string& key, double fallback) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->values.find(key);
    if (it == impl_->values.end()) return fallback;
    if (it->is_number()) return it->get<double>();
    if (it->is_string()) {
        try {
            return std::stod(it->get<std::string>());
        } catch (const std::exception&) {
            return fallback;
        }
    }
    return fallback;
}

bool Settings::getBool(const std::string& key, bool fallback) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->values.find(key);
    if (it == impl_->values.end()) return fallback;
    if (it->is_boolean()) return it->get<bool>();
    if (it->is_number()) return it->get<double>() != 0.0;
    if (it->is_string()) {
        const std::string value = it->get<std::string>();
        return value == "true" || value == "1" || value == "yes" || value == "on";
    }
    return fallback;
}

void Settings::setString(const std::string& key, const std::string& value) {
    std::function<void(const std::string&)> listener;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->values[key] = value;
        listener = impl_->listener;
    }
    if (listener) listener(key);
}

void Settings::setInt(const std::string& key, int value) {
    std::function<void(const std::string&)> listener;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->values[key] = value;
        listener = impl_->listener;
    }
    if (listener) listener(key);
}

void Settings::setDouble(const std::string& key, double value) {
    std::function<void(const std::string&)> listener;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->values[key] = value;
        listener = impl_->listener;
    }
    if (listener) listener(key);
}

void Settings::setBool(const std::string& key, bool value) {
    std::function<void(const std::string&)> listener;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->values[key] = value;
        listener = impl_->listener;
    }
    if (listener) listener(key);
}

void Settings::remove(const std::string& key) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->values.erase(key);
}

std::vector<std::string> Settings::keys() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<std::string> result;
    for (const auto& entry : impl_->values.items()) result.push_back(entry.key());
    std::sort(result.begin(), result.end());
    return result;
}

void Settings::setChangeListener(std::function<void(const std::string&)> listener) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->listener = std::move(listener);
}

// -------------------------------------------------------------- JsonStore ---

JsonStore::JsonStore(std::string path) : path_(std::move(path)) {}

void JsonStore::setPath(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    path_ = path;
}

void JsonStore::load(const json& fallback) {
    std::lock_guard<std::mutex> lock(mutex_);
    data_ = fallback;
    std::string content;
    if (!fsutil::readFile(path_, content) || content.empty()) return;
    try {
        json parsed = json::parse(content);
        // Only adopt a document whose shape matches what the caller expects,
        // so a stray object cannot turn an array store into an object store.
        if (parsed.type() == fallback.type()) data_ = parsed;
    } catch (const std::exception& error) {
        Logger::instance().error("store", path_ + " is not valid JSON: " + error.what());
    }
}

bool JsonStore::save() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (path_.empty()) return false;
    const size_t slash = path_.rfind('/');
    if (slash != std::string::npos) {
        fsutil::ensureDirectory(path_.substr(0, slash));
    }
    return fsutil::writeFileAtomic(path_, data_.dump(2));
}

json& JsonStore::data() { return data_; }
const json& JsonStore::data() const { return data_; }

void JsonStore::setData(const json& value) {
    std::lock_guard<std::mutex> lock(mutex_);
    data_ = value;
}

void JsonStore::append(const json& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!data_.is_array()) data_ = json::array();
    data_.push_back(record);
}

bool JsonStore::removeWhere(const std::function<bool(const json&)>& predicate) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!data_.is_array()) return false;
    const size_t before = data_.size();
    json kept = json::array();
    for (const auto& record : data_) {
        if (!predicate(record)) kept.push_back(record);
    }
    data_ = kept;
    return data_.size() != before;
}

}  // namespace animes5
