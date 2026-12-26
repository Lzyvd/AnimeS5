// AnimeS5 - API clients implementation.
#include "api.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <sstream>
#include <thread>

#include "../core/http.hpp"
#include "../core/logger.hpp"
#include "../core/offline.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"

namespace animes5 {
namespace {

// Endpoints, kept in one place so a mirror change is a single edit.
constexpr const char* kBangumiApi = "https://api.bgm.tv";
constexpr const char* kBangumiNext = "https://next.bgm.tv";
constexpr const char* kBangumiMirror = "https://api.kazumi.fyi";
constexpr const char* kDanDanApi = "https://api.dandanplay.net";
constexpr const char* kTraceApi = "https://api.trace.moe/search";

/// The official rule repository, as Kazumi publishes it.
constexpr const char* kOfficialRulesRepo =
    "https://raw.githubusercontent.com/Predidit/KazumiRules/main/";

/// Bangumi asks every client to identify itself in this format.
std::string bangumiUserAgent() {
    return "AnimeS5/1.0 (PS5) (https://github.com/animes5/animes5)";
}

std::map<std::string, std::string> bangumiHeaders() {
    return {{"user-agent", bangumiUserAgent()},
            {"referer", ""},
            {"content-type", "application/json"}};
}

/// Reads a JSON field as a string, tolerating numbers and nulls.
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

/// Day of week for a "YYYY-MM-DD" date, 1 = Monday … 7 = Sunday.
int weekdayOf(const std::string& date) {
    const long long milliseconds = parseDate(date);
    if (milliseconds == 0) return 0;
    const std::time_t seconds = static_cast<std::time_t>(milliseconds / 1000);
    std::tm parts{};
    ::localtime_r(&seconds, &parts);
    return parts.tm_wday == 0 ? 7 : parts.tm_wday;
}

/// The cover URL of a subject, preferring the largest variant.
std::string imageOf(const json& value) {
    auto images = value.find("images");
    if (images != value.end() && images->is_object()) {
        // 400px is sharp enough for the 232px cards and far smaller than the
        // original upload, which matters on a console's network.
        for (const char* key : {"common", "large", "medium", "small"}) {
            auto it = images->find(key);
            if (it != images->end() && it->is_string()) {
                std::string url = it->get<std::string>();
                if (!url.empty()) {
                    // Bangumi serves covers over http; https avoids a mixed
                    // content warning and works on the console's network stack.
                    if (startsWith(url, "http://")) url = "https://" + url.substr(7);
                    return url;
                }
            }
        }
    }
    // The next API returns a single `image` field instead.
    const std::string image = jsonString(value, "image");
    if (!image.empty()) {
        return startsWith(image, "http://") ? "https://" + image.substr(7) : image;
    }
    return "";
}

/// Appends `key=value` pairs to a URL that may already carry a query.
std::string withQuery(const std::string& url, const std::map<std::string, std::string>& query) {
    std::string out = url;
    bool first = out.find('?') == std::string::npos;
    for (const auto& entry : query) {
        out += first ? "?" : "&";
        first = false;
        out += urlEncode(entry.first) + "=" + urlEncode(entry.second);
    }
    return out;
}

json parseOrNull(const std::string& text) {
    try {
        return json::parse(text);
    } catch (const std::exception&) {
        return json();
    }
}

/// A short description of a failed response, including its error code.
std::string describeFailure(const HttpResponse& response) {
    const std::string label = response.errorSummary();
    if (!label.empty()) return label;
    return "HTTP " + std::to_string(response.status);
}

/// True when the settings ask for the mirror first. The official hosts are
/// still tried afterwards, so a blocked host never leaves a page empty.
bool preferBangumiMirror() {
    return Settings::instance().getString(settings::kBangumiAcceleration,
                                          BangumiAcceleration::kMirror) ==
           BangumiAcceleration::kMirror;
}

constexpr int kBangumiTimeoutMs = 5000;
constexpr int kBangumiConnectTimeoutMs = 3000;

/// Remembers hosts that recently failed or hung, so one launch does not wait
/// on a black-holed host for every page. The cooldown is short enough that a
/// changed network recovers on its own; "force" callers bypass it.
struct SourceHealth {
    std::mutex mutex;
    std::map<std::string, long long> failedAt;
    static constexpr long long kCooldownMs = 2 * 60 * 1000;

    bool cooling(const std::string& host) {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = failedAt.find(host);
        return it != failedAt.end() && (nowMs() - it->second) < kCooldownMs;
    }
    void fail(const std::string& host) {
        std::lock_guard<std::mutex> lock(mutex);
        failedAt[host] = nowMs();
    }
    void ok(const std::string& host) {
        std::lock_guard<std::mutex> lock(mutex);
        failedAt.erase(host);
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mutex);
        failedAt.clear();
    }
};

SourceHealth& sourceHealth() {
    static SourceHealth health;
    return health;
}

/// The proxy mirrors (gh-proxy/ghfast/ghproxy.net) take the full original
/// GitHub URL as a path prefix; the CDN mirrors replace the host instead.
bool isPrefixProxy(const std::string& base) {
    return base == "https://gh-proxy.org/" || base == "https://gh-proxy.com/" ||
           base == "https://ghproxy.net/" || base == "https://ghfast.top/";
}

/// Builds the URL of `relative` ("index.json", "AGE.json") in a repository.
std::string mirrorFileUrl(const std::string& base, const std::string& relative) {
    if (isPrefixProxy(base)) return base + std::string(kOfficialRulesRepo) + relative;
    return base + relative;
}

/// Host name for error reports; falls back to the whole URL for odd input.
std::string hostOf(const std::string& url) {
    const std::string host = urlHost(url);
    return host.empty() ? utf8Truncate(url, 40) : host;
}

HttpResponse timedGet(const std::string& url,
                      const std::map<std::string, std::string>& headers,
                      int timeoutMs = kBangumiTimeoutMs) {
    HttpRequest request;
    request.method = "GET";
    request.url = url;
    request.headers = headers;
    request.timeoutMs = timeoutMs;
    request.connectTimeoutMs = kBangumiConnectTimeoutMs;
    return HttpClient::instance().send(request);
}

HttpResponse timedPostJson(const std::string& url, const json& body,
                           const std::map<std::string, std::string>& headers,
                           int timeoutMs = kBangumiTimeoutMs) {
    HttpRequest request;
    request.method = "POST";
    request.url = url;
    request.body = body.dump();
    request.bodyType = "json";
    request.headers = headers;
    request.timeoutMs = timeoutMs;
    request.connectTimeoutMs = kBangumiConnectTimeoutMs;
    return HttpClient::instance().send(request);
}

/// Extracts the items of a list endpoint that may answer a bare array, a
/// `data` array, or objects wrapping the subject under `subject`.
std::vector<BangumiItem> parseItemList(const json& document) {
    const json* list = nullptr;
    if (document.is_array()) {
        list = &document;
    } else if (document.is_object()) {
        auto data = document.find("data");
        if (data != document.end() && data->is_array()) list = &(*data);
    }
    std::vector<BangumiItem> items;
    if (list == nullptr) return items;
    for (const auto& entry : *list) {
        if (!entry.is_object()) continue;
        auto subject = entry.find("subject");
        BangumiItem item = (subject != entry.end() && subject->is_object())
                               ? BangumiItem::fromJson(*subject)
                               : BangumiItem::fromJson(entry);
        if (item.id != 0) items.push_back(item);
    }
    return items;
}

std::vector<std::vector<BangumiItem>> parseCalendarDocument(const json& document) {
    std::vector<std::vector<BangumiItem>> week(7);
    if (!document.is_object()) return week;
    for (int day = 1; day <= 7; ++day) {
        auto list = document.find(std::to_string(day));
        if (list == document.end() || !list->is_array()) continue;
        for (const auto& entry : *list) {
            if (!entry.is_object()) continue;
            auto subject = entry.find("subject");
            BangumiItem item = (subject != entry.end() && subject->is_object())
                                   ? BangumiItem::fromJson(*subject)
                                   : BangumiItem::fromJson(entry);
            if (item.id != 0) week[static_cast<size_t>(day - 1)].push_back(item);
        }
    }
    return week;
}

/// True when the calendar has at least one entry on any day.
bool calendarHasItems(const std::vector<std::vector<BangumiItem>>& week) {
    for (const auto& day : week) {
        if (!day.empty()) return true;
    }
    return false;
}

/// GETs a Bangumi endpoint and its api.kazumi.fyi twin, trying the preferred
/// side first. `mirrorPath` is the path (with query) on the mirror domain.
/// Every failed host is recorded in `report` with its error code.
HttpResponse bangumiGet(const std::string& official, const std::string& mirrorPath,
                        const std::map<std::string, std::string>& headers,
                        FetchReport* report = nullptr, bool force = false) {
    const std::string mirror = std::string(kBangumiMirror) + mirrorPath;
    std::vector<std::string> urls;
    if (preferBangumiMirror()) {
        urls = {mirror, official};
    } else {
        urls = {official, mirror};
    }
    // Skip hosts that failed in the last couple of minutes: a console network
    // that drops SYNs makes each attempt cost seconds.
    std::vector<std::string> usable;
    for (const auto& url : urls) {
        if (!force && sourceHealth().cooling(hostOf(url))) {
            Logger::instance().info("bangumi", "skip cooling host " + hostOf(url));
            if (report != nullptr) report->addFailure(hostOf(url), "近期请求失败，暂时跳过");
            continue;
        }
        usable.push_back(url);
    }
    if (usable.empty()) {
        if (report != nullptr) report->addFailure("番剧接口", "所有数据源近期均失败，稍后自动重试");
        return HttpResponse{};
    }
    HttpResponse last;
    for (const auto& url : usable) {
        last = timedGet(url, headers);
        if (last.ok()) {
            sourceHealth().ok(hostOf(url));
            if (report != nullptr && report->source.empty()) report->source = hostOf(url);
            return last;
        }
        const std::string detail = describeFailure(last);
        sourceHealth().fail(hostOf(url));
        Logger::instance().warn("bangumi", hostOf(url) + " 请求失败 " + detail + " (" + url + ")");
        if (report != nullptr) report->addFailure(hostOf(url), detail);
    }
    return last;
}

/// The wider catalogue from the mirror's popularity pages, used as the local
/// search index when neither search host answers. Cached for ten minutes.
const std::vector<BangumiItem>& mirrorCatalog() {
    static std::mutex mutex;
    static std::vector<BangumiItem> cache;
    static long long fetchedAt = 0;
    static long long lastAttempt = 0;
    std::lock_guard<std::mutex> lock(mutex);
    const long long now = nowMs();
    if (!cache.empty() && (now - fetchedAt) < 10LL * 60LL * 1000LL) return cache;
    if (lastAttempt != 0 && (now - lastAttempt) < 15LL * 1000LL) return cache;
    lastAttempt = now;
    if (sourceHealth().cooling("api.kazumi.fyi")) {
        Logger::instance().info("bangumi", "mirror catalogue skipped: host is cooling down");
        return cache;
    }

    constexpr int kPages = 4;
    std::vector<std::vector<BangumiItem>> pages(kPages);
    std::atomic<int> nextPage{0};
    std::atomic<int> succeeded{0};
    std::mutex errorMutex;
    std::string firstError;
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&]() {
            for (;;) {
                const int page = nextPage.fetch_add(1);
                if (page >= kPages) break;
                const std::string url =
                    withQuery(std::string(kBangumiMirror) + "/kazumi/v1/popular/subjects",
                              {{"limit", "100"}, {"offset", std::to_string(page * 100)}});
                const HttpResponse response = timedGet(url, bangumiHeaders(), 4000);
                if (!response.ok()) {
                    std::lock_guard<std::mutex> lock(errorMutex);
                    if (firstError.empty()) firstError = describeFailure(response);
                    continue;
                }
                const json document = parseOrNull(response.text);
                std::vector<BangumiItem> items = parseItemList(document);
                if (items.empty()) continue;
                succeeded.fetch_add(1);
                pages[static_cast<size_t>(page)] = std::move(items);
            }
        });
    }
    for (auto& worker : workers) worker.join();

    std::vector<BangumiItem> out;
    std::vector<int> seen;
    for (const auto& page : pages) {
        for (const auto& item : page) {
            if (std::find(seen.begin(), seen.end(), item.id) != seen.end()) continue;
            seen.push_back(item.id);
            out.push_back(item);
        }
    }
    if (!out.empty()) {
        cache = std::move(out);
        fetchedAt = now;
    }
    if (out.empty() && !firstError.empty()) {
        Logger::instance().warn("bangumi", "mirror catalogue unavailable: " + firstError);
    }
    Logger::instance().info("bangumi", "mirror catalogue: " + std::to_string(cache.size()) +
                                           " entries (" + std::to_string(succeeded.load()) + "/4 pages)");
    return cache;
}

