// AnimeS5 - rule engine: XPath and API strategies, plus the shared result types.
//
// This mirrors Kazumi's rule pipeline exactly:
//   search  : build the URL from `searchURL` (@keyword), parse `searchList`
//             nodes, read `searchName` text and `searchResult` href
//   chapter : fetch the detail page, parse `chapterRoads` nodes, read
//             `chapterResult` hrefs into playback lines
// so a rule that works in Kazumi works here unchanged.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "rule_model.hpp"

namespace animes5 {

using json = nlohmann::json;

/// One search hit from a rule.
struct SearchItem {
    std::string name;
    std::string src;
};

/// One playback line ("播放线路"): parallel arrays of page URLs and labels.
struct Road {
    std::string name;
    std::vector<std::string> data;        ///< absolute page URLs
    std::vector<std::string> identifier;  ///< episode labels

    size_t size() const { return data.size(); }
};

/// Why a rule run failed. The UI shows these verbatim.
enum class RuleErrorKind {
    None,
    CaptchaRequired,  ///< the site answered with a challenge page
    NoResult,         ///< the rule ran but matched nothing
    SearchError,
    ChapterError,
    InvalidRule,      ///< a selector or URL the rule declares is unusable
    Network,
};

struct RuleError {
    RuleErrorKind kind = RuleErrorKind::None;
    std::string pluginName;
    std::string message;
    /// HTTP status of the response that produced the error, 0 when unknown.
    /// A site that answers a challenge or a block with 403 shows up here.
    long httpStatus = 0;

    bool ok() const { return kind == RuleErrorKind::None; }
};

struct RuleSearchResult {
    std::vector<SearchItem> items;
    std::vector<std::string> diagnostics;  ///< nodes skipped, for the log page
    RuleError error;

    bool ok() const { return error.ok(); }
};

struct RuleChapterResult {
    std::vector<Road> roads;
    std::vector<std::string> diagnostics;
    RuleError error;

    bool ok() const { return error.ok(); }
};

/// A request a strategy prepared, before the engine sends it.
struct PreparedRuleRequest {
    std::string method = "GET";
    std::string url;
    std::map<std::string, std::string> headers;
    std::map<std::string, std::string> query;
    std::string bodyType = ApiBodyType::kNone;
    json body;
    /// Whether stored cookies for the site are attached. Kazumi sends them for
    /// search and API requests, but not for XPath chapter requests.
    bool includeCookies = false;
};

/// Sends a prepared request and returns the raw body. Injected so tests can
/// run the whole engine without a network.
using RuleRequestExecutor =
    std::function<std::string(const PreparedRuleRequest&, const Plugin&, RuleError&)>;

/// The immutable snapshot a strategy works from.
struct RuleExecutionConfig {
    std::string pluginName;
    std::string baseUrl;
    bool usePost = false;
    std::string searchMode;
    std::string chapterMode;
    std::string searchUrl;
    std::string searchList;
    std::string searchName;
    std::string searchResult;
    std::string chapterRoads;
    std::string chapterResult;
    ApiSearchConfig searchApiConfig;
    ApiChapterConfig chapterApiConfig;
    AntiCrawlerConfig antiCrawlerConfig;

    static RuleExecutionConfig fromPlugin(const Plugin& plugin);
};

/// XPath-based strategy, the one almost every published rule uses.
class XPathRuleStrategy {
public:
    /// Builds the search request. `@keyword` is replaced with the encoded
    /// keyword; a POST rule sends the query as a form body instead.
    static PreparedRuleRequest prepareSearchRequest(const RuleExecutionConfig& config,
                                                   const std::string& keyword,
                                                   RuleError& error);

    static PreparedRuleRequest prepareChapterRequest(const RuleExecutionConfig& config,
                                                    const std::string& source,
                                                    RuleError& error);

    static RuleSearchResult parseSearch(const std::string& raw,
                                        const RuleExecutionConfig& config);

    static RuleChapterResult parseChapters(const std::string& raw,
                                           const RuleExecutionConfig& config);

