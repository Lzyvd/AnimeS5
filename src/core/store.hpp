// AnimeS5 - persistent settings and data.
//
// Everything the application keeps between launches lives under one data
// directory (/data/AnimeS5 on the console). Settings are a flat key/value
// store with typed accessors; collections, history and rules are JSON files
// written atomically so a power cut can never leave a half-written file.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace animes5 {

using json = nlohmann::json;

/// Default values for every setting the application reads. A setting that is
/// absent falls back to the value here, so a new release can add a setting
/// without a migration.
namespace settings {
/// Which page the application opens on. The user asked for the recommend
/// page by default, changeable in settings.
constexpr const char* kStartPage = "start_page";
constexpr const char* kDefaultStartPage = "recommend";

constexpr const char* kBangumiAcceleration = "bangumi_acceleration";  // "direct" | "mirror"
constexpr const char* kRulesMirror = "rules_mirror";                  // "github" | "jsdelivr" | "fastly" | "ghproxy" | "ghfast" | "gitcode"
constexpr const char* kImageAcceleration = "image_acceleration";      // "direct" | "mirror"
constexpr const char* kRulesRepository = "rules_repository";          // custom repo URL, "" = official

constexpr const char* kProxyType = "proxy_type";       // "none" | "http" | "socks5"
constexpr const char* kProxyHost = "proxy_host";
constexpr const char* kProxyPort = "proxy_port";
constexpr const char* kProxyUsername = "proxy_username";
constexpr const char* kProxyPassword = "proxy_password";

constexpr const char* kSuperResolutionMode = "super_resolution_mode";      // 1 off | 2 efficiency | 3 quality
constexpr const char* kSuperResolutionShader = "super_resolution_shader";  // 1 fragment | 2 compute

constexpr const char* kDanmakuEnabled = "danmaku_enabled";
constexpr const char* kDanmakuOpacity = "danmaku_opacity";
constexpr const char* kDanmakuFontSize = "danmaku_font_size";
constexpr const char* kDanmakuSpeed = "danmaku_speed";
constexpr const char* kDanmakuArea = "danmaku_area";
constexpr const char* kDanmakuChConvert = "danmaku_ch_convert";  // 0 none | 1 to simplified | 2 to traditional
constexpr const char* kDanmakuTimeOffset = "danmaku_time_offset";
constexpr const char* kDanmakuBlockTop = "danmaku_block_top";
constexpr const char* kDanmakuBlockBottom = "danmaku_block_bottom";
constexpr const char* kDanmakuBlockScroll = "danmaku_block_scroll";
constexpr const char* kDanmakuBlockColor = "danmaku_block_color";
constexpr const char* kDanmakuBlockSelf = "danmaku_block_self";
// Danmaku providers are opt-in: everything is off until the user enables a
// source in the danmaku settings page.
constexpr const char* kDanmakuSourceTencent = "danmaku_source_tencent";
constexpr const char* kDanmakuSourceBilibili = "danmaku_source_bilibili";
constexpr const char* kDanmakuSourceZxz = "danmaku_source_zxz";
constexpr const char* kDanmakuSourceDanDan = "danmaku_source_dandan";
constexpr const char* kDanmakuSourceApi = "danmaku_source_api";
constexpr const char* kDanmakuDanDanAppId = "danmaku_dandan_app_id";
constexpr const char* kDanmakuDanDanAppSecret = "danmaku_dandan_app_secret";
constexpr const char* kDanmakuApiBase = "danmaku_api_base";

constexpr const char* kPlayerHardwareDecode = "player_hardware_decode";
constexpr const char* kPlayerSpeed = "player_speed";
constexpr const char* kPlayerVolume = "player_volume";
constexpr const char* kPlayerAutoSkip = "player_auto_skip";
constexpr const char* kPlayerLowMemory = "player_low_memory";
constexpr const char* kPlayerDefaultQuality = "player_default_quality";
constexpr const char* kPlayerLoadingStyle = "player_loading_style";  // "log" | "animation"
constexpr const char* kQuickWheelUp = "quick_wheel_up";
constexpr const char* kQuickWheelDown = "quick_wheel_down";
constexpr const char* kQuickWheelLeft = "quick_wheel_left";
constexpr const char* kQuickWheelRight = "quick_wheel_right";
constexpr const char* kQuickSkipSeconds = "quick_skip_seconds";

constexpr const char* kUiScale = "ui_scale";                  // "standard" | "large" | "xlarge"
constexpr const char* kDefaultUiScale = "xlarge";
constexpr const char* kCardStyle = "card_style";              // "card" | "double" | "triple" | "detail"
constexpr const char* kBackground = "background_style";       // "gradient" | "plain"
constexpr const char* kThemeMode = "theme_mode";              // "dark" | "light" | "follow"
constexpr const char* kThemeColor = "theme_color";            // seed colour name
constexpr const char* kNsfwEnabled = "nsfw_enabled";
constexpr const char* kSearchHistoryEnabled = "search_history_enabled";
constexpr const char* kAutoUpdateRules = "auto_update_rules";
constexpr const char* kDownloadDirectory = "download_directory";
constexpr const char* kBangumiToken = "bangumi_token";
constexpr const char* kWebdavUrl = "webdav_url";
constexpr const char* kWebdavUsername = "webdav_username";
constexpr const char* kWebdavPassword = "webdav_password";
constexpr const char* kSyncEnabled = "sync_enabled";
}  // namespace settings