/// Applies the search filter locally over a catalogue.
BangumiSearchPage searchCatalog(const std::vector<BangumiItem>& all, const SearchFilter& filter,
                                int limit, int offset) {
    BangumiSearchPage page;
    if (all.empty()) return page;

    const std::string keyword = toLower(trim(filter.keyword));
    std::vector<BangumiItem> matched;
    for (const auto& item : all) {
        if (!filter.nsfw && item.nsfw) continue;
        if (!keyword.empty()) {
            const std::string hay =
                toLower(item.displayName() + " " + item.name + " " + item.nameCn + " " +
                        item.nameOriginal);
            if (hay.find(keyword) == std::string::npos) continue;
        }
        if (!filter.tags.empty()) {
            bool allTags = true;
            for (const auto& tag : filter.tags) {
                if (std::find(item.tags.begin(), item.tags.end(), tag) == item.tags.end() &&
                    std::find(item.metaTags.begin(), item.metaTags.end(), tag) ==
                        item.metaTags.end()) {
                    allTags = false;
                    break;
                }
            }
            if (!allTags) continue;
        }
        if (!filter.weekdays.empty() &&
            std::find(filter.weekdays.begin(), filter.weekdays.end(), item.airWeekday) ==
                filter.weekdays.end()) {
            continue;
        }
        if (filter.hasDateRange && !filter.dateStart.empty() && !filter.dateEnd.empty()) {
            if (item.airDate.empty() || item.airDate < filter.dateStart ||
                item.airDate >= filter.dateEnd) {
                continue;
            }
        }
        if (filter.hasScoreRange &&
            (item.score < filter.scoreMin || item.score > filter.scoreMax)) {
            continue;
        }
        if (filter.hasRankRange) {
            if (item.rank <= 0 || item.rank < filter.rankMin || item.rank > filter.rankMax) continue;
        }
        matched.push_back(item);
    }

    if (filter.sort == "rank") {
        std::stable_sort(matched.begin(), matched.end(),
                         [](const BangumiItem& a, const BangumiItem& b) {
                             const int ra = a.rank > 0 ? a.rank : 999999;
                             const int rb = b.rank > 0 ? b.rank : 999999;
                             return ra < rb;
                         });
    } else if (filter.sort == "score") {
        std::stable_sort(matched.begin(), matched.end(),
                         [](const BangumiItem& a, const BangumiItem& b) {
                             return a.score > b.score;
                         });
    }
    // "heat" and "match" keep the popularity order the catalogue already has.

    page.rawCount = static_cast<int>(matched.size());
    for (int i = std::max(0, offset);
         i < static_cast<int>(matched.size()) && static_cast<int>(page.items.size()) < limit; ++i) {
        page.items.push_back(matched[static_cast<size_t>(i)]);
    }
    return page;
}

/// The local search index: the mirror's catalogue when the mirror answers,
/// plus the bundled snapshot so a search always matches something.
std::vector<BangumiItem> localCatalog(FetchReport* report, bool& usedMirror) {
    usedMirror = false;
    std::vector<BangumiItem> combined = OfflineData::catalog();
    const std::vector<BangumiItem>& remote = mirrorCatalog();
    if (!remote.empty()) {
        usedMirror = true;
        std::vector<int> seen;
        seen.reserve(combined.size() + remote.size());
        for (const auto& item : combined) seen.push_back(item.id);
        for (const auto& item : remote) {
            if (std::find(seen.begin(), seen.end(), item.id) != seen.end()) continue;
            seen.push_back(item.id);
            combined.push_back(item);
        }
    }
    return combined;
}

}  // namespace


void resetNetworkHealth() { sourceHealth().clear(); }

/// Pulls "2026-10-03" out of the mirror's free-form `info` field.
std::string extractAirDate(const std::string& info) {
    if (info.empty()) return "";
    const std::string full = regexCapture(info, "[0-9]{4}年[0-9]{1,2}月[0-9]{1,2}日");
    if (!full.empty()) {
        const size_t y = full.find("年");
        const size_t m = full.find("月");
        const size_t d = full.find("日");
        if (y != std::string::npos && m != std::string::npos && d != std::string::npos) {
            std::string month = full.substr(y + 3, m - y - 3);
            std::string day = full.substr(m + 3, d - m - 3);
            if (month.size() == 1) month = "0" + month;
            if (day.size() == 1) day = "0" + day;
            return full.substr(0, y) + "-" + month + "-" + day;
        }
    }
    return regexCapture(info, "[0-9]{4}-[0-9]{2}-[0-9]{2}");
}

// ------------------------------------------------------------ BangumiItem ---

