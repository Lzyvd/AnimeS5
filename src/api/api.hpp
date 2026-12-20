// AnimeS5 - Bangumi, DanDanPlay, rule repository and trace.moe clients.
//
// Every endpoint here is the one Kazumi uses, including its mirrors, so the
// data the application shows matches what a Kazumi user sees.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "../rule/rule_engine.hpp"
#include "../rule/rule_model.hpp"

namespace animes5 {

using json = nlohmann::json;

// ---------------------------------------------------------------- Bangumi ---

/// One subject as Bangumi returns it, flattened to what the UI shows.
struct BangumiItem {
    int id = 0;
    std::string name;          ///< Chinese title
    std::string nameCn;
    std::string nameOriginal;  ///< original title
    std::string summary;
    std::string imageUrl;      ///< cover, possibly through an image mirror
    std::string airDate;
    int airWeekday = 0;        ///< 1 = Monday … 7 = Sunday
    double score = 0.0;
    int rank = 0;
    std::vector<std::string> tags;
    std::vector<std::string> metaTags;
    int type = 2;              ///< 2 = anime
    bool nsfw = false;
    int episodeCount = 0;
    std::string platform;

    static BangumiItem fromJson(const json& value);
    json toJson() const;

    /// The title to show: Chinese when present, otherwise the original.
    std::string displayName() const;
};

/// One episode of a subject.
struct EpisodeItem {
    int id = 0;
    std::string name;
    std::string nameCn;
    int sort = 0;       ///< episode number, 0 for a special
    int type = 0;       ///< 0 normal, 1 special, 2 opening, 3 ending
    std::string airDate;
    std::string description;
    int duration = 0;

    static EpisodeItem fromJson(const json& value);
};

/// A character or a staff member.
struct PersonItem {
    int id = 0;
    std::string name;
    std::string nameCn;
    std::string imageUrl;
    std::string relation;  ///< "主角", "导演", …
    std::string career;
    std::string summary;

    static PersonItem fromJson(const json& value);
};

/// A user comment on a subject.
struct CommentItem {
    int id = 0;
    std::string userName;
    std::string userAvatar;
    std::string content;
    double score = 0.0;
    long long timestamp = 0;

    static CommentItem fromJson(const json& value);
};

/// A page of search results plus the raw count Bangumi reported.
struct BangumiSearchPage {
    std::vector<BangumiItem> items;
    int rawCount = 0;
};

/// Why a page has no data: every source that was tried and the error code it
/// answered with. The UI prints this verbatim, so a report from the console is
/// enough to tell DNS (6) from timeouts (28) or a TLS problem (35/60).
struct FetchReport {
    /// One line per failed source, e.g. "api.kazumi.fyi：错误代码 6（无法解析主机）".
    std::vector<std::string> failures;
    /// Human readable name of the source that answered (or "离线数据").
    std::string source;
    /// True when the items shown come from the bundled snapshot.
    bool offline = false;

    void addFailure(const std::string& sourceName, const std::string& detail);
    /// Joined failure lines, "；"-separated, empty when nothing failed.
    std::string failureText() const;
    bool hasFailures() const { return !failures.empty(); }
};

/// The result of loading the home page's popular list.
struct PopularResult {
    std::vector<BangumiItem> items;
    FetchReport report;
};

/// Clears the per-host failure cooldown. Called when the proxy settings
/// change, so the next load probes every source again through the new route.
void resetNetworkHealth();

/// Which Bangumi host a request goes to.
namespace BangumiAcceleration {
constexpr const char* kDirect = "direct";  ///< api.bgm.tv / next.bgm.tv
constexpr const char* kMirror = "mirror";  ///< api.kazumi.fyi cached endpoints
}  // namespace BangumiAcceleration

/// The search filter the search page builds.
struct SearchFilter {
    std::string keyword;
    std::vector<std::string> tags;
    /// "heat" | "rank" | "score" | "match"
    std::string sort = "heat";
    std::string season;            ///< "2026Q4"
    std::string dateStart;
    std::string dateEnd;
    bool hasDateRange = false;
    int rankMin = 0;
    int rankMax = 0;
    bool hasRankRange = false;
    double scoreMin = 0.0;
    double scoreMax = 0.0;
    bool hasScoreRange = false;
    std::vector<int> weekdays;     ///< 1..7
    bool nsfw = false;

