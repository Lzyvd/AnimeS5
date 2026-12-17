// AnimeS5 - API clients implementation.
#include "api.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <sstream>

#include "../core/http.hpp"
#include "../core/logger.hpp"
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
        for (const char* key : {"large", "common", "medium", "small"}) {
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

}  // namespace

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

std::vector<std::vector<BangumiItem>> BangumiApi::calendar() {
    std::vector<std::vector<BangumiItem>> week(7);
    const std::string mode =
        Settings::instance().getString(settings::kBangumiAcceleration, BangumiAcceleration::kDirect);

    // The mirror only caches season calendars, so the weekly one always goes
    // to the official next API.
    const HttpResponse response = HttpClient::instance().get(
        std::string(kBangumiNext) + "/p1/calendar", bangumiHeaders());
    if (!response.ok()) {
        Logger::instance().warn("bangumi", "calendar failed: " + response.error);
        return week;
    }

    const json document = parseOrNull(response.text);
    if (!document.is_object()) return week;
    for (int day = 1; day <= 7; ++day) {
        const std::string key = std::to_string(day);
        auto list = document.find(key);
        if (list == document.end() || !list->is_array()) continue;
        for (const auto& entry : *list) {
            if (!entry.is_object()) continue;
            auto subject = entry.find("subject");
            if (subject == entry.end() || !subject->is_object()) continue;
            week[static_cast<size_t>(day - 1)].push_back(BangumiItem::fromJson(*subject));
        }
    }
    return week;
}

