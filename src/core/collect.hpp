// AnimeS5 - collections, watch history and downloads.
//
// These are the three stores behind the 追番 page, the history list and the
// download manager. All of them are JSON files under the data directory, so a
// WebDAV sync only has to copy files.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "../api/api.hpp"

namespace animes5 {

using json = nlohmann::json;

/// How a title is tracked, matching Bangumi's collection types.
enum class CollectType {
    None = 0,
    Wish = 1,     ///< 想看
    Watching = 2, ///< 在看
    Watched = 3,  ///< 看过
    OnHold = 4,   ///< 搁置
    Dropped = 5,  ///< 抛弃
};

std::string collectTypeLabel(CollectType type);
/// Bangumi's wire value, e.g. "do" for watching.
std::string collectTypeApiValue(CollectType type);
CollectType collectTypeFromApiValue(const std::string& value);
CollectType collectTypeFromInt(int value);
int collectTypeToInt(CollectType type);

/// One tracked title.
struct CollectItem {
    int bangumiId = 0;
    std::string name;
    std::string nameCn;
    std::string imageUrl;
    std::string airDate;
    double score = 0.0;
    CollectType type = CollectType::None;
    /// The user's own rating, 0 when unrated.
    int userScore = 0;
    std::string comment;
    long long updatedAt = 0;
    /// Episode progress, so the card can show "3/12".
    int watchedEpisodes = 0;
    int totalEpisodes = 0;

    static CollectItem fromJson(const json& value);
    json toJson() const;
    std::string displayName() const;
};

/// The user's collection, kept locally and optionally mirrored to Bangumi.
class CollectStore {
public:
    static CollectStore& instance();

    void load();
    bool save() const;

    std::vector<CollectItem> all() const;
    std::vector<CollectItem> byType(CollectType type) const;
    bool find(int bangumiId, CollectItem& out) const;
    bool contains(int bangumiId) const;
    CollectType typeOf(int bangumiId) const;

    /// Adds or replaces an entry.
    void upsert(const CollectItem& item);
    /// Changes only the collection type, creating the entry when needed.
    void setType(int bangumiId, CollectType type);
    void setProgress(int bangumiId, int watched, int total);
    void remove(int bangumiId);
    void clear();

    size_t count() const;

    /// Pushes the local state to Bangumi, one entry per request. Returns how
    /// many succeeded.
    int syncToBangumi();
    /// Merges Bangumi's collection into the local one.
    int syncFromBangumi();

private:
    CollectStore();
    ~CollectStore();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// One watch record.
struct HistoryRecord {
    int bangumiId = 0;
    std::string name;
    std::string nameCn;
    std::string imageUrl;
    std::string episodeName;
    int episodeIndex = 0;
    /// The source that was playing, so "continue watching" can resume it.
    std::string pluginName;
    /// The source's anime page URL (search result) so a history entry can
    /// restore the same source and episode list in the detail page.
    std::string sourceUrl;
    std::string episodeUrl;
    std::string roadName;
    double position = 0.0;  ///< seconds
    double duration = 0.0;
    long long watchedAt = 0;

    static HistoryRecord fromJson(const json& value);
    json toJson() const;
    std::string displayName() const;
    /// Fraction watched, 0..1.
    double progress() const;
};

/// The watch history, newest first, capped so it cannot grow without bound.
class HistoryStore {
public:
    static HistoryStore& instance();

    void load();
    bool save() const;

    std::vector<HistoryRecord> all() const;
    bool find(int bangumiId, HistoryRecord& out) const;
    /// Records or updates a watch. A record for the same title and episode is
    /// replaced rather than duplicated.
    void record(const HistoryRecord& record);
    void remove(int bangumiId);
    void clear();
    size_t count() const;

    /// How many episodes of a title were started, for the "已看过" filter.
    bool hasWatched(int bangumiId, int episodeIndex) const;

private:
    HistoryStore();
    ~HistoryStore();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// A download's state.
enum class DownloadState { Queued, Running, Paused, Finished, Failed };

std::string downloadStateLabel(DownloadState state);

/// One episode being downloaded.
struct DownloadTask {
    std::string id;  ///< stable key, "<bangumiId>-<episodeIndex>-<plugin>"
    int bangumiId = 0;
    std::string name;
    std::string episodeName;
    int episodeIndex = 0;
    std::string pluginName;
    std::string url;
    std::string filePath;
    DownloadState state = DownloadState::Queued;
    size_t downloaded = 0;
    size_t total = 0;
    std::string error;
    long long createdAt = 0;

    static DownloadTask fromJson(const json& value);
    json toJson() const;
    double progress() const;
};

/// The download queue. Downloads run on the thread pool, one at a time, so a
/// large queue cannot saturate the console's network stack.
class DownloadManager {
public:
    static DownloadManager& instance();

    void load();
    bool save() const;

    std::vector<DownloadTask> all() const;
    bool find(const std::string& id, DownloadTask& out) const;

    /// Queues a download. Returns false when the same episode is already queued.
    bool enqueue(const DownloadTask& task);
    bool pause(const std::string& id);
    bool resume(const std::string& id);
    bool remove(const std::string& id);
    void clearFinished();

    /// Starts the next queued download when nothing is running.
    void pump();

    /// Called on the UI thread when a task changed.
    void setChangeListener(std::function<void()> listener);

    size_t count() const;

private:
    DownloadManager();
    ~DownloadManager();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace animes5
