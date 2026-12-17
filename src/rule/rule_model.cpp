// AnimeS5 - Kazumi-compatible rule model implementation.
#include "rule_model.hpp"

#include <algorithm>
#include <cctype>
#include <regex>
#include <set>

#include "../core/http.hpp"
#include "../core/logger.hpp"
#include "../core/util.hpp"

namespace animes5 {
namespace {

/// Reads a field that may be a string, a number or a bool, the way a rule
/// written by hand in JSON tends to be ("version": 1.6 and "version": "1.6"
/// both occur in the repository).
std::string asString(const json& value, const char* key, const std::string& fallback = "") {
    auto it = value.find(key);
    if (it == value.end() || it->is_null()) return fallback;
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number_integer() || it->is_number_unsigned()) {
        return std::to_string(it->get<long long>());
    }
    if (it->is_number_float()) return formatDouble(it->get<double>(), 1);
    if (it->is_boolean()) return it->get<bool>() ? "true" : "false";
    return fallback;
}

bool asBool(const json& value, const char* key, bool fallback) {
    auto it = value.find(key);
    if (it == value.end() || it->is_null()) return fallback;
    if (it->is_boolean()) return it->get<bool>();
    if (it->is_number()) return it->get<double>() != 0.0;
    if (it->is_string()) {
        const std::string text = toLower(it->get<std::string>());
        return text == "true" || text == "1" || text == "yes";
    }
    return fallback;
}

int asInt(const json& value, const char* key, int fallback) {
    auto it = value.find(key);
    if (it == value.end() || it->is_null()) return fallback;
    if (it->is_number()) return static_cast<int>(it->get<double>());
    if (it->is_string()) return parseInt(it->get<std::string>(), fallback);
    return fallback;
}

std::map<std::string, std::string> asStringMap(const json& value, const char* key) {
    std::map<std::string, std::string> out;
    auto it = value.find(key);
    if (it == value.end() || !it->is_object()) return out;
    for (const auto& entry : it->items()) {
        if (entry.value().is_string()) {
            out[entry.key()] = entry.value().get<std::string>();
        } else if (entry.value().is_number() || entry.value().is_boolean()) {
            out[entry.key()] = entry.value().dump();
        }
    }
    return out;
}

json stringMapToJson(const std::map<std::string, std::string>& value) {
    json out = json::object();
    for (const auto& entry : value) out[entry.first] = entry.second;
    return out;
}

/// Decodes standard or URL-safe base64, with or without padding, ignoring any
/// whitespace a chat application wrapped the link with.
bool base64Decode(const std::string& input, std::string& out) {
    static const std::string alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string cleaned;
    cleaned.reserve(input.size());
    for (char c : input) {
        if (std::isspace(static_cast<unsigned char>(c))) continue;
        if (c == '-') {
            cleaned += '+';
        } else if (c == '_') {
            cleaned += '/';
        } else if (c == '=') {
            continue;  // padding is optional on input
        } else {
            cleaned += c;
        }
    }
    if (cleaned.empty()) return false;

    int buffer = 0;
    int bits = 0;
    out.clear();
    out.reserve(cleaned.size() * 3 / 4);
    for (char c : cleaned) {
        const size_t index = alphabet.find(c);
        if (index == std::string::npos) return false;
        buffer = (buffer << 6) | static_cast<int>(index);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((buffer >> bits) & 0xFF);
        }
    }
    return true;
}

/// The scheme a Kazumi share link starts with, matched case-insensitively and
/// with the optional "//".
bool matchScheme(const std::string& input, size_t position, size_t& schemeEnd) {
    static const std::string prefix = "kazumi:";
    if (position + prefix.size() > input.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(input[position + i])) != prefix[i]) {
            return false;
        }
    }
    size_t end = position + prefix.size();
    if (end + 1 < input.size() && input[end] == '/' && input[end + 1] == '/') end += 2;
    schemeEnd = end;
    return true;
}

}  // namespace

std::string RuleMode::normalize(const std::string& value) {
    return value == kApi ? kApi : kXpath;
}

std::string ApiBodyType::normalize(const std::string& value) {
    if (value == kJson) return kJson;
    if (value == kForm) return kForm;
    return kNone;
}

std::string ApiChapterFormat::normalize(const std::string& value) {
    return value == kDelimited ? kDelimited : kNested;
}

// --------------------------------------------------------- ApiRequestConfig ---