std::vector<std::vector<BangumiItem>> BangumiApi::calendarBySeason(const std::string& season) {
    std::vector<std::vector<BangumiItem>> week(7);
    std::string start, end;
    if (!seasonRange(season, start, end)) return week;

    const std::string mode =
        Settings::instance().getString(settings::kBangumiAcceleration, BangumiAcceleration::kDirect);

    if (mode == BangumiAcceleration::kMirror) {
        const std::string url =
            withQuery(std::string(kBangumiMirror) + "/kazumi/v1/calendar/season",
                      {{"start", start}, {"end", end}});
        const HttpResponse response = HttpClient::instance().get(url, bangumiHeaders());
        if (response.ok()) {
            const json document = parseOrNull(response.text);
            if (document.is_object()) {
                for (int day = 1; day <= 7; ++day) {
                    const std::string key = std::to_string(day);
                    auto list = document.find(key);
                    if (list == document.end() || !list->is_array()) continue;
                    for (const auto& entry : *list) {
                        if (!entry.is_object()) continue;
                        auto subject = entry.find("subject");
                        if (subject != entry.end() && subject->is_object()) {
                            week[static_cast<size_t>(day - 1)].push_back(
                                BangumiItem::fromJson(*subject));
                        } else {
                            week[static_cast<size_t>(day - 1)].push_back(BangumiItem::fromJson(entry));
                        }
                    }
                }
                return week;
            }
        }
        // The mirror is unavailable: fall through to the official search.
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

    const BangumiSearchPage page = search(filter, 100, 0);
    for (const auto& item : page.items) {
        if (item.airWeekday >= 1 && item.airWeekday <= 7) {
            week[static_cast<size_t>(item.airWeekday - 1)].push_back(item);
        }
    }
    return week;
}

std::vector<BangumiItem> BangumiApi::trends(int limit, int offset, int type) {
    std::vector<BangumiItem> items;
    const std::string url = withQuery(std::string(kBangumiNext) + "/p1/trending/subjects",
                                      {{"type", std::to_string(type)},
                                       {"limit", std::to_string(limit)},
                                       {"offset", std::to_string(offset)}});
    const HttpResponse response = HttpClient::instance().get(url, bangumiHeaders());
    if (!response.ok()) {
        Logger::instance().warn("bangumi", "trends failed: " + response.error);
        return items;
    }
    const json document = parseOrNull(response.text);
    auto data = document.find("data");
    if (data == document.end() || !data->is_array()) return items;
    for (const auto& entry : *data) {
        if (!entry.is_object()) continue;
        auto subject = entry.find("subject");
        if (subject != entry.end() && subject->is_object()) {
            items.push_back(BangumiItem::fromJson(*subject));
        } else {
            items.push_back(BangumiItem::fromJson(entry));
        }
    }
    return items;
}

std::vector<BangumiItem> BangumiApi::mirrorPopular(const std::string& tag, int limit, int offset) {
    std::vector<BangumiItem> items;
    std::map<std::string, std::string> query;
    if (!tag.empty()) query["tag"] = tag;
    query["limit"] = std::to_string(limit);
    query["offset"] = std::to_string(offset);

    const std::string url =
        withQuery(std::string(kBangumiMirror) + "/kazumi/v1/popular/subjects", query);
    const HttpResponse response = HttpClient::instance().get(url, bangumiHeaders());
    if (!response.ok()) return items;

    const json document = parseOrNull(response.text);
    // The endpoint answers either a bare array or an object with `data`.
    const json* list = nullptr;
    if (document.is_array()) {
        list = &document;
    } else if (document.is_object()) {
        auto data = document.find("data");
        if (data != document.end() && data->is_array()) list = &(*data);
    }
    if (list == nullptr) return items;
    for (const auto& entry : *list) items.push_back(BangumiItem::fromJson(entry));
    return items;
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

BangumiSearchPage BangumiApi::search(const SearchFilter& filter, int limit, int offset) {
    BangumiSearchPage page;
    const std::string url = withQuery(std::string(kBangumiApi) + "/v0/search/subjects",
                                      {{"limit", std::to_string(limit)},
                                       {"offset", std::to_string(offset)}});
    const json body = filter.toRequestBody(limit, offset);

    HttpRequest request;
    request.method = "POST";
    request.url = url;
    request.body = body.dump();
    request.bodyType = "json";
    request.headers = bangumiHeaders();
    // A search with a keyword must reach the official API: the mirror's
    // cached endpoints only serve the popularity and calendar lists.
    const HttpResponse response = HttpClient::instance().send(request);
    if (!response.ok()) {
        Logger::instance().warn("bangumi", "search failed: " + response.error);
        return page;
    }

    const json document = parseOrNull(response.text);
    page.rawCount = jsonInt(document, "total", 0);
    auto data = document.find("data");
    if (data == document.end() || !data->is_array()) return page;
    for (const auto& entry : *data) {
        if (entry.is_object()) page.items.push_back(BangumiItem::fromJson(entry));
    }
    return page;
}

bool BangumiApi::subject(int id, BangumiItem& out) {
    if (id <= 0) return false;
    const HttpResponse response = HttpClient::instance().get(
        std::string(kBangumiApi) + "/v0/subjects/" + std::to_string(id), bangumiHeaders());
    if (!response.ok()) return false;
    const json document = parseOrNull(response.text);
    if (!document.is_object()) return false;
    out = BangumiItem::fromJson(document);
    return out.id != 0;
}

std::vector<EpisodeItem> BangumiApi::episodes(int subjectId) {
    std::vector<EpisodeItem> items;
    const std::string url = withQuery(std::string(kBangumiApi) + "/v0/episodes",
                                      {{"subject_id", std::to_string(subjectId)}});
    const HttpResponse response = HttpClient::instance().get(url, bangumiHeaders());
    if (!response.ok()) return items;
    const json document = parseOrNull(response.text);
    auto data = document.find("data");
    if (data == document.end() || !data->is_array()) return items;
    for (const auto& entry : *data) items.push_back(EpisodeItem::fromJson(entry));
    return items;
}

std::vector<PersonItem> BangumiApi::characters(int subjectId) {
    std::vector<PersonItem> items;
    const HttpResponse response = HttpClient::instance().get(
        std::string(kBangumiApi) + "/v0/subjects/" + std::to_string(subjectId) + "/characters",
        bangumiHeaders());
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
    const HttpResponse response = HttpClient::instance().get(
        std::string(kBangumiApi) + "/v0/subjects/" + std::to_string(subjectId) + "/persons",
        bangumiHeaders());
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
    const std::string url =
        withQuery(std::string(kBangumiNext) + "/p1/subjects/" + std::to_string(subjectId) + "/comments",
                  {{"limit", std::to_string(limit)}, {"offset", std::to_string(offset)}});
    const HttpResponse response = HttpClient::instance().get(url, bangumiHeaders());
    if (!response.ok()) return items;
    const json document = parseOrNull(response.text);
    auto data = document.find("data");
    if (data == document.end() || !data->is_array()) return items;
    for (const auto& entry : *data) items.push_back(CommentItem::fromJson(entry));
    return items;
}

std::vector<BangumiItem> BangumiApi::relations(int subjectId) {
    std::vector<BangumiItem> items;
    const HttpResponse response = HttpClient::instance().get(
        std::string(kBangumiApi) + "/v0/subjects/" + std::to_string(subjectId) + "/subjects",
        bangumiHeaders());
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
        Logger::instance().warn("danmaku", "fetch failed: " + response.error);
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
    if (mirror == kGhProxy) return "https://gh-proxy.org/";
    if (mirror == kGhFast) return "https://ghfast.top/";
    if (mirror == kGitCode) return "https://raw.gitcode.com/gh_mirrors/ka/KazumiRules/raw/main/";
    return kOfficialRulesRepo;
}

std::vector<std::pair<std::string, std::string>> RulesMirror::options() {
    return {{kGithub, "直连"}, {kGhProxy, "gh-proxy"}, {kGhFast, "ghfast"}, {kGitCode, "GitCode"}};
}

RulesRepositoryClient& RulesRepositoryClient::instance() {
    static RulesRepositoryClient client;
    return client;
}

std::string RulesRepositoryClient::repositoryBase() const {
    const std::string custom = trim(Settings::instance().getString(settings::kRulesRepository));
    if (!custom.empty()) return custom;
    return RulesMirror::baseUrl(Settings::instance().getString(settings::kRulesMirror, RulesMirror::kGithub));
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
    const HttpResponse probe = HttpClient::instance().get(normalised + "index.json");
    if (!probe.ok()) {
        error = "无法访问该规则仓库（HTTP " + std::to_string(probe.status) + "）";
        return false;
    }

    Settings::instance().setString(settings::kRulesRepository, normalised);
    Settings::instance().save();
    return true;
}

bool RulesRepositoryClient::fetchWithFallback(
    const std::function<bool(const std::string& base, std::string& error)>& attempt,
    std::string& error) {
    // The configured base first, then every other mirror, so one blocked host
    // does not stop a rule update.
    std::vector<std::string> bases;
    bases.push_back(repositoryBase());
    for (const auto& option : RulesMirror::options()) {
        const std::string base = RulesMirror::baseUrl(option.first);
        if (std::find(bases.begin(), bases.end(), base) == bases.end()) bases.push_back(base);
    }

    std::string lastError;
    for (const auto& base : bases) {
        std::string attemptError;
        if (attempt(base, attemptError)) return true;
        lastError = attemptError;
        Logger::instance().warn("rules", "mirror " + base + " failed: " + attemptError);
    }
    error = lastError;
    return false;
}

bool RulesRepositoryClient::fetchCatalog(std::vector<RuleCatalogEntry>& out, std::string& error) {
    out.clear();
    return fetchWithFallback(
        [&out](const std::string& base, std::string& attemptError) {
            const HttpResponse response = HttpClient::instance().get(base + "index.json");
            if (!response.ok()) {
                attemptError = response.error.empty()
                                   ? "HTTP " + std::to_string(response.status)
                                   : response.error;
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
            return true;
        },
        error);
}

bool RulesRepositoryClient::fetchRule(const std::string& name, Plugin& out, std::string& error) {
    if (trim(name).empty()) {
        error = "规则名称不能为空";
        return false;
    }
    return fetchWithFallback(
        [&name, &out](const std::string& base, std::string& attemptError) {
            const HttpResponse response =
                HttpClient::instance().get(base + urlEncodePath(name) + ".json");
            if (!response.ok()) {
                attemptError = response.error.empty()
                                   ? "HTTP " + std::to_string(response.status)
                                   : response.error;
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
    for (size_t i = 0; i < catalog.size(); ++i) {
        Plugin plugin;
        std::string ruleError;
        if (fetchRule(catalog[i].name, plugin, ruleError)) {
            fetched.push_back(plugin);
        } else {
            failures.push_back(catalog[i].name + ": " + ruleError);
        }
        if (onProgress) onProgress(i + 1, catalog.size());
    }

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
        error = response.error.empty() ? "HTTP " + std::to_string(response.status) : response.error;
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