    bool hasAdvancedFilters() const;
    /// Builds the POST body Bangumi's search endpoint expects.
    json toRequestBody(int limit, int offset) const;
    /// The compact token form shown on the filter chip.
    std::string summary() const;
};

/// Bangumi API client. All calls are synchronous; run them on the pool.
class BangumiApi {
public:
    static BangumiApi& instance();

    /// The home page list ("热门番组"), like Kazumi: the mirror's cached
    /// popularity list when reachable, the official trending list or ranked
    /// search otherwise, and the bundled snapshot when no network host works.
    PopularResult popular(const std::string& tag, int limit = 24, int offset = 0,
                          bool force = false);

    /// The seven lists of the weekly calendar, index 0 = Monday.
    std::vector<std::vector<BangumiItem>> calendar(FetchReport* report = nullptr);

    /// The same calendar for a season ("2026Q4"), for switching seasons.
    std::vector<std::vector<BangumiItem>> calendarBySeason(const std::string& season,
                                                           FetchReport* report = nullptr);

    /// The trending list that backs the recommend page.
    std::vector<BangumiItem> trends(int limit = 24, int offset = 0, int type = 2,
                                    FetchReport* report = nullptr);

    /// The cached popularity list the mirror serves.
    std::vector<BangumiItem> mirrorPopular(const std::string& tag = "", int limit = 24,
                                           int offset = 0);

    /// Ranked list by tag, the "番剧目录" view.
    std::vector<BangumiItem> byTag(const std::string& tag, int rank = 2);

    BangumiSearchPage search(const SearchFilter& filter, int limit = 20, int offset = 0,
                             FetchReport* report = nullptr);
    /// Looks a subject up by its numeric id.
    bool subject(int id, BangumiItem& out, FetchReport* report = nullptr);
    std::vector<EpisodeItem> episodes(int subjectId);
    std::vector<PersonItem> characters(int subjectId);
    std::vector<PersonItem> staff(int subjectId);
    std::vector<CommentItem> comments(int subjectId, int limit = 20, int offset = 0);
    std::vector<BangumiItem> relations(int subjectId);

    /// The signed-in user, or "" when the token is missing or rejected.
    std::string currentUser();
    /// The user's collection, for Bangumi sync.
    std::vector<BangumiItem> userCollections(const std::string& userName, int limit = 100,
                                             int offset = 0);
    /// Sets or clears the user's collection entry. Returns true on success.
    bool setCollection(int subjectId, const std::string& status, int score = 0,
                       const std::string& comment = "");

    /// True when a token is configured.
    bool hasToken() const;
    void setToken(const std::string& token);

    /// Rewrites an image URL through the configured image mirror.
    static std::string accelerateImage(const std::string& url);

private:
    BangumiApi() = default;
};

// ---------------------------------------------------------------- danmaku ---

/// One danmaku line, as DanDanPlay returns it.
struct DanmakuEntry {
    std::string message;
    double time = 0.0;
    int type = 1;        ///< 1 scroll, 4 bottom, 5 top
    int color = 0xFFFFFF;
    std::string source;  ///< "[BiliBili]", "[Gamer]" …

    static DanmakuEntry fromJson(const json& value);
    json toJson() const;
};

/// One episode of a DanDanPlay bangumi.
struct DanmakuEpisode {
    int episodeId = 0;
    std::string episodeTitle;
    int episodeNumber = 0;

    static DanmakuEpisode fromJson(const json& value);
};

/// A DanDanPlay bangumi with its episode list.
struct DanmakuBangumi {
    int bangumiId = 0;
    std::string title;
    std::vector<DanmakuEpisode> episodes;