    /// True when `raw` looks like a challenge page rather than a result page.
    static bool detectsCaptchaChallenge(const std::string& raw,
                                        const AntiCrawlerConfig& config);

    /// Validates every selector a rule declares, for the editor.
    static std::vector<std::string> validate(const RuleExecutionConfig& config);
};

/// API-based strategy: JSON request templates and JSONPath mapping.
class ApiRuleStrategy {
public:
    static PreparedRuleRequest prepareRequest(const ApiRequestConfig& config,
                                              const std::map<std::string, json>& variables,
                                              RuleError& error);

    static RuleSearchResult parseSearch(const std::string& raw, const ApiSearchConfig& config);

    static RuleChapterResult parseChapters(const std::string& raw, const ApiChapterConfig& config,
                                           const std::string& source, const std::string& baseUrl);

    static std::vector<std::string> validateSearch(const ApiSearchConfig& config);
    static std::vector<std::string> validateChapter(const ApiChapterConfig& config);
};

/// The restricted JSONPath dialect the API rules use: `$`, `.name`, `[0]`,
/// `[*]`, `['quoted']`. Anything else is rejected, exactly as Kazumi does.
namespace JsonPath {
/// Throws std::runtime_error with a readable message when `expression` uses a
/// construct outside the dialect.
void validate(const std::string& expression);
/// Every value `expression` selects in `document`.
std::vector<json> read(const json& document, const std::string& expression);
/// The first value, or a null json when nothing matches.
json readFirst(const json& document, const std::string& expression);
}  // namespace JsonPath

/// Renders `@name` placeholders. `encode` percent-encodes the substituted
/// value, which is what a URL template needs.
std::string renderTemplate(const std::string& templateText,
                           const std::map<std::string, json>& variables, bool encode,
                           std::string& error);

/// Resolves an episode href against the rule's base URL, the way Kazumi's
/// `normalizeEpisodeUrl` does: absolute stays absolute, relative resolves
/// against the base, and an http/https mismatch on the same host adopts the
/// base's scheme. Empty query and fragment are dropped.
std::string normalizeEpisodeUrl(const std::string& baseUrl, const std::string& raw);

/// Identity key for comparing normalised episode URLs; ignores trailing
/// slashes in the path so the same page is not listed twice.
std::string episodeUrlKey(const std::string& url);

/// Runs a rule end to end. The default executor performs real HTTP through
/// HttpClient with the rule's User-Agent, Referer and stored cookies.
class RuleEngine {
public:
    explicit RuleEngine(RuleRequestExecutor executor = nullptr);

    RuleSearchResult search(const Plugin& plugin, const std::string& keyword);
    RuleChapterResult queryChapters(const Plugin& plugin, const std::string& source);

    /// Parses a page that was already fetched (for example the one a captcha
    /// flow harvested), skipping one network round trip. Returns false when
    /// the page does not parse into results.
    bool tryParseHarvestedSearch(const Plugin& plugin, const std::string& raw,
                                 RuleSearchResult& out);

    void setExecutor(RuleRequestExecutor executor) { executor_ = std::move(executor); }

private:
    RuleRequestExecutor executor_;
};

/// Stores and loads the user's rule set, one JSON file per rule under the
/// data directory, plus the enable/disable flags.
class PluginRepository {
public:
    static PluginRepository& instance();

    /// Loads every rule from disk. Safe to call more than once.
    void load();
    bool save(const Plugin& plugin);
    bool remove(const std::string& name);

    std::vector<Plugin> all() const;
    std::vector<Plugin> enabled() const;
    /// Looks a rule up by name, case-insensitively.
    bool find(const std::string& name, Plugin& out) const;
    bool exists(const std::string& name) const;

    bool isEnabled(const std::string& name) const;
    void setEnabled(const std::string& name, bool enabled);

    /// Adds or replaces rules, keeping the enabled flag of an existing one.
    /// Returns how many were added and how many replaced.
    void upsert(const std::vector<Plugin>& plugins, int* added = nullptr, int* updated = nullptr);

    size_t count() const;

private:
    PluginRepository();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace animes5