ApiRequestConfig ApiRequestConfig::fromJson(const json& value) {
    ApiRequestConfig config;
    if (!value.is_object()) return config;
    config.method = toUpper(asString(value, "method", "GET"));
    config.url = asString(value, "url");
    config.headers = asStringMap(value, "headers");
    config.query = asStringMap(value, "query");
    config.bodyType = ApiBodyType::normalize(asString(value, "bodyType"));
    auto body = value.find("body");
    if (body != value.end() && !body->is_null()) config.body = *body;
    return config;
}

json ApiRequestConfig::toJson() const {
    json out = json::object();
    out["method"] = toUpper(method);
    out["url"] = url;
    if (!headers.empty()) out["headers"] = stringMapToJson(headers);
    if (!query.empty()) out["query"] = stringMapToJson(query);
    if (bodyType != ApiBodyType::kNone) {
        out["bodyType"] = bodyType;
        if (!body.is_null()) out["body"] = body;
    }
    return out;
}

// ----------------------------------------------------------- ApiSearchConfig ---

ApiSearchConfig ApiSearchConfig::fromJson(const json& value) {
    ApiSearchConfig config;
    if (!value.is_object()) return config;
    auto request = value.find("request");
    if (request != value.end()) config.request = ApiRequestConfig::fromJson(*request);
    config.listPath = asString(value, "listPath", config.listPath);
    config.namePath = asString(value, "namePath", config.namePath);
    config.sourcePath = asString(value, "sourcePath", config.sourcePath);
    config.sourceTemplate = trim(asString(value, "sourceTemplate"));
    return config;
}

json ApiSearchConfig::toJson() const {
    json out = json::object();
    out["request"] = request.toJson();
    out["listPath"] = listPath;
    out["namePath"] = namePath;
    out["sourcePath"] = sourcePath;
    if (!sourceTemplate.empty()) out["sourceTemplate"] = sourceTemplate;
    return out;
}

// ------------------------------------------------------ ApiEpisodePageConfig ---

ApiEpisodePageConfig ApiEpisodePageConfig::fromJson(const json& value) {
    ApiEpisodePageConfig config;
    if (!value.is_object()) return config;
    config.url = asString(value, "url");
    config.query = asStringMap(value, "query");
    return config;
}

json ApiEpisodePageConfig::toJson() const {
    json out = json::object();
    out["url"] = url;
    out["query"] = stringMapToJson(query);
    return out;
}

// ---------------------------------------------------------- ApiChapterConfig ---

ApiChapterConfig ApiChapterConfig::fromJson(const json& value) {
    ApiChapterConfig config;
    if (!value.is_object()) return config;
    auto request = value.find("request");
    if (request != value.end()) config.request = ApiRequestConfig::fromJson(*request);
    config.format = ApiChapterFormat::normalize(asString(value, "format"));

    config.roadsPath = asString(value, "roadsPath", config.roadsPath);
    config.roadNamePath = asString(value, "roadNamePath", config.roadNamePath);
    config.episodesPath = asString(value, "episodesPath", config.episodesPath);
    config.episodeNamePath = asString(value, "episodeNamePath", config.episodeNamePath);
    config.episodeUrlPath = asString(value, "episodeUrlPath", config.episodeUrlPath);

    config.roadNamesPath = asString(value, "roadNamesPath");
    config.roadEpisodesPath = asString(value, "roadEpisodesPath");
    config.roadSeparator = asString(value, "roadSeparator", config.roadSeparator);
    config.episodeSeparator = asString(value, "episodeSeparator", config.episodeSeparator);
    config.fieldSeparator = asString(value, "fieldSeparator", config.fieldSeparator);

    config.variables = asStringMap(value, "variables");

    auto page = value.find("episodePage");
    if (page != value.end() && page->is_object()) {
        config.hasEpisodePage = true;
        config.episodePage = ApiEpisodePageConfig::fromJson(*page);
    }
    return config;
}

json ApiChapterConfig::toJson() const {
    json out = json::object();
    out["request"] = request.toJson();
    out["format"] = format;

    // Persisting re-serialises every rule, so a customised inactive side has
    // to survive even while `format` points at the other one.
    const bool hasNestedConfig = roadsPath != "$.data.roads[*]" || roadNamePath != "$.name" ||
                                 episodesPath != "$.episodes[*]" ||
                                 episodeNamePath != "$.name" || episodeUrlPath != "$.url";
    const bool hasDelimitedConfig = !roadNamesPath.empty() || !roadEpisodesPath.empty();

    if (format == ApiChapterFormat::kNested || hasNestedConfig) {
        out["roadsPath"] = roadsPath;
        out["roadNamePath"] = roadNamePath;
        out["episodesPath"] = episodesPath;
        out["episodeNamePath"] = episodeNamePath;
        out["episodeUrlPath"] = episodeUrlPath;
    }
    if (format == ApiChapterFormat::kDelimited || hasDelimitedConfig) {
        out["roadNamesPath"] = roadNamesPath;
        out["roadEpisodesPath"] = roadEpisodesPath;
        out["roadSeparator"] = roadSeparator;
        out["episodeSeparator"] = episodeSeparator;
        out["fieldSeparator"] = fieldSeparator;
    }
    if (!variables.empty()) out["variables"] = stringMapToJson(variables);
    if (hasEpisodePage) out["episodePage"] = episodePage.toJson();
    return out;
}

