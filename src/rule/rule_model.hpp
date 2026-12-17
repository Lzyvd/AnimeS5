// AnimeS5 - Kazumi-compatible rule model.
//
// A rule is the JSON document Kazumi's rule repository publishes. This header
// mirrors that schema field for field, so a rule written for Kazumi loads
// here unchanged and a rule edited here still imports into Kazumi.
#pragma once

#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace animes5 {

using json = nlohmann::json;

/// The rule API level this build understands. A rule that declares a higher
/// level is still imported, but flagged so the user knows it may not work.
constexpr int kRuleApiLevel = 10;

/// How a rule reaches its data.
namespace RuleMode {
constexpr const char* kXpath = "xpath";
constexpr const char* kApi = "api";
/// Anything that is not exactly "api" is XPath, which is what Kazumi does.
std::string normalize(const std::string& value);
}  // namespace RuleMode

/// Body encoding of an API-mode request.
namespace ApiBodyType {
constexpr const char* kNone = "none";
constexpr const char* kJson = "json";
constexpr const char* kForm = "form";
std::string normalize(const std::string& value);
}  // namespace ApiBodyType

/// Shape of an API-mode chapter response.
namespace ApiChapterFormat {
constexpr const char* kNested = "nested";
constexpr const char* kDelimited = "delimited";
std::string normalize(const std::string& value);
}  // namespace ApiChapterFormat

/// Anti-crawler verification kinds.
namespace CaptchaType {
constexpr int kImageCaptcha = 1;    ///< show the image, user types the answer
constexpr int kAutoClickButton = 2; ///< click the button automatically
constexpr int kCustomJavaScript = 3;///< run the rule's script
}  // namespace CaptchaType

/// How a challenge page is recognised.
namespace CaptchaDetectType {
constexpr int kXpath = 1;
constexpr int kText = 2;
constexpr int kRegex = 3;
}  // namespace CaptchaDetectType

/// One API-mode request: where to send it and what to send.
struct ApiRequestConfig {
    std::string method = "GET";
    std::string url;
    std::map<std::string, std::string> headers;
    std::map<std::string, std::string> query;
    std::string bodyType = ApiBodyType::kNone;
    json body;  ///< null when there is none

    static ApiRequestConfig fromJson(const json& value);
    json toJson() const;
};

/// API-mode search: the request plus the JSONPaths that read the response.
struct ApiSearchConfig {
    ApiRequestConfig request;
    std::string listPath = "$.data[*]";
    std::string namePath = "$.name";
    std::string sourcePath = "$.url";
    /// Detail page URL built by substituting `@source`; empty keeps the raw value.
    std::string sourceTemplate;

    static ApiSearchConfig fromJson(const json& value);
    json toJson() const;
};

/// Builds the final playback page URL from the chapter response.
struct ApiEpisodePageConfig {
    std::string url;
    std::map<std::string, std::string> query;

    static ApiEpisodePageConfig fromJson(const json& value);
    json toJson() const;
};

/// API-mode chapters: either a nested JSON document or delimited strings.
struct ApiChapterConfig {
    ApiRequestConfig request;
    std::string format = ApiChapterFormat::kNested;

    // Nested mapping.
    std::string roadsPath = "$.data.roads[*]";
    std::string roadNamePath = "$.name";
    std::string episodesPath = "$.episodes[*]";
    std::string episodeNamePath = "$.name";
    std::string episodeUrlPath = "$.url";

    // Delimited mapping.
    std::string roadNamesPath;
    std::string roadEpisodesPath;
    std::string roadSeparator = "$$$";
    std::string episodeSeparator = "#";
    std::string fieldSeparator = "$";

    /// Named JSONPath captures exposed as template variables to `episodePage`.
    std::map<std::string, std::string> variables;
    /// Present when the rule builds the playback page instead of reading a URL.
    bool hasEpisodePage = false;
    ApiEpisodePageConfig episodePage;

    static ApiChapterConfig fromJson(const json& value);
    json toJson() const;
};

/// Anti-crawler verification, only consulted for XPath search responses.
struct AntiCrawlerConfig {
    bool enabled = false;
    int captchaType = CaptchaType::kImageCaptcha;
    std::string captchaImage;
    std::string captchaInput;
    std::string captchaButton;
    int captchaDetectType = CaptchaDetectType::kXpath;
    std::string captchaDetectValue;
    std::string captchaScript;

    static AntiCrawlerConfig fromJson(const json& value);
    /// The disabled configuration a rule without the section gets.
    static AntiCrawlerConfig empty();
    json toJson() const;
};

/// A complete rule, exactly as the repository stores it.
struct Plugin {
    std::string api = "1";
    std::string type = "anime";
    std::string name;
    std::string version;

    /// The site publishes several playback lines ("播放线路"). The spelling is
    /// Kazumi's, kept so rules round-trip unchanged.
    bool muliSources = true;

    // Legacy fields kept for import/export compatibility.
    bool useWebview = true;
    bool useNativePlayer = true;

    bool usePost = false;
    bool useLegacyParser = false;
    bool adBlocker = false;
    std::string userAgent;
    std::string baseUrl;
    std::string searchURL;
    std::string searchList;
    std::string searchName;
    std::string searchResult;
    std::string chapterRoads;
    std::string chapterResult;
    std::string referer;

    std::string searchMode = RuleMode::kXpath;
    std::string chapterMode = RuleMode::kXpath;
    ApiSearchConfig searchApiConfig;
    ApiChapterConfig chapterApiConfig;
    AntiCrawlerConfig antiCrawlerConfig;

    /// True when the repository marked the rule as retired.
    bool deprecated = false;
    /// Set when the rule asks for an API level this build does not implement.
    bool requiresNewerClient = false;

    static Plugin fromJson(const json& value);
    /// A blank rule for the editor, at the current API level.
    static Plugin fromTemplate();
    json toJson() const;

    bool usesApiSearch() const { return searchMode == RuleMode::kApi; }
    bool usesApiChapters() const { return chapterMode == RuleMode::kApi; }

    /// Lower-cased name, the identity a rule is deduplicated by.
    std::string nameKey() const;

    /// Problems that make the rule unusable, in the order the editor shows them.
    std::vector<std::string> validate() const;
    /// True when `validate()` is empty.
    bool isValid() const { return validate().empty(); }
};

/// One entry of the repository's index.json.
struct RuleCatalogEntry {
    std::string name;
    std::string version;
    std::string author;
    bool useNativePlayer = true;
    bool antiCrawlerEnabled = false;
    long long lastUpdate = 0;

    static RuleCatalogEntry fromJson(const json& value);
};

/// The outcome of parsing an import (JSON, a JSON array, or kazumi:// links).
struct PluginImportResult {
    std::vector<Plugin> plugins;
    std::vector<std::string> failures;
    int duplicateCount = 0;

    bool ok() const { return !plugins.empty(); }
};

/// Parses whatever the user pasted into the import box:
/// a single rule, an array of rules, or one or more `kazumi://` share links.
/// Duplicates by name keep the last one, as Kazumi does.
PluginImportResult parsePluginImport(const std::string& input);

/// Decodes one `kazumi://` payload (base64 of a JSON rule, optionally
/// deflate-compressed). Returns false when the payload is not decodable.
bool decodeRuleLink(const std::string& payload, json& out);

}  // namespace animes5
