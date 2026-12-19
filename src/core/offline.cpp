// AnimeS5 - bundled offline data implementation.
#include "offline.hpp"

#include <algorithm>
#include <mutex>

#include "logger.hpp"
#include "store.hpp"
#include "util.hpp"

namespace animes5 {
namespace OfflineData {
namespace {

struct Snapshot {
    bool loaded = false;
    bool ok = false;
    std::string generated;
    std::vector<BangumiItem> popular;
    std::vector<BangumiItem> catalog;
    std::vector<std::vector<BangumiItem>> calendar;
    std::vector<std::string> tags;  ///< tags that actually occur in the snapshot
    std::vector<int> coverIds;      ///< subjects whose cover is bundled, sorted
};

void collectCoverIds(const std::vector<BangumiItem>& items, std::vector<int>& out) {
    const std::string prefix = "offline:";
    for (const auto& item : items) {
        if (startsWith(item.imageUrl, prefix) && item.id > 0) out.push_back(item.id);
    }
}

std::vector<BangumiItem> parseItems(const json& list) {
    std::vector<BangumiItem> items;
    if (!list.is_array()) return items;
    for (const auto& entry : list) {
        if (!entry.is_object()) continue;
        auto subject = entry.find("subject");
        BangumiItem item =
            (subject != entry.end() && subject->is_object()) ? BangumiItem::fromJson(*subject)
                                                             : BangumiItem::fromJson(entry);
        if (item.id != 0) items.push_back(item);
    }
    return items;
}

const Snapshot& snapshot() {
    static std::once_flag once;
    static Snapshot state;
    std::call_once(once, []() {
        const std::string path = paths::assetsRoot() + "/data/offline.json";
        std::string text;
        if (!fsutil::readFile(path, text) || text.empty()) {
            Logger::instance().warn("offline", "bundled snapshot missing: " + path);
            return;
        }
        const json document = json::parse(text, nullptr, false);
        if (document.is_discarded() || !document.is_object()) {
            Logger::instance().warn("offline", "bundled snapshot is not valid JSON");
            return;
        }
        state.generated = document.value("generated", "");
        if (auto it = document.find("popular"); it != document.end()) {
            state.popular = parseItems(*it);
        }
        if (auto it = document.find("catalog"); it != document.end()) {
            state.catalog = parseItems(*it);
        }
        if (state.catalog.empty()) state.catalog = state.popular;
        if (auto it = document.find("calendar"); it != document.end() && it->is_object()) {
            state.calendar.resize(7);
            for (int day = 1; day <= 7; ++day) {
                auto list = it->find(std::to_string(day));
                if (list == it->end()) continue;
                state.calendar[static_cast<size_t>(day - 1)] = parseItems(*list);
            }
        }
        if (auto it = document.find("tags"); it != document.end() && it->is_array()) {
            for (const auto& tag : *it) {
                if (tag.is_string()) state.tags.push_back(tag.get<std::string>());
            }
        }
        collectCoverIds(state.popular, state.coverIds);
        collectCoverIds(state.catalog, state.coverIds);
        for (const auto& day : state.calendar) collectCoverIds(day, state.coverIds);
        std::sort(state.coverIds.begin(), state.coverIds.end());
        state.coverIds.erase(std::unique(state.coverIds.begin(), state.coverIds.end()),
                             state.coverIds.end());
        state.loaded = true;
        state.ok = !state.catalog.empty();
        Logger::instance().info("offline",
                                "snapshot " + state.generated + ": " +
                                    std::to_string(state.popular.size()) + " popular, " +
                                    std::to_string(state.catalog.size()) + " catalog, " +
                                    std::to_string(state.calendar.size()) + " calendar days");
    });
    return state;
}

}  // namespace

bool available() { return snapshot().ok; }

std::string generatedAt() { return snapshot().generated; }

std::vector<BangumiItem> popular(const std::string& tag, int limit, int offset) {
    const Snapshot& state = snapshot();
    std::vector<BangumiItem> matched;
    matched.reserve(state.popular.size());
    for (const auto& item : state.popular) {
        if (!tag.empty()) {
            const bool hasTag =
                std::find(item.tags.begin(), item.tags.end(), tag) != item.tags.end() ||
                std::find(item.metaTags.begin(), item.metaTags.end(), tag) != item.metaTags.end();
            if (!hasTag) continue;
        }
        matched.push_back(item);
    }
    std::vector<BangumiItem> page;
    for (int i = std::max(0, offset);
         i < static_cast<int>(matched.size()) && static_cast<int>(page.size()) < limit; ++i) {
        page.push_back(matched[static_cast<size_t>(i)]);
    }
    return page;
}

const std::vector<BangumiItem>& catalog() { return snapshot().catalog; }

std::vector<std::vector<BangumiItem>> calendar() { return snapshot().calendar; }

bool readCover(const std::string& imageUrl, std::string& bytes) {
    const std::string prefix = "offline:";
    if (!startsWith(imageUrl, prefix)) return false;
    const std::string id = imageUrl.substr(prefix.size());
    if (id.empty() || id.find('/') != std::string::npos) return false;
    const std::string path = paths::assetsRoot() + "/data/covers/" + id + ".jpg";
    return fsutil::readFile(path, bytes) && !bytes.empty();
}

bool hasCover(int id) {
    const Snapshot& state = snapshot();
    return std::binary_search(state.coverIds.begin(), state.coverIds.end(), id);
}

void applyLocalCovers(std::vector<BangumiItem>& items) {
    const Snapshot& state = snapshot();
    if (state.coverIds.empty()) return;
    for (auto& item : items) {
        if (std::binary_search(state.coverIds.begin(), state.coverIds.end(), item.id)) {
            item.imageUrl = "offline:" + std::to_string(item.id);
        }
    }
}

}  // namespace OfflineData
}  // namespace animes5