BangumiItem BangumiItem::fromJson(const json& value) {
    BangumiItem item;
    if (!value.is_object()) return item;

    item.id = jsonInt(value, "id");
    item.type = jsonInt(value, "type", 2);
    item.name = jsonString(value, "name");
    // The two APIs spell the Chinese title differently.
    item.nameCn = jsonString(value, "name_cn");
    if (item.nameCn.empty()) item.nameCn = jsonString(value, "nameCN");
    if (item.nameCn.empty()) item.nameCn = item.name;
    item.nameOriginal = item.name;
    item.summary = jsonString(value, "summary");

    // `date` at the top level, or `airtime.date` on the next API.
    item.airDate = jsonString(value, "date");
    if (item.airDate.empty()) {
        auto airtime = value.find("airtime");
        if (airtime != value.end() && airtime->is_object()) {
            item.airDate = jsonString(*airtime, "date");
        }
    }
    item.airWeekday = weekdayOf(item.airDate.empty() ? "2000-11-11" : item.airDate);

    auto rating = value.find("rating");
    if (rating != value.end() && rating->is_object()) {
        item.score = std::round(jsonDouble(*rating, "score") * 10.0) / 10.0;
        item.rank = jsonInt(*rating, "rank");
    }

    auto tags = value.find("tags");
    if (tags != value.end() && tags->is_array()) {
        for (const auto& tag : *tags) {
            if (tag.is_object()) {
                const std::string name = jsonString(tag, "name");
                if (!name.empty()) item.tags.push_back(name);
            } else if (tag.is_string()) {
                item.tags.push_back(tag.get<std::string>());
            }
        }
    }
    auto metaTags = value.find("metaTags");
    if (metaTags != value.end() && metaTags->is_array()) {
        for (const auto& tag : *metaTags) {
            if (tag.is_string()) {
                const std::string name = trim(tag.get<std::string>());
                if (!name.empty()) item.metaTags.push_back(name);
            }
        }
    }

    // The mirror's popularity list carries the air date inside `info`
    // ("12话 / 2026年10月3日 / ..."), so pull it out when `date` is absent.
    if (item.airDate.empty()) item.airDate = extractAirDate(jsonString(value, "info"));
    if (item.airWeekday == 0 && !item.airDate.empty()) item.airWeekday = weekdayOf(item.airDate);

    item.imageUrl = imageOf(value);
    item.nsfw = value.contains("nsfw") && value["nsfw"].is_boolean() && value["nsfw"].get<bool>();
    item.episodeCount = jsonInt(value, "eps", jsonInt(value, "episodes", 0));
    item.platform = jsonString(value, "platform");
    return item;
}

json BangumiItem::toJson() const {
    json out = json::object();
    out["id"] = id;
    out["type"] = type;
    out["name"] = name;
    out["name_cn"] = nameCn;
    out["summary"] = summary;
    out["date"] = airDate;
    out["airWeekday"] = airWeekday;
    out["rank"] = rank;
    out["score"] = score;
    out["image"] = imageUrl;
    out["tags"] = tags;
    out["metaTags"] = metaTags;
    out["nsfw"] = nsfw;
    out["episodeCount"] = episodeCount;
    return out;
}

std::string BangumiItem::displayName() const {
    if (!nameCn.empty() && nameCn != name) return nameCn;
    if (!name.empty()) return name;
    return nameOriginal;
}

EpisodeItem EpisodeItem::fromJson(const json& value) {
    EpisodeItem item;
    if (!value.is_object()) return item;
    item.id = jsonInt(value, "id");
    item.name = jsonString(value, "name");
    item.nameCn = jsonString(value, "name_cn");
    item.sort = static_cast<int>(jsonDouble(value, "sort"));
    item.type = jsonInt(value, "type");
    item.airDate = jsonString(value, "airdate");
    item.description = jsonString(value, "desc");
    item.duration = jsonInt(value, "duration");
    return item;
}

PersonItem PersonItem::fromJson(const json& value) {
    PersonItem item;
    if (!value.is_object()) return item;
    item.id = jsonInt(value, "id");
    item.name = jsonString(value, "name");
    item.nameCn = jsonString(value, "name_cn");
    item.relation = jsonString(value, "relation");
    item.career = jsonString(value, "career");
    item.summary = jsonString(value, "summary");

    // A character entry nests the person under `images`; a staff entry does too.
    auto images = value.find("images");
    if (images != value.end() && images->is_object()) {
        for (const char* key : {"large", "medium", "small", "grid"}) {
            auto it = images->find(key);
            if (it != images->end() && it->is_string() && !it->get<std::string>().empty()) {
                std::string url = it->get<std::string>();
                item.imageUrl = startsWith(url, "http://") ? "https://" + url.substr(7) : url;
                break;
            }
        }
    }
    if (item.imageUrl.empty()) item.imageUrl = jsonString(value, "image");
    return item;
}

CommentItem CommentItem::fromJson(const json& value) {
    CommentItem item;
    if (!value.is_object()) return item;
    item.id = jsonInt(value, "id");
    item.content = jsonString(value, "content");
    item.score = jsonDouble(value, "score");
    item.timestamp = static_cast<long long>(jsonDouble(value, "updatedAt",
                                                       jsonDouble(value, "timestamp", 0)));

    auto user = value.find("user");
    if (user != value.end() && user->is_object()) {
        item.userName = jsonString(*user, "nickname");
        if (item.userName.empty()) item.userName = jsonString(*user, "username");
        auto avatar = user->find("avatar");
        if (avatar != user->end() && avatar->is_object()) {
            for (const char* key : {"large", "medium", "small"}) {
                auto it = avatar->find(key);
                if (it != avatar->end() && it->is_string()) {
                    item.userAvatar = it->get<std::string>();
                    break;
                }
            }
        }
    }
    return item;
}

// ---------------------------------------------------------- SearchFilter ---

bool SearchFilter::hasAdvancedFilters() const {
    return !tags.empty() || sort != "heat" || !season.empty() || hasDateRange || hasRankRange ||
           hasScoreRange || !weekdays.empty();
}

json SearchFilter::toRequestBody(int limit, int offset) const {
    // A rank filter is mandatory; sorting by rank without one is what the
    // official API expects for a "by ranking" list.
    json rankFilter = json::array();
    if (hasRankRange) {
        if (rankMin > 0) rankFilter.push_back(">=" + std::to_string(rankMin));
        if (rankMax > 0) rankFilter.push_back("<=" + std::to_string(rankMax));
    } else if (sort == "rank") {
        rankFilter.push_back(">0");
        rankFilter.push_back("<=99999");
    } else {
        rankFilter.push_back(">=0");
        rankFilter.push_back("<=99999");
    }

    json filter = json::object();
    filter["type"] = json::array({2});
    filter["tag"] = tags;
    filter["rank"] = rankFilter;
    filter["nsfw"] = nsfw;

    if (hasDateRange && !dateStart.empty() && !dateEnd.empty()) {
        filter["air_date"] = json::array({">=" + dateStart, "<" + dateEnd});
    } else if (!season.empty()) {
        std::string start, end;
        if (seasonRange(season, start, end)) {
            filter["air_date"] = json::array({">=" + start, "<" + end});
        }
    }
    if (hasScoreRange) {
        json rating = json::array();
        rating.push_back(">=" + formatDouble(scoreMin, 1));
        rating.push_back("<=" + formatDouble(scoreMax, 1));
        filter["rating"] = rating;
    }
    if (!weekdays.empty()) {
        std::vector<int> sorted = weekdays;
        std::sort(sorted.begin(), sorted.end());
        sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
        filter["air_weekday"] = sorted;
    }

    json body = json::object();
    body["keyword"] = keyword;
    body["sort"] = sort;
    body["filter"] = filter;
    return body;
}

std::string SearchFilter::summary() const {
    std::vector<std::string> parts;
    for (const auto& tag : tags) parts.push_back(tag);
    if (!season.empty()) parts.push_back(season);
    if (season.empty() && hasDateRange) parts.push_back(dateStart + " ~ " + dateEnd);
    if (hasScoreRange) {
        parts.push_back("评分 " + formatDouble(scoreMin, 1) + ".." + formatDouble(scoreMax, 1));
    }
    if (hasRankRange) parts.push_back("排名 " + std::to_string(rankMin) + ".." + std::to_string(rankMax));
    if (!weekdays.empty()) parts.push_back("已选 " + std::to_string(weekdays.size()) + " 天");
    return join(parts, " · ");
}

// ------------------------------------------------------------- FetchReport ---

void FetchReport::addFailure(const std::string& sourceName, const std::string& detail) {
    if (detail.empty()) return;
    const std::string line = sourceName.empty() ? detail : sourceName + "：" + detail;
    if (std::find(failures.begin(), failures.end(), line) == failures.end()) {
        failures.push_back(line);
    }
}

std::string FetchReport::failureText() const { return join(failures, "；"); }

// -------------------------------------------------------------- BangumiApi ---

BangumiApi& BangumiApi::instance() {
    static BangumiApi api;
    return api;
}

bool BangumiApi::hasToken() const {
    return !trim(Settings::instance().getString(settings::kBangumiToken)).empty();
}

void BangumiApi::setToken(const std::string& token) {
    Settings::instance().setString(settings::kBangumiToken, trim(token));
    Settings::instance().save();
}

std::string BangumiApi::accelerateImage(const std::string& url) {
    if (url.empty()) return url;
    const std::string mode = Settings::instance().getString(settings::kImageAcceleration, "direct");
    if (mode != "mirror") return url;

    // The image mirror Kazumi uses: a query parameter carries the original.
    const std::string host = urlHost(url);
    if (host != "lain.bgm.tv" && host != "api.bgm.tv") return url;
    const std::string withoutScheme = url.substr(url.find("://") + 3);
    return "https://wsrv.nl/?url=" + urlEncode(withoutScheme);
}