// ------------------------------------------------------- AntiCrawlerConfig ---

AntiCrawlerConfig AntiCrawlerConfig::fromJson(const json& value) {
    AntiCrawlerConfig config;
    if (!value.is_object()) return config;
    config.enabled = asBool(value, "enabled", false);
    config.captchaType = asInt(value, "captchaType", CaptchaType::kImageCaptcha);
    config.captchaImage = asString(value, "captchaImage");
    config.captchaInput = asString(value, "captchaInput");
    config.captchaButton = asString(value, "captchaButton");
    config.captchaDetectType = asInt(value, "captchaDetectType", CaptchaDetectType::kXpath);
    config.captchaDetectValue = asString(value, "captchaDetectValue");
    config.captchaScript = asString(value, "captchaScript");
    return config;
}

AntiCrawlerConfig AntiCrawlerConfig::empty() { return AntiCrawlerConfig(); }

json AntiCrawlerConfig::toJson() const {
    json out = json::object();
    out["enabled"] = enabled;
    out["captchaType"] = captchaType;
    out["captchaImage"] = captchaImage;
    out["captchaInput"] = captchaInput;
    out["captchaButton"] = captchaButton;
    out["captchaDetectType"] = captchaDetectType;
    out["captchaDetectValue"] = captchaDetectValue;
    out["captchaScript"] = captchaScript;
    return out;
}

// ------------------------------------------------------------------ Plugin ---

Plugin Plugin::fromJson(const json& value) {
    Plugin plugin;
    if (!value.is_object()) return plugin;

    plugin.api = asString(value, "api", "1");
    plugin.type = asString(value, "type", "anime");
    plugin.name = asString(value, "name");
    plugin.version = asString(value, "version");
    plugin.muliSources = asBool(value, "muliSources", true);
    plugin.useWebview = asBool(value, "useWebview", true);
    plugin.useNativePlayer = asBool(value, "useNativePlayer", true);
    plugin.usePost = asBool(value, "usePost", false);
    plugin.useLegacyParser = asBool(value, "useLegacyParser", false);
    plugin.adBlocker = asBool(value, "adBlocker", false);
    plugin.userAgent = asString(value, "userAgent");
    // The repository spells the base URL in upper case; rules edited by hand
    // sometimes use the lower-case form, so both are accepted.
    plugin.baseUrl = asString(value, "baseURL");
    if (plugin.baseUrl.empty()) plugin.baseUrl = asString(value, "baseUrl");
    plugin.searchURL = asString(value, "searchURL");
    if (plugin.searchURL.empty()) plugin.searchURL = asString(value, "searchUrl");
    plugin.searchList = asString(value, "searchList");
    plugin.searchName = asString(value, "searchName");
    plugin.searchResult = asString(value, "searchResult");
    plugin.chapterRoads = asString(value, "chapterRoads");
    plugin.chapterResult = asString(value, "chapterResult");
    plugin.referer = asString(value, "referer");

    plugin.searchMode = RuleMode::normalize(asString(value, "searchMode"));
    plugin.chapterMode = RuleMode::normalize(asString(value, "chapterMode"));

    auto searchApi = value.find("searchApiConfig");
    if (searchApi != value.end() && searchApi->is_object()) {
        plugin.searchApiConfig = ApiSearchConfig::fromJson(*searchApi);
    }
    auto chapterApi = value.find("chapterApiConfig");
    if (chapterApi != value.end() && chapterApi->is_object()) {
        plugin.chapterApiConfig = ApiChapterConfig::fromJson(*chapterApi);
    }
    auto antiCrawler = value.find("antiCrawlerConfig");
    if (antiCrawler != value.end() && antiCrawler->is_object()) {
        plugin.antiCrawlerConfig = AntiCrawlerConfig::fromJson(*antiCrawler);
    }

    plugin.deprecated = asBool(value, "deprecated", false);
    plugin.requiresNewerClient = parseInt(plugin.api, 1) > kRuleApiLevel;
    return plugin;
}

Plugin Plugin::fromTemplate() {
    Plugin plugin;
    plugin.api = std::to_string(kRuleApiLevel);
    return plugin;
}

