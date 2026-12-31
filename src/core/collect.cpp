// AnimeS5 - collections, history and downloads implementation.
#include "collect.hpp"

#include <algorithm>
#include <mutex>
#include <set>

#include "http.hpp"
#include "logger.hpp"
#include "store.hpp"
#include "util.hpp"

namespace animes5 {
namespace {

std::string jsonString(const json& value, const char* key, const std::string& fallback = "") {
    auto it = value.find(key);
    if (it == value.end() || it->is_null()) return fallback;
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number()) return it->dump();
    if (it->is_boolean()) return it->get<bool>() ? "true" : "false";
    return fallback;
}

int jsonInt(const json& value, const char* key, int fallback = 0) {
    auto it = value.find(key);
    if (it == value.end() || it->is_null()) return fallback;
    if (it->is_number()) return static_cast<int>(it->get<double>());
    if (it->is_string()) return parseInt(it->get<std::string>(), fallback);
    return fallback;
}

double jsonDouble(const json& value, const char* key, double fallback = 0.0) {
    auto it = value.find(key);
    if (it == value.end() || it->is_null()) return fallback;
    if (it->is_number()) return it->get<double>();
    if (it->is_string()) return parseDouble(it->get<std::string>(), fallback);
    return fallback;
}

long long jsonLong(const json& value, const char* key, long long fallback = 0) {
    auto it = value.find(key);
    if (it == value.end() || it->is_null()) return fallback;
    if (it->is_number()) return static_cast<long long>(it->get<double>());
    if (it->is_string()) return static_cast<long long>(parseDouble(it->get<std::string>(),
                                                                 static_cast<double>(fallback)));
    return fallback;
}

/// How many history records are kept. Older ones are dropped.
constexpr size_t kHistoryLimit = 500;

}  // namespace

// ----------------------------------------------------------- CollectType ---

std::string collectTypeLabel(CollectType type) {
    switch (type) {
        case CollectType::Wish: return "想看";
        case CollectType::Watching: return "在看";
        case CollectType::Watched: return "看过";
        case CollectType::OnHold: return "搁置";
        case CollectType::Dropped: return "抛弃";
        case CollectType::None:
        default: return "未收藏";
    }
}

std::string collectTypeApiValue(CollectType type) {
    switch (type) {
        case CollectType::Wish: return "wish";
        case CollectType::Watching: return "do";
        case CollectType::Watched: return "collect";
        case CollectType::OnHold: return "on_hold";
        case CollectType::Dropped: return "dropped";
        case CollectType::None:
        default: return "";
    }
}

CollectType collectTypeFromApiValue(const std::string& value) {
    if (value == "wish") return CollectType::Wish;
    if (value == "do") return CollectType::Watching;
    if (value == "collect") return CollectType::Watched;
    if (value == "on_hold") return CollectType::OnHold;
    if (value == "dropped") return CollectType::Dropped;
    return CollectType::None;
}

CollectType collectTypeFromInt(int value) {
    switch (value) {
        case 1: return CollectType::Wish;
        case 2: return CollectType::Watching;
        case 3: return CollectType::Watched;
        case 4: return CollectType::OnHold;
        case 5: return CollectType::Dropped;
        default: return CollectType::None;
    }
}

int collectTypeToInt(CollectType type) { return static_cast<int>(type); }

// ----------------------------------------------------------- CollectItem ---

CollectItem CollectItem::fromJson(const json& value) {
    CollectItem item;
    if (!value.is_object()) return item;
    item.bangumiId = jsonInt(value, "bangumiId");
    item.name = jsonString(value, "name");
    item.nameCn = jsonString(value, "nameCn");
    item.imageUrl = jsonString(value, "imageUrl");
    item.airDate = jsonString(value, "airDate");
    item.score = jsonDouble(value, "score");
    item.type = collectTypeFromInt(jsonInt(value, "type"));
    item.userScore = jsonInt(value, "userScore");
    item.comment = jsonString(value, "comment");
    item.updatedAt = jsonLong(value, "updatedAt");
    item.watchedEpisodes = jsonInt(value, "watchedEpisodes");
    item.totalEpisodes = jsonInt(value, "totalEpisodes");
    return item;
}

json CollectItem::toJson() const {
    json out = json::object();
    out["bangumiId"] = bangumiId;
    out["name"] = name;
    out["nameCn"] = nameCn;
    out["imageUrl"] = imageUrl;
    out["airDate"] = airDate;
    out["score"] = score;
    out["type"] = collectTypeToInt(type);
    out["userScore"] = userScore;
    out["comment"] = comment;
    out["updatedAt"] = updatedAt;
    out["watchedEpisodes"] = watchedEpisodes;
    out["totalEpisodes"] = totalEpisodes;
    return out;
}