std::vector<std::vector<BangumiItem>> BangumiApi::calendar(FetchReport* report) {
    std::vector<std::vector<BangumiItem>> week(7);
    FetchReport local;
    FetchReport* rep = report != nullptr ? report : &local;

    struct Outcome {
        bool ok = false;
        bool skipped = false;
        std::vector<std::vector<BangumiItem>> week;
        std::string failure;
        std::string skipDetail;
    };
    auto fetch = [](const std::string& url, const std::string& host, const char* mirrorRole) -> Outcome {
        Outcome out;
        if (sourceHealth().cooling(host)) {
            out.skipped = true;
            out.skipDetail = "近期请求失败，暂时跳过";
            return out;
        }
        const HttpResponse response = timedGet(url, bangumiHeaders(), 5000);
        if (!response.ok()) {
            out.failure = describeFailure(response);
            sourceHealth().fail(host);
            Logger::instance().warn("bangumi", std::string("calendar failed on ") + host + ": " +
                                                 out.failure);
            return out;
        }
        auto parsed = parseCalendarDocument(parseOrNull(response.text));
        if (!calendarHasItems(parsed)) {
            out.failure = "返回内容无法解析";
            return out;
        }
        sourceHealth().ok(host);
        for (auto& day : parsed) OfflineData::applyLocalCovers(day);
        out.ok = true;
        out.week = std::move(parsed);
        (void)mirrorRole;
        return out;
    };

    const std::string mirrorUrl = std::string(kBangumiMirror) + "/p1/calendar";
    const std::string officialUrl = std::string(kBangumiNext) + "/p1/calendar";
    Outcome mirror, official;
    std::thread mirrorThread([&]() { mirror = fetch(mirrorUrl, "api.kazumi.fyi", "mirror"); });
    std::thread officialThread([&]() { official = fetch(officialUrl, "next.bgm.tv", "official"); });
    mirrorThread.join();
    officialThread.join();

    const bool mirrorFirst = preferBangumiMirror();
    Outcome* first = mirrorFirst ? &mirror : &official;
    Outcome* second = mirrorFirst ? &official : &mirror;
    const std::string firstName = mirrorFirst ? "api.kazumi.fyi" : "next.bgm.tv";
    const std::string secondName = mirrorFirst ? "next.bgm.tv" : "api.kazumi.fyi";
    if (first->ok) {
        rep->source = firstName;
        return first->week;
    }
    if (second->ok) {
        rep->source = secondName;
        return second->week;
    }
    for (size_t i = 0; i < 2; ++i) {
        Outcome* outcome = i == 0 ? first : second;
        const std::string& name = i == 0 ? firstName : secondName;
        if (outcome->skipped) rep->addFailure(name, outcome->skipDetail);
        else if (!outcome->failure.empty()) rep->addFailure(name, outcome->failure);
    }

    // No network host answered: fall back to the bundled weekly snapshot.
    std::vector<std::vector<BangumiItem>> offline = OfflineData::calendar();
    if (calendarHasItems(offline)) {
        rep->offline = true;
        rep->source = "离线数据 " + OfflineData::generatedAt();
        Logger::instance().info("bangumi", "calendar: using offline snapshot " + OfflineData::generatedAt());
        return offline;
    }
    Logger::instance().warn("bangumi", "calendar failed: " + rep->failureText());
    return week;
}

std::vector<std::vector<BangumiItem>> BangumiApi::calendarBySeason(const std::string& season,
                                                                    FetchReport* report) {
    std::vector<std::vector<BangumiItem>> week(7);
    FetchReport local;
    FetchReport* rep = report != nullptr ? report : &local;
    std::string start, end;
    if (!seasonRange(season, start, end)) return week;

    // The mirror caches the season calendar, so it answers even when the
    // official search host is unreachable.
    {
        const std::string url =
            withQuery(std::string(kBangumiMirror) + "/kazumi/v1/calendar/season",
                      {{"start", start}, {"end", end}});
        if (sourceHealth().cooling("api.kazumi.fyi")) {
            rep->addFailure("api.kazumi.fyi（季度时间表）", "近期请求失败，暂时跳过");
        } else {
            const HttpResponse response = timedGet(url, bangumiHeaders());
            if (response.ok()) {
                const json document = parseOrNull(response.text);
                auto parsed = parseCalendarDocument(document);
                if (calendarHasItems(parsed)) {
                    sourceHealth().ok("api.kazumi.fyi");
                    for (auto& day : parsed) OfflineData::applyLocalCovers(day);
                    rep->source = "镜像 api.kazumi.fyi";
                    return parsed;
                }
                rep->addFailure("api.kazumi.fyi（季度时间表）", "返回内容无法解析");
            } else {
                const std::string detail = describeFailure(response);
                sourceHealth().fail("api.kazumi.fyi");
                Logger::instance().warn("bangumi", "season calendar failed on api.kazumi.fyi: " + detail);
                rep->addFailure("api.kazumi.fyi（季度时间表）", detail);
            }
        }
    }

    // The official fallback: search the season, then split by weekday.
    SearchFilter filter;
    filter.keyword = "";
    filter.sort = "rank";
    filter.tags = {"日本"};
    filter.hasDateRange = true;
    filter.dateStart = start;
    filter.dateEnd = end;
    filter.hasRankRange = true;
    filter.rankMin = 0;
    filter.rankMax = 99999;
    filter.nsfw = true;

    const BangumiSearchPage page = search(filter, 100, 0, rep);
    for (const auto& item : page.items) {
        if (item.airWeekday >= 1 && item.airWeekday <= 7) {
            week[static_cast<size_t>(item.airWeekday - 1)].push_back(item);
        } else if (!item.airDate.empty()) {
            const int weekday = weekdayOf(item.airDate);
            if (weekday >= 1 && weekday <= 7) {
                week[static_cast<size_t>(weekday - 1)].push_back(item);
            }
        }
    }
    if (calendarHasItems(week)) return week;

    // Current season and still nothing: use the bundled weekly snapshot.
    if (season == seasonOf(nowMs())) {
        auto offline = OfflineData::calendar();
        if (calendarHasItems(offline)) {
            rep->offline = true;
            rep->source = "离线数据 " + OfflineData::generatedAt();
            return offline;
        }
    }
    Logger::instance().warn("bangumi", "season calendar failed: " + rep->failureText());
    return week;
}