json Plugin::toJson() const {
    json out = json::object();
    out["api"] = api;
    out["type"] = type;
    out["name"] = name;
    out["version"] = version;
    out["muliSources"] = muliSources;
    out["useWebview"] = useWebview;
    out["useNativePlayer"] = useNativePlayer;
    out["usePost"] = usePost;
    out["useLegacyParser"] = useLegacyParser;
    out["adBlocker"] = adBlocker;
    out["userAgent"] = userAgent;
    out["baseURL"] = baseUrl;
    out["searchURL"] = searchURL;
    out["searchList"] = searchList;
    out["searchName"] = searchName;
    out["searchResult"] = searchResult;
    out["chapterRoads"] = chapterRoads;
    out["chapterResult"] = chapterResult;
    out["referer"] = referer;
    out["searchMode"] = searchMode;
    out["chapterMode"] = chapterMode;

    // A configured API section must survive a round trip even while the mode
    // points at XPath, so a user can switch modes without losing the config.
    if (searchMode == RuleMode::kApi || !searchApiConfig.request.url.empty()) {
        out["searchApiConfig"] = searchApiConfig.toJson();
    }
    if (chapterMode == RuleMode::kApi || !chapterApiConfig.request.url.empty()) {
        out["chapterApiConfig"] = chapterApiConfig.toJson();
    }
    out["antiCrawlerConfig"] = antiCrawlerConfig.toJson();
    if (deprecated) out["deprecated"] = true;
    return out;
}

std::string Plugin::nameKey() const { return toLower(name); }

std::vector<std::string> Plugin::validate() const {
    std::vector<std::string> problems;
    if (trim(name).empty()) problems.emplace_back("规则名称不能为空");
    if (!baseUrl.empty() && !isValidHttpUrl(baseUrl)) {
        problems.emplace_back("基础地址必须是有效的 HTTP/HTTPS 地址");
    }

    if (searchMode == RuleMode::kApi) {
        if (trim(searchApiConfig.request.url).empty()) {
            problems.emplace_back("API 搜索模式的请求地址不能为空");
        }
    } else {
        if (trim(searchURL).empty()) problems.emplace_back("搜索地址不能为空");
        if (trim(searchList).empty()) problems.emplace_back("搜索结果列表 XPath 不能为空");
        if (trim(searchName).empty()) problems.emplace_back("条目名称 XPath 不能为空");
        if (trim(searchResult).empty()) problems.emplace_back("条目链接 XPath 不能为空");
    }

    if (chapterMode == RuleMode::kApi) {
        if (trim(chapterApiConfig.request.url).empty()) {
            problems.emplace_back("API 章节模式的请求地址不能为空");
        }
    } else {
        if (trim(chapterRoads).empty()) problems.emplace_back("播放线路列表 XPath 不能为空");
        if (trim(chapterResult).empty()) problems.emplace_back("剧集列表 XPath 不能为空");
    }

    return problems;
}

RuleCatalogEntry RuleCatalogEntry::fromJson(const json& value) {
    RuleCatalogEntry entry;
    if (!value.is_object()) return entry;
    entry.name = asString(value, "name");
    entry.version = asString(value, "version");
    entry.author = asString(value, "author");
    entry.useNativePlayer = asBool(value, "useNativePlayer", true);
    entry.antiCrawlerEnabled = asBool(value, "antiCrawlerEnabled", false);
    auto lastUpdate = value.find("lastUpdate");
    if (lastUpdate != value.end() && lastUpdate->is_number()) {
        entry.lastUpdate = static_cast<long long>(lastUpdate->get<double>());
    }
    return entry;
}

// ------------------------------------------------------------------ import ---

bool decodeRuleLink(const std::string& payload, json& out) {
    // A share link is base64 of a JSON rule. It may be percent-encoded by the
    // app that handed it over, and chat applications wrap it across lines.
    std::string decoded = payload;
    if (decoded.find('%') != std::string::npos) {
        std::string unescaped;
        unescaped.reserve(decoded.size());
        for (size_t i = 0; i < decoded.size(); ++i) {
            if (decoded[i] == '%' && i + 2 < decoded.size() &&
                std::isxdigit(static_cast<unsigned char>(decoded[i + 1])) &&
                std::isxdigit(static_cast<unsigned char>(decoded[i + 2]))) {
                const std::string hex = decoded.substr(i + 1, 2);
                unescaped += static_cast<char>(std::stoi(hex, nullptr, 16));
                i += 2;
            } else {
                unescaped += decoded[i];
            }
        }
        decoded = unescaped;
    }

    std::string bytes;
    if (!base64Decode(decoded, bytes)) return false;
    try {
        out = json::parse(bytes);
        return out.is_object();
    } catch (const std::exception&) {
        return false;
    }
}