std::string CollectItem::displayName() const {
    if (!nameCn.empty() && nameCn != name) return nameCn;
    return name;
}

// ----------------------------------------------------------- CollectStore ---

struct CollectStore::Impl {
    mutable std::mutex mutex;
    std::vector<CollectItem> items;
    JsonStore store;
};

CollectStore::CollectStore() : impl_(new Impl) {
    impl_->store.setPath(paths::collectFile());
}

CollectStore::~CollectStore() = default;

CollectStore& CollectStore::instance() {
    static CollectStore store;
    return store;
}

void CollectStore::load() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->store.load(json::array());
    impl_->items.clear();
    for (const auto& entry : impl_->store.data()) {
        CollectItem item = CollectItem::fromJson(entry);
        if (item.bangumiId > 0) impl_->items.push_back(item);
    }
}

bool CollectStore::save() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    json array = json::array();
    for (const auto& item : impl_->items) array.push_back(item.toJson());
    impl_->store.setData(array);
    return impl_->store.save();
}

std::vector<CollectItem> CollectStore::all() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<CollectItem> result = impl_->items;
    // Most recently touched first, which is the order the page shows.
    std::sort(result.begin(), result.end(),
              [](const CollectItem& a, const CollectItem& b) { return a.updatedAt > b.updatedAt; });
    return result;
}

std::vector<CollectItem> CollectStore::byType(CollectType type) const {
    std::vector<CollectItem> result;
    for (const auto& item : all()) {
        if (item.type == type) result.push_back(item);
    }
    return result;
}

bool CollectStore::find(int bangumiId, CollectItem& out) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const auto& item : impl_->items) {
        if (item.bangumiId == bangumiId) {
            out = item;
            return true;
        }
    }
    return false;
}

bool CollectStore::contains(int bangumiId) const {
    CollectItem ignored;
    return find(bangumiId, ignored);
}

CollectType CollectStore::typeOf(int bangumiId) const {
    CollectItem item;
    return find(bangumiId, item) ? item.type : CollectType::None;
}

void CollectStore::upsert(const CollectItem& item) {
    if (item.bangumiId <= 0) return;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        bool replaced = false;
        for (auto& existing : impl_->items) {
            if (existing.bangumiId == item.bangumiId) {
                existing = item;
                replaced = true;
                break;
            }
        }
        if (!replaced) impl_->items.push_back(item);
    }
    save();
}

void CollectStore::setType(int bangumiId, CollectType type) {
    if (bangumiId <= 0) return;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        bool found = false;
        for (auto& existing : impl_->items) {
            if (existing.bangumiId == bangumiId) {
                existing.type = type;
                existing.updatedAt = nowMs();
                found = true;
                break;
            }
        }
        if (!found) {
            CollectItem item;
            item.bangumiId = bangumiId;
            item.type = type;
            item.updatedAt = nowMs();
            impl_->items.push_back(item);
        }
    }
    save();
}

void CollectStore::setProgress(int bangumiId, int watched, int total) {
    if (bangumiId <= 0) return;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (auto& existing : impl_->items) {
            if (existing.bangumiId == bangumiId) {
                existing.watchedEpisodes = watched;
                existing.totalEpisodes = total;
                existing.updatedAt = nowMs();
                break;
            }
        }
    }
    save();
}

void CollectStore::remove(int bangumiId) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->items.erase(std::remove_if(impl_->items.begin(), impl_->items.end(),
                                          [bangumiId](const CollectItem& item) {
                                              return item.bangumiId == bangumiId;
                                          }),
                           impl_->items.end());
    }
    save();
}

void CollectStore::clear() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->items.clear();
    }
    save();
}

size_t CollectStore::count() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->items.size();
}

int CollectStore::syncToBangumi() {
    BangumiApi& api = BangumiApi::instance();
    if (!api.hasToken()) {
        Logger::instance().warn("collect", "Bangumi 同步需要访问令牌");
        return 0;
    }

    int succeeded = 0;
    for (const auto& item : all()) {
        if (item.type == CollectType::None) continue;
        if (api.setCollection(item.bangumiId, collectTypeApiValue(item.type), item.userScore,
                              item.comment)) {
            ++succeeded;
        }
    }
    Logger::instance().info("collect", "pushed " + std::to_string(succeeded) + " entries to Bangumi");
    return succeeded;
}