PopularResult BangumiApi::popular(const std::string& tag, int limit, int offset, bool force) {
    PopularResult result;
    FetchReport& rep = result.report;

    if (force) sourceHealth().clear();

    struct Attempt {
        bool ok = false;
        bool ran = false;
        bool skipped = false;
        std::vector<BangumiItem> items;
        std::string source;
        std::string failure;
        std::string skipDetail;
    };

    // 1) Kazumi's cached popularity mirror - the home page's native source.
    auto runMirror = [&]() -> Attempt {
        Attempt out;
        if (!force && sourceHealth().cooling("api.kazumi.fyi")) {
            out.skipped = true;
            out.skipDetail = "近期请求失败，暂时跳过";
            return out;
        }
        out.ran = true;
        std::map<std::string, std::string> query;
        if (!tag.empty()) query["tag"] = tag;
        query["limit"] = std::to_string(limit);
        query["offset"] = std::to_string(offset);
        const std::string url =
            withQuery(std::string(kBangumiMirror) + "/kazumi/v1/popular/subjects", query);
        const HttpResponse response = timedGet(url, bangumiHeaders(), 5000);
        if (!response.ok()) {
            out.failure = describeFailure(response);
            sourceHealth().fail("api.kazumi.fyi");
            Logger::instance().warn("bangumi", "popular mirror failed: " + out.failure + " (" + url + ")");
            return out;
        }
        std::vector<BangumiItem> items = parseItemList(parseOrNull(response.text));
        if (items.empty()) {
            out.failure = "返回空列表";
            return out;
        }
        sourceHealth().ok("api.kazumi.fyi");
        OfflineData::applyLocalCovers(items);
        out.ok = true;
        out.items = std::move(items);
        out.source = "镜像 api.kazumi.fyi";
        return out;
    };

    // 2) Official trending list (anime only, no tag parameter).
    auto runNext = [&]() -> Attempt {
        Attempt out;
        if (!tag.empty()) return out;  // tags only exist on the mirror
        if (!force && sourceHealth().cooling("next.bgm.tv")) {
            out.skipped = true;
            out.skipDetail = "近期请求失败，暂时跳过";
            return out;
        }
        out.ran = true;
        const std::string url = withQuery(
            std::string(kBangumiNext) + "/p1/trending/subjects",
            {{"type", "2"}, {"limit", std::to_string(limit)}, {"offset", std::to_string(offset)}});
        const HttpResponse response = timedGet(url, bangumiHeaders(), 5000);
        if (!response.ok()) {
            out.failure = describeFailure(response);
            sourceHealth().fail("next.bgm.tv");
            Logger::instance().warn("bangumi", "popular next.bgm.tv failed: " + out.failure);
            return out;
        }
        std::vector<BangumiItem> items = parseItemList(parseOrNull(response.text));
        if (items.empty()) {
            out.failure = "返回空列表";
            return out;
        }
        sourceHealth().ok("next.bgm.tv");
        OfflineData::applyLocalCovers(items);
        out.ok = true;
        out.items = std::move(items);
        out.source = "官方 next.bgm.tv";
        return out;
    };

    // 3) Official v0 search sorted by rank - what Kazumi falls back to.
    auto runSearch = [&]() -> Attempt {
        Attempt out;
        if (!force && sourceHealth().cooling("api.bgm.tv")) {
            out.skipped = true;
            out.skipDetail = "近期请求失败，暂时跳过";
            return out;
        }
        out.ran = true;
        SearchFilter filter;
        filter.keyword = "";
        filter.sort = "rank";
        filter.tags = {tag.empty() ? "日本" : tag};
        filter.hasRankRange = true;
        filter.rankMin = 0;
        filter.rankMax = 99999;
        filter.nsfw = false;
        const std::string url = withQuery(std::string(kBangumiApi) + "/v0/search/subjects",
                                          {{"limit", std::to_string(limit)},
                                           {"offset", std::to_string(offset)}});
        const HttpResponse response = timedPostJson(url, filter.toRequestBody(limit, offset),
                                                    bangumiHeaders(), 5500);
        if (!response.ok()) {
            out.failure = describeFailure(response);
            sourceHealth().fail("api.bgm.tv");
            Logger::instance().warn("bangumi", "popular api.bgm.tv search failed: " + out.failure);
            return out;
        }
        std::vector<BangumiItem> items = parseItemList(parseOrNull(response.text));
        if (items.empty()) {
            out.failure = "返回空列表";
            return out;
        }
        sourceHealth().ok("api.bgm.tv");
        OfflineData::applyLocalCovers(items);
        out.ok = true;
        out.items = std::move(items);
        out.source = "官方 api.bgm.tv 排行";
        return out;
    };

    // All three sources are tried at the same time, so a page never waits for
    // a slow host before asking the next one; the preferred order only decides
    // which successful answer is shown. Worst case is the slowest timeout (5.5 s).
    Attempt mirror, next, search;
    std::thread mirrorThread([&]() { mirror = runMirror(); });
    std::thread nextThread([&]() { next = runNext(); });
    std::thread searchThread([&]() { search = runSearch(); });
    mirrorThread.join();
    nextThread.join();
    searchThread.join();

    std::vector<Attempt*> order;
    if (preferBangumiMirror()) {
        order = {&mirror, &next, &search};
    } else {
        order = {&next, &search, &mirror};
    }
    const char* labels[3] = {"api.kazumi.fyi", "next.bgm.tv", "api.bgm.tv"};
    for (int i = 0; i < 3; ++i) {
        Attempt* attempt = order[static_cast<size_t>(i)];
        if (attempt->ok) {
            result.items = attempt->items;
            rep.source = attempt->source;
            break;
        }
    }
    if (!result.items.empty()) return result;

    for (int i = 0; i < 3; ++i) {
        Attempt* attempt = order[static_cast<size_t>(i)];
        if (attempt->ok) continue;
        if (attempt->skipped) {
            rep.addFailure(labels[i], attempt->skipDetail);
        } else if (attempt->ran && !attempt->failure.empty()) {
            rep.addFailure(labels[i], attempt->failure);
        }
    }

    // 4) The bundled snapshot: the home page still has content offline.
    std::vector<BangumiItem> offline = OfflineData::popular(tag, limit, offset);
    if (!offline.empty()) {
        result.items = std::move(offline);
        rep.offline = true;
        rep.source = "离线数据 " + OfflineData::generatedAt();
        Logger::instance().info("bangumi", "popular: using offline snapshot; " + rep.failureText());
        return result;
    }
    if (rep.failures.empty()) rep.addFailure("热门列表", "没有可用数据源");
    Logger::instance().warn("bangumi", "popular failed: " + rep.failureText());
    return result;
}

std::vector<BangumiItem> BangumiApi::trends(int limit, int offset, int type,
                                            FetchReport* report) {
    (void)type;  // the mirror list is anime-only, type 2
    PopularResult result = popular("", limit, offset);
    if (report != nullptr) *report = result.report;
    return result.items;
}

std::vector<BangumiItem> BangumiApi::mirrorPopular(const std::string& tag, int limit, int offset) {
    std::map<std::string, std::string> query;
    if (!tag.empty()) query["tag"] = tag;
    query["limit"] = std::to_string(limit);
    query["offset"] = std::to_string(offset);

    const std::string url =
        withQuery(std::string(kBangumiMirror) + "/kazumi/v1/popular/subjects", query);
    const HttpResponse response = timedGet(url, bangumiHeaders());
    if (!response.ok()) {
        Logger::instance().warn("bangumi", "mirrorPopular failed: " + describeFailure(response));
        return {};
    }
    return parseItemList(parseOrNull(response.text));
}

std::vector<BangumiItem> BangumiApi::byTag(const std::string& tag, int rank) {
    SearchFilter filter;
    filter.keyword = "";
    filter.sort = "rank";
    filter.tags = {tag.empty() ? "日本" : tag};
    filter.hasRankRange = true;
    filter.rankMin = rank;
    filter.rankMax = tag.empty() ? 1050 : 99999;
    filter.nsfw = false;
    return search(filter, 100, 0).items;
}

BangumiSearchPage BangumiApi::search(const SearchFilter& filter, int limit, int offset,
                                     FetchReport* report) {
    FetchReport local;
    FetchReport* rep = report != nullptr ? report : &local;
    const json body = filter.toRequestBody(limit, offset);

    struct Attempt {
        int kind = 0;  // 0 official, 1 mirror, 2 local
        bool ok = false;
        bool ran = false;
        bool skipped = false;
        std::string failure;
        std::string skipDetail;
        std::string source;
        BangumiSearchPage page;
    };

    auto runOfficial = [&]() -> Attempt {
        Attempt out;
        out.kind = 0;
        if (sourceHealth().cooling("api.bgm.tv")) {
            out.skipped = true;
            out.skipDetail = "近期请求失败，暂时跳过";
            return out;
        }
        out.ran = true;
        const std::string url = withQuery(std::string(kBangumiApi) + "/v0/search/subjects",
                                          {{"limit", std::to_string(limit)},
                                           {"offset", std::to_string(offset)}});
        const HttpResponse response = timedPostJson(url, body, bangumiHeaders(), 5500);
        if (!response.ok()) {
            out.failure = describeFailure(response);
            sourceHealth().fail("api.bgm.tv");
            Logger::instance().warn("bangumi", "search failed on api.bgm.tv: " + out.failure);
            return out;
        }
        const json document = parseOrNull(response.text);
        auto data = document.find("data");
        if (data == document.end() || !data->is_array()) {
            out.failure = "返回内容无法解析";
            return out;
        }
        out.page.rawCount = jsonInt(document, "total", 0);
        for (const auto& entry : *data) {
            if (entry.is_object()) out.page.items.push_back(BangumiItem::fromJson(entry));
        }
        sourceHealth().ok("api.bgm.tv");
        OfflineData::applyLocalCovers(out.page.items);
        out.ok = true;
        out.source = "官方 api.bgm.tv";
        return out;
    };

    auto runMirror = [&]() -> Attempt {
        Attempt out;
        out.kind = 1;
        if (sourceHealth().cooling("api.kazumi.fyi")) {
            out.skipped = true;
            out.skipDetail = "近期请求失败，暂时跳过";
            return out;
        }
        out.ran = true;
        const std::string url = withQuery(std::string(kBangumiMirror) + "/v0/search/subjects",
                                          {{"limit", std::to_string(limit)},
                                           {"offset", std::to_string(offset)}});
        const HttpResponse response = timedPostJson(url, body, bangumiHeaders(), 4000);
        if (!response.ok()) {
            out.failure = describeFailure(response);
            sourceHealth().fail("api.kazumi.fyi");
            Logger::instance().warn("bangumi", "search failed on api.kazumi.fyi: " + out.failure);
            return out;
        }
        const json document = parseOrNull(response.text);
        auto data = document.find("data");
        if (data == document.end() || !data->is_array() || data->empty()) {
            out.failure = "HTTP " + std::to_string(response.status) + "（搜索接口需要客户端签名）";
            return out;
        }
        out.page.rawCount = jsonInt(document, "total", 0);
        for (const auto& entry : *data) {
            if (entry.is_object()) out.page.items.push_back(BangumiItem::fromJson(entry));
        }
        sourceHealth().ok("api.kazumi.fyi");
        OfflineData::applyLocalCovers(out.page.items);
        out.ok = true;
        out.source = "镜像 api.kazumi.fyi";
        return out;
    };

    auto runLocal = [&]() -> Attempt {
        Attempt out;
        out.kind = 2;
        out.ran = true;
        bool usedMirror = false;
        std::vector<BangumiItem> catalog = localCatalog(nullptr, usedMirror);
        out.page = searchCatalog(catalog, filter, limit, offset);
        OfflineData::applyLocalCovers(out.page.items);
        out.ok = true;
        out.source = usedMirror ? "本地目录（镜像 + 离线数据）"
                                : ("本地目录（离线数据 " + OfflineData::generatedAt() + "）");
        return out;
    };

    // All three run together: a dead official host does not delay the local
    // index behind a long wait, and the whole page finishes in about the
    // slowest single timeout.
    Attempt official, mirror, localAttempt;
    std::thread officialThread([&]() { official = runOfficial(); });
    std::thread mirrorThread([&]() { mirror = runMirror(); });
    std::thread localThread([&]() { localAttempt = runLocal(); });
    officialThread.join();
    mirrorThread.join();
    localThread.join();

    Attempt* chosen = official.ok ? &official : (mirror.ok ? &mirror : &localAttempt);
    if (chosen == &localAttempt) {
        // Local results come with the failures of the remote search attempts.
        if (official.skipped) rep->addFailure("api.bgm.tv", official.skipDetail);
        else if (official.ran && !official.failure.empty()) rep->addFailure("api.bgm.tv", official.failure);
        if (mirror.skipped) rep->addFailure("api.kazumi.fyi（搜索）", mirror.skipDetail);
        else if (mirror.ran && !mirror.failure.empty()) rep->addFailure("api.kazumi.fyi（搜索）", mirror.failure);
    }
    rep->source = chosen->source;
    BangumiSearchPage page = std::move(chosen->page);
    Logger::instance().info("bangumi", "search: " + std::to_string(page.rawCount) + " matches via " +
                                           rep->source + "; " + rep->failureText());
    return page;
}