    static DanmakuBangumi fromJson(const json& value);
};

struct DanmakuSearchResult {
    std::vector<DanmakuBangumi> animes;
};

/// DanDanPlay client: danmaku matching and retrieval.
class DanmakuApi {
public:
    static DanmakuApi& instance();

    /// The DanDanPlay id for a Bangumi subject id.
    int bangumiIdForBgm(int bgmId);
    DanmakuBangumi bangumi(int danDanBangumiId);
    DanmakuSearchResult search(const std::string& title);
    /// Danmaku for an episode, by its DanDanPlay episode id.
    std::vector<DanmakuEntry> byEpisodeId(int episodeId);
    /// Danmaku matched automatically from the bangumi id and episode number.
    std::vector<DanmakuEntry> byAutoMatch(int danDanBangumiId, int episode);
};

// ----------------------------------------------------------------- rules ---

/// Which host the rule repository is read from.
namespace RulesMirror {
constexpr const char* kGithub = "github";       ///< raw.githubusercontent.com
constexpr const char* kJsDelivr = "jsdelivr";   ///< cdn.jsdelivr.net
constexpr const char* kFastly = "fastly";       ///< fastly.jsdelivr.net
constexpr const char* kGhProxy = "ghproxy";     ///< gh-proxy.org (Kazumi's default)
constexpr const char* kGhProxyCom = "ghproxycom";  ///< gh-proxy.com
constexpr const char* kGhProxyNet = "ghproxynet";  ///< ghproxy.net
constexpr const char* kGhFast = "ghfast";       ///< ghfast.top
constexpr const char* kGitCode = "gitcode";     ///< raw.gitcode.com
/// Base URL of a mirror, with a trailing slash.
std::string baseUrl(const std::string& mirror);
/// Every mirror the settings page offers, as (id, label) pairs, in fallback order.
std::vector<std::pair<std::string, std::string>> options();
}  // namespace RulesMirror

/// Reads a Kazumi-format rule repository: `index.json` plus `<name>.json`.
class RulesRepositoryClient {
public:
    static RulesRepositoryClient& instance();

    /// The repository to read: the user's custom URL, or the official one.
    std::string repositoryBase() const;
    /// Validates and stores a custom repository. Returns false with a reason
    /// when the URL is not usable (a GitHub web page, a query string, …).
    bool setCustomRepository(const std::string& url, std::string& error);

    /// Downloads the catalogue and caches it on disk for offline use. Returns
    /// false and fills `error` (with every mirror's error code) on failure.
    bool fetchCatalog(std::vector<RuleCatalogEntry>& out, std::string& error);
    /// Reads the last successfully downloaded catalogue, if any.
    bool loadCachedCatalog(std::vector<RuleCatalogEntry>& out) const;
    /// Downloads one rule by name.
    bool fetchRule(const std::string& name, Plugin& out, std::string& error);

    /// Downloads every rule in the catalogue, reporting progress. Rules that
    /// fail are skipped and reported in `failures`.
    bool fetchAll(const std::function<void(size_t done, size_t total)>& onProgress,
                  std::vector<std::string>& failures, int* added = nullptr, int* updated = nullptr);

    /// Tries every mirror in turn, so one blocked host does not stop an update.
    bool fetchWithFallback(const std::function<bool(const std::string& base, std::string& error)>& attempt,
                           std::string& error);
};

// ----------------------------------------------------------------- trace ---

/// trace.moe: find an anime from a screenshot.
class TraceApi {
public:
    static TraceApi& instance();
    /// `imageData` is the raw file content. Returns the best matches, sorted
    /// by similarity, each with the Bangumi subject id when trace knows it.
    struct Match {
        double similarity = 0.0;
        std::string title;
        std::string titleChinese;
        int episode = 0;
        int anilistId = 0;
        std::string imageUrl;
        std::string videoUrl;
    };
    std::vector<Match> search(const std::string& imageData, std::string& error);
};

}  // namespace animes5