int CollectStore::syncFromBangumi() {
    BangumiApi& api = BangumiApi::instance();
    const std::string user = api.currentUser();
    if (user.empty()) {
        Logger::instance().warn("collect", "Bangumi 同步需要有效的访问令牌");
        return 0;
    }

    int merged = 0;
    int offset = 0;
    while (true) {
        const std::vector<BangumiItem> page = api.userCollections(user, 100, offset);
        if (page.empty()) break;
        for (const auto& subject : page) {
            CollectItem item;
            item.bangumiId = subject.id;
            item.name = subject.name;
            item.nameCn = subject.nameCn;
            item.imageUrl = subject.imageUrl;
            item.airDate = subject.airDate;
            item.score = subject.score;
            item.updatedAt = nowMs();

            // Keep the local progress, which Bangumi does not track per episode.
            CollectItem existing;
            if (find(subject.id, existing)) {
                item.type = existing.type;
                item.watchedEpisodes = existing.watchedEpisodes;
                item.totalEpisodes = existing.totalEpisodes;
                item.userScore = existing.userScore;
                item.comment = existing.comment;
            } else {
                // A title Bangumi knows about but the local list does not is
                // treated as "watching", which is what a first sync should do.
                item.type = CollectType::Watching;
            }
            upsert(item);
            ++merged;
        }
        if (page.size() < 100) break;
        offset += 100;
    }
    Logger::instance().info("collect", "merged " + std::to_string(merged) + " entries from Bangumi");
    return merged;
}

// ---------------------------------------------------------- HistoryRecord ---

HistoryRecord HistoryRecord::fromJson(const json& value) {
    HistoryRecord record;
    if (!value.is_object()) return record;
    record.bangumiId = jsonInt(value, "bangumiId");
    record.name = jsonString(value, "name");
    record.nameCn = jsonString(value, "nameCn");
    record.imageUrl = jsonString(value, "imageUrl");
    record.episodeName = jsonString(value, "episodeName");
    record.episodeIndex = jsonInt(value, "episodeIndex");
    record.pluginName = jsonString(value, "pluginName");
    record.sourceUrl = jsonString(value, "sourceUrl");
    record.episodeUrl = jsonString(value, "episodeUrl");
    record.roadName = jsonString(value, "roadName");
    record.position = jsonDouble(value, "position");
    record.duration = jsonDouble(value, "duration");
    record.watchedAt = jsonLong(value, "watchedAt");
    return record;
}

json HistoryRecord::toJson() const {
    json out = json::object();
    out["bangumiId"] = bangumiId;
    out["name"] = name;
    out["nameCn"] = nameCn;
    out["imageUrl"] = imageUrl;
    out["episodeName"] = episodeName;
    out["episodeIndex"] = episodeIndex;
    out["pluginName"] = pluginName;
    out["sourceUrl"] = sourceUrl;
    out["episodeUrl"] = episodeUrl;
    out["roadName"] = roadName;
    out["position"] = position;
    out["duration"] = duration;
    out["watchedAt"] = watchedAt;
    return out;
}

std::string HistoryRecord::displayName() const {
    if (!nameCn.empty() && nameCn != name) return nameCn;
    return name;
}

double HistoryRecord::progress() const {
    if (duration <= 0.0) return 0.0;
    return std::min(1.0, std::max(0.0, position / duration));
}

// ----------------------------------------------------------- HistoryStore ---

struct HistoryStore::Impl {
    mutable std::mutex mutex;
    std::vector<HistoryRecord> records;
    JsonStore store;
};

HistoryStore::HistoryStore() : impl_(new Impl) {
    impl_->store.setPath(paths::historyFile());
}

HistoryStore::~HistoryStore() = default;

HistoryStore& HistoryStore::instance() {
    static HistoryStore store;
    return store;
}

void HistoryStore::load() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->store.load(json::array());
    impl_->records.clear();
    for (const auto& entry : impl_->store.data()) {
        HistoryRecord record = HistoryRecord::fromJson(entry);
        if (record.bangumiId > 0) impl_->records.push_back(record);
    }
}

bool HistoryStore::save() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    json array = json::array();
    for (const auto& record : impl_->records) array.push_back(record.toJson());
    impl_->store.setData(array);
    return impl_->store.save();
}

std::vector<HistoryRecord> HistoryStore::all() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<HistoryRecord> result = impl_->records;
    std::sort(result.begin(), result.end(),
              [](const HistoryRecord& a, const HistoryRecord& b) {
                  return a.watchedAt > b.watchedAt;
              });
    return result;
}