bool BangumiApi::subject(int id, BangumiItem& out, FetchReport* report) {
    if (id <= 0) return false;
    // The official API serves the full subject at /v0/subjects/{id}; the
    // Kazumi mirror exposes the same payload under /p1/subjects/{id}. Using
    // /v0 there answers 404, which used to send every detail page to the
    // offline snapshot (and that snapshot carries no synopsis).
    const std::string officialPath = "/v0/subjects/" + std::to_string(id);
    const std::string mirrorPath = "/p1/subjects/" + std::to_string(id);
    // Detail pages are opened on demand, so try both hosts even if a search
    // endpoint put one of them into the short cooldown: a 401 on /search does
    // not mean /p1/subjects is broken.
    const HttpResponse response = bangumiGet(std::string(kBangumiApi) + officialPath, mirrorPath,
                                             bangumiHeaders(), report, true);
    if (response.ok()) {
        const json document = parseOrNull(response.text);
        if (document.is_object()) {
            BangumiItem fetched = BangumiItem::fromJson(document);
            if (fetched.id != 0) {
                // The mirror's compact subject omits `eps`; keep the episode
                // count the list already knew about when that happens.
                if (fetched.episodeCount <= 0) fetched.episodeCount = out.episodeCount;
                out = std::move(fetched);
                if (report != nullptr) report->source = hostOf(response.finalUrl.empty()
                                                                   ? std::string(kBangumiMirror)
                                                                   : response.finalUrl);
                return true;
            }
        }
    }
    // Offline lookup from the bundled snapshot.
    for (const auto& item : OfflineData::catalog()) {
        if (item.id == id) {
            out = item;
            if (report != nullptr) {
                report->offline = true;
                report->source = "离线数据 " + OfflineData::generatedAt();
            }
            return true;
        }
    }
    return false;
}

std::vector<EpisodeItem> BangumiApi::episodes(int subjectId) {
    std::vector<EpisodeItem> items;
    const std::map<std::string, std::string> query = {
        {"subject_id", std::to_string(subjectId)}, {"limit", "100"}, {"offset", "0"}};
    const std::string url = withQuery(std::string(kBangumiApi) + "/v0/episodes", query);
    const std::string mirrorPath = withQuery("/v0/episodes", query);
    const HttpResponse response = bangumiGet(url, mirrorPath, bangumiHeaders());
    if (!response.ok()) {
        Logger::instance().warn("bangumi", "episodes failed: " + describeFailure(response));
        return items;
    }
    const json document = parseOrNull(response.text);
    auto data = document.find("data");
    if (data == document.end() || !data->is_array()) return items;
    for (const auto& entry : *data) items.push_back(EpisodeItem::fromJson(entry));
    return items;
}

std::vector<PersonItem> BangumiApi::characters(int subjectId) {
    std::vector<PersonItem> items;
    const std::string path = "/v0/subjects/" + std::to_string(subjectId) + "/characters";
    const HttpResponse response =
        bangumiGet(std::string(kBangumiApi) + path, path, bangumiHeaders());
    if (!response.ok()) return items;
    const json document = parseOrNull(response.text);
    if (!document.is_array()) return items;
    for (const auto& entry : document) {
        // The endpoint nests the character under `character`.
        auto character = entry.find("character");
        if (character != entry.end() && character->is_object()) {
            PersonItem item = PersonItem::fromJson(*character);
            item.relation = jsonString(entry, "relation");
            items.push_back(item);
        }
    }
    return items;
}

std::vector<PersonItem> BangumiApi::staff(int subjectId) {
    std::vector<PersonItem> items;
    const std::string path = "/v0/subjects/" + std::to_string(subjectId) + "/persons";
    const HttpResponse response =
        bangumiGet(std::string(kBangumiApi) + path, path, bangumiHeaders());
    if (!response.ok()) return items;
    const json document = parseOrNull(response.text);
    if (!document.is_array()) return items;
    for (const auto& entry : document) {
        auto person = entry.find("person");
        if (person != entry.end() && person->is_object()) {
            PersonItem item = PersonItem::fromJson(*person);
            item.relation = jsonString(entry, "relation");
            item.career = jsonString(entry, "career");
            items.push_back(item);
        }
    }
    return items;
}

std::vector<CommentItem> BangumiApi::comments(int subjectId, int limit, int offset) {
    std::vector<CommentItem> items;
    const std::map<std::string, std::string> query = {{"limit", std::to_string(limit)},
                                                         {"offset", std::to_string(offset)}};
    const std::string path = "/p1/subjects/" + std::to_string(subjectId) + "/comments";
    const std::string url =
        withQuery(std::string(kBangumiNext) + path, query);
    const HttpResponse response = bangumiGet(url, withQuery(path, query), bangumiHeaders());
    if (!response.ok()) return items;
    const json document = parseOrNull(response.text);
    auto data = document.find("data");
    if (data == document.end() || !data->is_array()) return items;
    for (const auto& entry : *data) items.push_back(CommentItem::fromJson(entry));
    return items;
}

std::vector<BangumiItem> BangumiApi::relations(int subjectId) {
    std::vector<BangumiItem> items;
    const std::string path = "/v0/subjects/" + std::to_string(subjectId) + "/subjects";
    const HttpResponse response =
        bangumiGet(std::string(kBangumiApi) + path, path, bangumiHeaders());
    if (!response.ok()) return items;
    const json document = parseOrNull(response.text);
    if (!document.is_array()) return items;
    for (const auto& entry : document) {
        // Only anime relations are interesting here.
        if (jsonInt(entry, "type", 2) != 2) continue;
        items.push_back(BangumiItem::fromJson(entry));
    }
    return items;
}

std::string BangumiApi::currentUser() {
    const std::string token = trim(Settings::instance().getString(settings::kBangumiToken));
    if (token.empty()) return "";

    std::map<std::string, std::string> headers = bangumiHeaders();
    headers["authorization"] = "Bearer " + token;
    const HttpResponse response =
        HttpClient::instance().get(std::string(kBangumiApi) + "/v0/me", headers);
    if (!response.ok()) return "";
    const json document = parseOrNull(response.text);
    const std::string name = jsonString(document, "username");
    if (!name.empty()) Logger::instance().info("bangumi", "signed in as " + name);
    return name;
}

std::vector<BangumiItem> BangumiApi::userCollections(const std::string& userName, int limit,
                                                     int offset) {
    std::vector<BangumiItem> items;
    if (userName.empty()) return items;

    std::map<std::string, std::string> headers = bangumiHeaders();
    const std::string token = trim(Settings::instance().getString(settings::kBangumiToken));
    if (!token.empty()) headers["authorization"] = "Bearer " + token;

    const std::string url =
        withQuery(std::string(kBangumiApi) + "/v0/users/" + urlEncodePath(userName) + "/collections",
                  {{"subject_type", "2"},
                   {"limit", std::to_string(limit)},
                   {"offset", std::to_string(offset)}});
    const HttpResponse response = HttpClient::instance().get(url, headers);
    if (!response.ok()) return items;

    const json document = parseOrNull(response.text);
    auto data = document.find("data");
    if (data == document.end() || !data->is_array()) return items;
    for (const auto& entry : *data) {
        auto subject = entry.find("subject");
        if (subject != entry.end() && subject->is_object()) {
            items.push_back(BangumiItem::fromJson(*subject));
        }
    }
    return items;
}

bool BangumiApi::setCollection(int subjectId, const std::string& status, int score,
                               const std::string& comment) {
    const std::string token = trim(Settings::instance().getString(settings::kBangumiToken));
    if (token.empty() || subjectId <= 0) return false;

    std::map<std::string, std::string> headers = bangumiHeaders();
    headers["authorization"] = "Bearer " + token;

    json body = json::object();
    body["type"] = status;  // "wish" | "collect" | "do" | "on_hold" | "dropped"
    if (score > 0) body["rate"] = score;
    if (!comment.empty()) body["comment"] = comment;

    HttpRequest request;
    request.method = "POST";
    request.url = std::string(kBangumiApi) + "/v0/users/-/collections/" + std::to_string(subjectId);
    request.body = body.dump();
    request.bodyType = "json";
    request.headers = headers;
    const HttpResponse response = HttpClient::instance().send(request);
    return response.error.empty() && response.status >= 200 && response.status < 300;
}