/// Reads and writes the settings file. Thread safe.
class Settings {
public:
    static Settings& instance();

    void load();
    void save();

    bool has(const std::string& key) const;
    std::string getString(const std::string& key, const std::string& fallback = "") const;
    int getInt(const std::string& key, int fallback = 0) const;
    double getDouble(const std::string& key, double fallback = 0.0) const;
    bool getBool(const std::string& key, bool fallback = false) const;

    void setString(const std::string& key, const std::string& value);
    void setInt(const std::string& key, int value);
    void setDouble(const std::string& key, double value);
    void setBool(const std::string& key, bool value);
    void remove(const std::string& key);

    /// Every key currently stored, for the settings export.
    std::vector<std::string> keys() const;

    /// Notified after any change, so open pages can refresh.
    void setChangeListener(std::function<void(const std::string&)> listener);

private:
    Settings();
    ~Settings();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// File helpers shared by the data stores.
namespace fsutil {
/// Creates `path` and every missing parent. Returns true when the directory
/// exists afterwards.
bool ensureDirectory(const std::string& path);
bool exists(const std::string& path);
bool remove(const std::string& path);
/// Size in bytes, or 0 when the file is missing.
size_t fileSize(const std::string& path);
/// Reads a whole file. Returns false when it cannot be opened.
bool readFile(const std::string& path, std::string& out);
/// Writes `content` to a temporary file in the same directory and renames it
/// over `path`, so a reader never observes a partially written file.
bool writeFileAtomic(const std::string& path, const std::string& content);
/// Lists the file names (not paths) directly inside `path`.
std::vector<std::string> listDirectory(const std::string& path);
/// Deletes every file in `path` whose name ends with `suffix`.
void removeBySuffix(const std::string& path, const std::string& suffix);
/// Total size of everything below `path`.
size_t directorySize(const std::string& path);
}  // namespace fsutil

/// Where the application keeps its files.
namespace paths {
/// Root of the writable data directory, e.g. "/data/AnimeS5".
const std::string& dataRoot();
void setDataRoot(const std::string& root);

std::string settingsFile();
std::string rulesDirectory();
std::string cacheDirectory();
std::string imageCacheDirectory();
std::string collectFile();
std::string historyFile();
std::string downloadsDirectory();
std::string logFile();
/// Read-only assets shipped with the title (fonts, shaders, i18n).
std::string assetsRoot();
void setAssetsRoot(const std::string& root);
}  // namespace paths

/// A JSON document on disk, loaded once and saved on demand.
class JsonStore {
public:
    JsonStore() = default;
    explicit JsonStore(std::string path);

    void setPath(const std::string& path);
    const std::string& path() const { return path_; }

    /// Loads the file, replacing the in-memory document. A missing or
    /// corrupt file leaves an empty object (or array) rather than throwing,
    /// so one bad file never blocks start-up.
    void load(const json& fallback = json::object());

    /// Returns true when the file was written.
    bool save() const;

    json& data();
    const json& data() const;
    void setData(const json& value);

    /// Convenience for the common "array of records" shape.
    void append(const json& record);
    bool removeWhere(const std::function<bool(const json&)>& predicate);

private:
    std::string path_;
    json data_ = json::object();
    mutable std::mutex mutex_;
};

}  // namespace animes5