bool HistoryStore::find(int bangumiId, HistoryRecord& out) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const auto& record : impl_->records) {
        if (record.bangumiId == bangumiId) {
            out = record;
            return true;
        }
    }
    return false;
}

void HistoryStore::record(const HistoryRecord& record) {
    if (record.bangumiId <= 0) return;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // One record per title *and source*: the same anime watched through a
        // different rule source keeps its own progress entry.
        impl_->records.erase(std::remove_if(impl_->records.begin(), impl_->records.end(),
                                            [&record](const HistoryRecord& existing) {
                                                return existing.bangumiId == record.bangumiId &&
                                                       existing.pluginName == record.pluginName;
                                            }),
                             impl_->records.end());
        impl_->records.push_back(record);

        std::sort(impl_->records.begin(), impl_->records.end(),
                  [](const HistoryRecord& a, const HistoryRecord& b) {
                      return a.watchedAt > b.watchedAt;
                  });
        if (impl_->records.size() > kHistoryLimit) impl_->records.resize(kHistoryLimit);
    }
    save();
}

void HistoryStore::remove(int bangumiId) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->records.erase(std::remove_if(impl_->records.begin(), impl_->records.end(),
                                            [bangumiId](const HistoryRecord& record) {
                                                return record.bangumiId == bangumiId;
                                            }),
                             impl_->records.end());
    }
    save();
}

void HistoryStore::clear() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->records.clear();
    }
    save();
}

size_t HistoryStore::count() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->records.size();
}

bool HistoryStore::hasWatched(int bangumiId, int episodeIndex) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const auto& record : impl_->records) {
        if (record.bangumiId == bangumiId && record.episodeIndex == episodeIndex) return true;
    }
    return false;
}

// ------------------------------------------------------------- downloads ---

std::string downloadStateLabel(DownloadState state) {
    switch (state) {
        case DownloadState::Queued: return "排队中";
        case DownloadState::Running: return "下载中";
        case DownloadState::Paused: return "已暂停";
        case DownloadState::Finished: return "已完成";
        case DownloadState::Failed: return "失败";
    }
    return "";
}

DownloadTask DownloadTask::fromJson(const json& value) {
    DownloadTask task;
    if (!value.is_object()) return task;
    task.id = jsonString(value, "id");
    task.bangumiId = jsonInt(value, "bangumiId");
    task.name = jsonString(value, "name");
    task.episodeName = jsonString(value, "episodeName");
    task.episodeIndex = jsonInt(value, "episodeIndex");
    task.pluginName = jsonString(value, "pluginName");
    task.url = jsonString(value, "url");
    task.filePath = jsonString(value, "filePath");
    task.state = static_cast<DownloadState>(jsonInt(value, "state"));
    task.downloaded = static_cast<size_t>(jsonDouble(value, "downloaded"));
    task.total = static_cast<size_t>(jsonDouble(value, "total"));
    task.error = jsonString(value, "error");
    task.createdAt = jsonLong(value, "createdAt");
    return task;
}

json DownloadTask::toJson() const {
    json out = json::object();
    out["id"] = id;
    out["bangumiId"] = bangumiId;
    out["name"] = name;
    out["episodeName"] = episodeName;
    out["episodeIndex"] = episodeIndex;
    out["pluginName"] = pluginName;
    out["url"] = url;
    out["filePath"] = filePath;
    out["state"] = static_cast<int>(state);
    out["downloaded"] = downloaded;
    out["total"] = total;
    out["error"] = error;
    out["createdAt"] = createdAt;
    return out;
}

double DownloadTask::progress() const {
    if (total == 0) return 0.0;
    return std::min(1.0, static_cast<double>(downloaded) / static_cast<double>(total));
}

struct DownloadManager::Impl {
    mutable std::mutex mutex;
    std::vector<DownloadTask> tasks;
    JsonStore store;
    std::string runningId;
    std::function<void()> listener;
};

DownloadManager::DownloadManager() : impl_(new Impl) {
    impl_->store.setPath(paths::dataRoot() + "/downloads.json");
}

DownloadManager::~DownloadManager() = default;

DownloadManager& DownloadManager::instance() {
    static DownloadManager manager;
    return manager;
}

void DownloadManager::load() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->store.load(json::array());
    impl_->tasks.clear();
    for (const auto& entry : impl_->store.data()) {
        DownloadTask task = DownloadTask::fromJson(entry);
        if (task.id.empty()) continue;
        // A download that was running when the application closed resumes
        // from the queue rather than staying stuck.
        if (task.state == DownloadState::Running) task.state = DownloadState::Queued;
        impl_->tasks.push_back(task);
    }
}