namespace {

/// Appends one parsed entry, or records why it could not be used.
void parseEntry(const json& entry, size_t index, std::vector<Plugin>& plugins,
                std::vector<std::string>& failures) {
    try {
        json resolved = entry;
        if (entry.is_string()) {
            // An array element may itself be a share link.
            const std::string text = entry.get<std::string>();
            json decoded;
            if (!decodeRuleLink(text, decoded)) {
                failures.push_back("第 " + std::to_string(index) + " 条：规则链接内容必须是 JSON object");
                return;
            }
            resolved = decoded;
        }
        if (!resolved.is_object()) {
            failures.push_back("第 " + std::to_string(index) + " 条：规则必须是 JSON object 或 kazumi:// 链接");
            return;
        }

        Plugin plugin = Plugin::fromJson(resolved);
        if (trim(plugin.name).empty()) {
            failures.push_back("第 " + std::to_string(index) + " 条：规则名称不能为空");
            return;
        }
        if (plugin.requiresNewerClient) {
            failures.push_back("第 " + std::to_string(index) + " 条：规则需要更高版本客户端");
            return;
        }
        plugins.push_back(std::move(plugin));
    } catch (const std::exception& error) {
        failures.push_back("第 " + std::to_string(index) + " 条：" + error.what());
    }
}

}  // namespace

PluginImportResult parsePluginImport(const std::string& input) {
    PluginImportResult result;
    const std::string value = trim(input);
    if (value.empty()) {
        result.failures.emplace_back("导入内容为空");
        return result;
    }

    bool decodedAsJson = false;
    json parsed;
    try {
        parsed = json::parse(value);
        decodedAsJson = true;
    } catch (const std::exception&) {
        // Not JSON: it may still be a share link, or prose containing one.
    }

    if (decodedAsJson) {
        if (parsed.is_array()) {
            for (size_t i = 0; i < parsed.size(); ++i) parseEntry(parsed[i], i + 1, result.plugins, result.failures);
        } else {
            parseEntry(parsed, 1, result.plugins, result.failures);
        }
    } else {
        // Every "kazumi:" occurrence starts a segment that runs to the next one.
        std::vector<std::pair<size_t, size_t>> schemes;  // (scheme start, payload start)
        for (size_t i = 0; i + 6 <= value.size(); ++i) {
            size_t payloadStart = 0;
            if (matchScheme(value, i, payloadStart)) {
                schemes.emplace_back(i, payloadStart);
                i = payloadStart - 1;
            }
        }
        if (schemes.empty()) {
            result.failures.emplace_back("未找到有效的 JSON 或 kazumi:// 规则链接");
            return result;
        }
        for (size_t s = 0; s < schemes.size(); ++s) {
            const size_t payloadStart = schemes[s].second;
            const size_t payloadEnd = s + 1 < schemes.size() ? schemes[s + 1].first : value.size();
            const std::string payload = value.substr(payloadStart, payloadEnd - payloadStart);

            // Prose often follows the link, so try progressively shorter
            // prefixes at every whitespace boundary until one decodes.
            std::vector<std::string> candidates;
            candidates.push_back(payload);
            for (size_t i = payload.size(); i > 0; --i) {
                if (std::isspace(static_cast<unsigned char>(payload[i - 1]))) {
                    const std::string prefix = payload.substr(0, i - 1);
                    if (!trim(prefix).empty() && prefix != candidates.back()) {
                        candidates.push_back(prefix);
                    }
                }
            }

            bool decoded = false;
            for (const auto& candidate : candidates) {
                json rule;
                if (decodeRuleLink(candidate, rule)) {
                    parseEntry(rule, s + 1, result.plugins, result.failures);
                    decoded = true;
                    break;
                }
            }
            if (!decoded) {
                result.failures.push_back("第 " + std::to_string(s + 1) + " 条：无效的 Kazumi 规则链接");
            }
        }
    }

    // Deduplicate by name, keeping the last occurrence as Kazumi does.
    std::vector<Plugin> unique;
    std::set<std::string> seen;
    for (auto it = result.plugins.rbegin(); it != result.plugins.rend(); ++it) {
        if (seen.insert(it->nameKey()).second) unique.push_back(*it);
    }
    result.duplicateCount = static_cast<int>(result.plugins.size() - unique.size());
    std::reverse(unique.begin(), unique.end());
    result.plugins = std::move(unique);
    return result;
}

}  // namespace animes5