// ---------------------------------------------------------------- danmaku ---

DanmakuEntry DanmakuEntry::fromJson(const json& value) {
    DanmakuEntry entry;
    if (!value.is_object()) return entry;
    entry.message = jsonString(value, "m");

    // `p` is "time,type,color,source".
    const std::string p = jsonString(value, "p");
    const std::vector<std::string> parts = split(p, ',');
    if (parts.size() >= 1) entry.time = parseDouble(parts[0]);
    if (parts.size() >= 2) entry.type = parseInt(parts[1], 1);
    if (parts.size() >= 3) entry.color = parseInt(parts[2], 0xFFFFFF);
    if (parts.size() >= 4) entry.source = parts[3];
    return entry;
}

json DanmakuEntry::toJson() const {
    json out = json::object();
    out["m"] = message;
    out["p"] = formatDouble(time, 3) + "," + std::to_string(type) + "," + std::to_string(color) +
               "," + source;
    return out;
}

DanmakuEpisode DanmakuEpisode::fromJson(const json& value) {
    DanmakuEpisode episode;
    if (!value.is_object()) return episode;
    episode.episodeId = jsonInt(value, "episodeId");
    episode.episodeTitle = jsonString(value, "episodeTitle");
    episode.episodeNumber = static_cast<int>(jsonDouble(value, "episodeNumber"));
    return episode;
}

DanmakuBangumi DanmakuBangumi::fromJson(const json& value) {
    DanmakuBangumi bangumi;
    if (!value.is_object()) return bangumi;
    bangumi.bangumiId = jsonInt(value, "bangumiId");
    bangumi.title = jsonString(value, "animeTitle");
    if (bangumi.title.empty()) bangumi.title = jsonString(value, "title");

    auto episodes = value.find("episodes");
    if (episodes != value.end() && episodes->is_array()) {
        for (const auto& entry : *episodes) bangumi.episodes.push_back(DanmakuEpisode::fromJson(entry));
    }
    return bangumi;
}

DanmakuApi& DanmakuApi::instance() {
    static DanmakuApi api;
    return api;
}

int DanmakuApi::bangumiIdForBgm(int bgmId) {
    if (bgmId <= 0) return 0;
    const HttpResponse response = HttpClient::instance().get(
        std::string(kDanDanApi) + "/api/v2/bangumi/bgmtv/" + std::to_string(bgmId));
    if (!response.ok()) return 0;
    const json document = parseOrNull(response.text);
    return jsonInt(document, "bangumiId");
}

DanmakuBangumi DanmakuApi::bangumi(int danDanBangumiId) {
    DanmakuBangumi result;
    if (danDanBangumiId <= 0) return result;
    const HttpResponse response = HttpClient::instance().get(
        std::string(kDanDanApi) + "/api/v2/bangumi/" + std::to_string(danDanBangumiId));
    if (!response.ok()) return result;
    return DanmakuBangumi::fromJson(parseOrNull(response.text));
}

DanmakuSearchResult DanmakuApi::search(const std::string& title) {
    DanmakuSearchResult result;
    if (trim(title).empty()) return result;
    // The v2 episode search avoids the anime search's 25-result cap.
    const std::string url = withQuery(std::string(kDanDanApi) + "/api/v2/search/episodes",
                                      {{"anime", title}, {"v2", "true"}});
    const HttpResponse response = HttpClient::instance().get(url);
    if (!response.ok()) return result;
    const json document = parseOrNull(response.text);
    auto animes = document.find("animes");
    if (animes == document.end() || !animes->is_array()) return result;
    for (const auto& entry : *animes) result.animes.push_back(DanmakuBangumi::fromJson(entry));
    return result;
}

std::vector<DanmakuEntry> DanmakuApi::byEpisodeId(int episodeId) {
    std::vector<DanmakuEntry> entries;
    if (episodeId <= 0) return entries;

    const int conversion =
        Settings::instance().getInt(settings::kDanmakuChConvert, 0);
    const std::string url =
        withQuery(std::string(kDanDanApi) + "/api/v2/comment/" + std::to_string(episodeId),
                  {{"withRelated", "true"}, {"chConvert", std::to_string(conversion)}});
    const HttpResponse response = HttpClient::instance().get(url);
    if (!response.ok()) {
        Logger::instance().warn("danmaku", "fetch failed: " + response.errorSummary());
        return entries;
    }
    const json document = parseOrNull(response.text);
    auto comments = document.find("comments");
    if (comments == document.end() || !comments->is_array()) return entries;
    for (const auto& entry : *comments) entries.push_back(DanmakuEntry::fromJson(entry));
    return entries;
}

std::vector<DanmakuEntry> DanmakuApi::byAutoMatch(int danDanBangumiId, int episode) {
    if (danDanBangumiId <= 0) return {};
    // The automatic match relies on an undocumented episode id convention:
    // the bangumi id followed by a zero-padded four-digit episode number.
    std::string padded = std::to_string(episode);
    while (padded.size() < 4) padded.insert(padded.begin(), '0');
    const std::string composed = std::to_string(danDanBangumiId) + padded;
    return byEpisodeId(parseInt(composed, 0));
}

// ------------------------------------------------------------------ rules ---

std::string RulesMirror::baseUrl(const std::string& mirror) {
    if (mirror == kJsDelivr) return "https://cdn.jsdelivr.net/gh/Predidit/KazumiRules@main/";
    if (mirror == kFastly) return "https://fastly.jsdelivr.net/gh/Predidit/KazumiRules@main/";
    if (mirror == kGhProxy) return "https://gh-proxy.org/";
    if (mirror == kGhProxyCom) return "https://gh-proxy.com/";
    if (mirror == kGhProxyNet) return "https://ghproxy.net/";
    if (mirror == kGhFast) return "https://ghfast.top/";
    if (mirror == kGitCode) return "https://raw.gitcode.com/gh_mirrors/ka/KazumiRules/raw/main/";
    return kOfficialRulesRepo;
}

std::vector<std::pair<std::string, std::string>> RulesMirror::options() {
    // Kazumi's own order: gh-proxy first (its default), then the standby
    // proxies, the jsDelivr CDNs, GitCode and finally GitHub itself.
    return {{kGhProxy, "gh-proxy"},
            {kGhFast, "ghfast"},
            {kGhProxyCom, "gh-proxy.com"},
            {kGhProxyNet, "ghproxy.net"},
            {kJsDelivr, "jsDelivr"},
            {kFastly, "fastly"},
            {kGitCode, "GitCode"},
            {kGithub, "直连 GitHub"}};
}

RulesRepositoryClient& RulesRepositoryClient::instance() {
    static RulesRepositoryClient client;
    return client;
}

std::string RulesRepositoryClient::repositoryBase() const {
    const std::string custom = trim(Settings::instance().getString(settings::kRulesRepository));
    if (!custom.empty()) return custom;
    return RulesMirror::baseUrl(
        Settings::instance().getString(settings::kRulesMirror, RulesMirror::kGhProxy));
}

bool RulesRepositoryClient::setCustomRepository(const std::string& url, std::string& error) {
    const std::string value = trim(url);
    if (value.empty()) {
        Settings::instance().setString(settings::kRulesRepository, "");
        Settings::instance().save();
        return true;
    }

    // The same checks Kazumi applies, with the same messages.
    if (!isValidHttpUrl(value)) {
        error = "规则仓库地址必须是有效的 HTTP 或 HTTPS URL";
        return false;
    }
    if (value.find('@') != std::string::npos &&
        value.find('@') < value.find("://") + 3 + 1 + 1) {
        // userinfo would sit right after the scheme
        const size_t authorityStart = value.find("://") + 3;
        const size_t authorityEnd = value.find('/', authorityStart);
        const std::string authority =
            value.substr(authorityStart, authorityEnd == std::string::npos ? std::string::npos
                                                                          : authorityEnd - authorityStart);
        if (authority.find('@') != std::string::npos) {
            error = "规则仓库地址不能包含用户名或密码";
            return false;
        }
    }
    if (value.find('?') != std::string::npos || value.find('#') != std::string::npos) {
        error = "规则仓库地址不能包含查询参数或片段";
        return false;
    }
    if (urlHost(value) == "github.com") {
        error = "请使用 raw 文件地址，不要使用 GitHub 仓库网页地址";
        return false;
    }

    // Normalise: the base always ends in a slash, and an index.json is dropped.
    std::string normalised = value;
    if (endsWith(toLower(normalised), "index.json")) {
        normalised = normalised.substr(0, normalised.size() - 10);
    }
    if (normalised.empty() || normalised.back() != '/') normalised += "/";

    // A repository that does not answer is not stored, so a typo cannot
    // silently break every later update.
    HttpRequest probeRequest;
    probeRequest.url = normalised + "index.json";
    probeRequest.timeoutMs = 9000;
    probeRequest.connectTimeoutMs = 5000;
    const HttpResponse probe = HttpClient::instance().send(probeRequest);
    if (!probe.ok()) {
        error = "无法访问该规则仓库：" + describeFailure(probe);
        return false;
    }

    Settings::instance().setString(settings::kRulesRepository, normalised);
    Settings::instance().save();
    return true;
}