bool DownloadManager::save() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    json array = json::array();
    for (const auto& task : impl_->tasks) array.push_back(task.toJson());
    impl_->store.setData(array);
    return impl_->store.save();
}

std::vector<DownloadTask> DownloadManager::all() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->tasks;
}

bool DownloadManager::find(const std::string& id, DownloadTask& out) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const auto& task : impl_->tasks) {
        if (task.id == id) {
            out = task;
            return true;
        }
    }
    return false;
}

bool DownloadManager::enqueue(const DownloadTask& task) {
    if (task.id.empty() || task.url.empty()) return false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (const auto& existing : impl_->tasks) {
            if (existing.id == task.id && existing.state != DownloadState::Failed) return false;
        }
        DownloadTask copy = task;
        if (copy.createdAt == 0) copy.createdAt = nowMs();
        if (copy.filePath.empty()) {
            fsutil::ensureDirectory(paths::downloadsDirectory());
            // A file name that is safe on the console's file system.
            std::string safe;
            for (char c : (copy.name + "-" + copy.episodeName)) {
                safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') ? c : '_';
            }
            if (safe.empty()) safe = "episode";
            copy.filePath = paths::downloadsDirectory() + "/" + safe + ".mp4";
        }
        impl_->tasks.push_back(copy);
    }
    save();
    pump();
    return true;
}

bool DownloadManager::pause(const std::string& id) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (auto& task : impl_->tasks) {
            if (task.id == id && task.state == DownloadState::Queued) {
                task.state = DownloadState::Paused;
                break;
            }
        }
    }
    save();
    return true;
}

bool DownloadManager::resume(const std::string& id) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (auto& task : impl_->tasks) {
            if (task.id == id && task.state == DownloadState::Paused) {
                task.state = DownloadState::Queued;
                break;
            }
        }
    }
    save();
    pump();
    return true;
}

bool DownloadManager::remove(const std::string& id) {
    std::string filePath;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (auto it = impl_->tasks.begin(); it != impl_->tasks.end(); ++it) {
            if (it->id == id) {
                filePath = it->filePath;
                impl_->tasks.erase(it);
                break;
            }
        }
        if (impl_->runningId == id) impl_->runningId.clear();
    }
    // A finished download keeps its file unless the task itself is removed
    // from a finished state; the file is deleted only when it was incomplete.
    if (!filePath.empty() && fsutil::exists(filePath)) {
        DownloadTask removed;
        if (!find(id, removed) && removed.state != DownloadState::Finished) {
            fsutil::remove(filePath);
        }
    }
    save();
    return true;
}

void DownloadManager::clearFinished() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->tasks.erase(std::remove_if(impl_->tasks.begin(), impl_->tasks.end(),
                                          [](const DownloadTask& task) {
                                              return task.state == DownloadState::Finished;
                                          }),
                           impl_->tasks.end());
    }
    save();
}

void DownloadManager::pump() {
    DownloadTask next;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->runningId.empty()) return;  // one at a time
        for (const auto& task : impl_->tasks) {
            if (task.state == DownloadState::Queued) {
                next = task;
                impl_->runningId = task.id;
                break;
            }
        }
        if (next.id.empty()) return;
        for (auto& task : impl_->tasks) {
            if (task.id == next.id) task.state = DownloadState::Running;
        }
    }
    save();

    std::function<void()> listener;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        listener = impl_->listener;
    }
    if (listener) listener();

    // The transfer runs on the pool so the UI stays responsive.
    ThreadPool::instance().post([this, next]() {
        const bool ok = HttpClient::instance().download(
            next.url, next.filePath, [this, next](size_t downloaded, size_t total) {
                std::lock_guard<std::mutex> lock(impl_->mutex);
                for (auto& task : impl_->tasks) {
                    if (task.id == next.id) {
                        task.downloaded = downloaded;
                        task.total = total;
                        break;
                    }
                }
                return true;
            });

        std::function<void()> done;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->runningId.clear();
            for (auto& task : impl_->tasks) {
                if (task.id == next.id) {
                    task.state = ok ? DownloadState::Finished : DownloadState::Failed;
                    if (!ok) task.error = "下载失败";
                    break;
                }
            }
            done = impl_->listener;
        }
        save();
        if (done) done();
        // Keep the queue moving.
        pump();
    });
}

void DownloadManager::setChangeListener(std::function<void()> listener) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->listener = std::move(listener);
}

size_t DownloadManager::count() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->tasks.size();
}

}  // namespace animes5