namespace {
std::mutex g_rulesBaseMutex;
std::string g_preferredRulesBase;
}  // namespace

bool RulesRepositoryClient::fetchWithFallback(
    const std::function<bool(const std::string& base, std::string& error)>& attempt,
    std::string& error) {
    // The configured base first, then the one that last worked, then every
    // mirror in reliability order, so one blocked host does not stop a rule
    // update and the 89 rule downloads after the catalogue do not re-probe
    // dead hosts each time.
    std::vector<std::string> bases;
    bases.push_back(repositoryBase());
    {
        std::lock_guard<std::mutex> lock(g_rulesBaseMutex);
        if (!g_preferredRulesBase.empty()) bases.push_back(g_preferredRulesBase);
    }
    for (const auto& option : RulesMirror::options()) {
        const std::string base = RulesMirror::baseUrl(option.first);
        if (std::find(bases.begin(), bases.end(), base) == bases.end()) bases.push_back(base);
    }

    std::vector<std::string> errors;
    for (const auto& base : bases) {
        std::string attemptError;
        if (attempt(base, attemptError)) {
            std::lock_guard<std::mutex> lock(g_rulesBaseMutex);
            g_preferredRulesBase = base;
            return true;
        }
        const std::string line = hostOf(base) + "：" + attemptError;
        if (std::find(errors.begin(), errors.end(), line) == errors.end()) errors.push_back(line);
        Logger::instance().warn("rules", "mirror " + base + " failed: " + attemptError);
    }
    error = errors.empty() ? "没有可用的规则仓库镜像" : join(errors, "；");
    return false;
}

bool RulesRepositoryClient::fetchCatalog(std::vector<RuleCatalogEntry>& out, std::string& error) {
    out.clear();
    std::string rawCatalog;
    const bool ok = fetchWithFallback(
        [&out, &rawCatalog](const std::string& base, std::string& attemptError) {
            HttpRequest request;
            request.url = mirrorFileUrl(base, "index.json");
            request.timeoutMs = 9000;
            request.connectTimeoutMs = 4000;
            const HttpResponse response = HttpClient::instance().send(request);
            if (!response.ok()) {
                attemptError = describeFailure(response);
                return false;
            }
            const json document = parseOrNull(response.text);
            if (!document.is_array()) {
                attemptError = "index.json 不是数组";
                return false;
            }
            std::vector<RuleCatalogEntry> entries;
            for (const auto& entry : document) {
                RuleCatalogEntry catalogEntry = RuleCatalogEntry::fromJson(entry);
                if (!catalogEntry.name.empty()) entries.push_back(catalogEntry);
            }
            if (entries.empty()) {
                attemptError = "index.json 为空";
                return false;
            }
            out = std::move(entries);
            rawCatalog = response.text;
            return true;
        },
        error);
    if (ok && !rawCatalog.empty()) {
        // Remember the catalogue so the import page still lists rules when
        // the repository hosts are unreachable next time.
        fsutil::writeFileAtomic(paths::cacheDirectory() + "/rules_catalog.json", rawCatalog);
    }
    return ok;
}

bool RulesRepositoryClient::loadCachedCatalog(std::vector<RuleCatalogEntry>& out) const {
    out.clear();
    std::string text;
    if (!fsutil::readFile(paths::cacheDirectory() + "/rules_catalog.json", text) || text.empty()) {
        return false;
    }
    const json document = parseOrNull(text);
    if (!document.is_array()) return false;
    for (const auto& entry : document) {
        RuleCatalogEntry catalogEntry = RuleCatalogEntry::fromJson(entry);
        if (!catalogEntry.name.empty()) out.push_back(catalogEntry);
    }
    return !out.empty();
}

bool RulesRepositoryClient::fetchRule(const std::string& name, Plugin& out, std::string& error) {
    if (trim(name).empty()) {
        error = "规则名称不能为空";
        return false;
    }
    return fetchWithFallback(
        [&name, &out](const std::string& base, std::string& attemptError) {
            HttpRequest request;
            request.url = mirrorFileUrl(base, urlEncodePath(name) + ".json");
            request.timeoutMs = 9000;
            request.connectTimeoutMs = 4000;
            const HttpResponse response = HttpClient::instance().send(request);
            if (!response.ok()) {
                attemptError = describeFailure(response);
                return false;
            }
            const json document = parseOrNull(response.text);
            if (!document.is_object()) {
                attemptError = "规则不是 JSON object";
                return false;
            }
            Plugin plugin = Plugin::fromJson(document);
            if (trim(plugin.name).empty()) {
                attemptError = "规则名称为空";
                return false;
            }
            if (plugin.requiresNewerClient) {
                attemptError = "规则需要更高版本客户端";
                return false;
            }
            out = plugin;
            return true;
        },
        error);
}

bool RulesRepositoryClient::fetchAll(
    const std::function<void(size_t done, size_t total)>& onProgress,
    std::vector<std::string>& failures, int* added, int* updated) {
    failures.clear();

    std::vector<RuleCatalogEntry> catalog;
    std::string error;
    if (!fetchCatalog(catalog, error)) {
        failures.push_back("规则目录下载失败: " + error);
        return false;
    }

    std::vector<Plugin> fetched;
    std::mutex resultMutex;
    std::atomic<size_t> nextIndex{0};
    std::atomic<size_t> finished{0};
    const size_t workerCount =
        std::min<size_t>(4, std::max<size_t>(1, catalog.size() > 0 ? catalog.size() : 1));
    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (size_t t = 0; t < workerCount; ++t) {
        workers.emplace_back([&]() {
            for (;;) {
                const size_t i = nextIndex.fetch_add(1);
                if (i >= catalog.size()) break;
                Plugin plugin;
                std::string ruleError;
                const bool ok = fetchRule(catalog[i].name, plugin, ruleError);
                const size_t done = finished.fetch_add(1) + 1;
                {
                    std::lock_guard<std::mutex> lock(resultMutex);
                    if (ok) {
                        fetched.push_back(plugin);
                    } else {
                        failures.push_back(catalog[i].name + ": " + ruleError);
                    }
                    if (onProgress) onProgress(done, catalog.size());
                }
                if (done % 10 == 0 || done == catalog.size()) {
                    Logger::instance().info("rules", "downloaded " + std::to_string(done) + "/" +
                                                         std::to_string(catalog.size()));
                }
            }
        });
    }
    for (auto& worker : workers) worker.join();

    int addedCount = 0;
    int updatedCount = 0;
    PluginRepository::instance().upsert(fetched, &addedCount, &updatedCount);
    if (added != nullptr) *added = addedCount;
    if (updated != nullptr) *updated = updatedCount;

    Logger::instance().info("rules", "fetched " + std::to_string(fetched.size()) + " of " +
                                          std::to_string(catalog.size()) + " rules");
    return !fetched.empty();
}

// ------------------------------------------------------------------ trace ---

TraceApi& TraceApi::instance() {
    static TraceApi api;
    return api;
}

std::vector<TraceApi::Match> TraceApi::search(const std::string& imageData, std::string& error) {
    std::vector<Match> matches;
    if (imageData.empty()) {
        error = "图片内容为空";
        return matches;
    }

    // trace.moe takes a multipart upload with the image in the `image` field.
    const std::string boundary = "----AnimeS5Boundary" + hashHex(std::to_string(nowMs()));
    std::string body;
    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"image\"; filename=\"query.jpg\"\r\n";
    body += "Content-Type: application/jpeg\r\n\r\n";
    body += imageData;
    body += "\r\n--" + boundary + "--\r\n";

    HttpRequest request;
    request.method = "POST";
    request.url = kTraceApi;
    request.body = body;
    request.headers["content-type"] = "multipart/form-data; boundary=" + boundary;
    request.timeoutMs = 30000;
    const HttpResponse response = HttpClient::instance().send(request);
    if (!response.ok()) {
        error = response.errorSummary().empty() ? ("HTTP " + std::to_string(response.status))
                                                : response.errorSummary();
        return matches;
    }

    const json document = parseOrNull(response.text);
    auto result = document.find("result");
    if (result == document.end() || !result->is_array()) {
        error = "响应中没有结果";
        return matches;
    }
    for (const auto& entry : *result) {
        Match match;
        match.similarity = jsonDouble(entry, "similarity");
        match.episode = jsonInt(entry, "episode");
        match.imageUrl = jsonString(entry, "image");
        match.videoUrl = jsonString(entry, "video");
        auto anilist = entry.find("anilist");
        if (anilist != entry.end() && anilist->is_number()) {
            match.anilistId = anilist->get<int>();
        } else if (anilist != entry.end() && anilist->is_object()) {
            match.anilistId = jsonInt(*anilist, "id");
            match.title = jsonString(*anilist, "title");
            auto native = anilist->find("title");
            if (native != anilist->end() && native->is_object()) {
                match.title = jsonString(*native, "native");
                match.titleChinese = jsonString(*native, "chinese");
            }
        }
        matches.push_back(match);
    }

    std::sort(matches.begin(), matches.end(),
              [](const Match& a, const Match& b) { return a.similarity > b.similarity; });
    return matches;
}

}  // namespace animes5
