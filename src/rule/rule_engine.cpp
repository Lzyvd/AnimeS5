// AnimeS5 - rule engine implementation.
#include "rule_engine.hpp"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>

#include <libxml/HTMLparser.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>

#include "../core/http.hpp"
#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"

namespace animes5 {
namespace {

// ------------------------------------------------------------ HTML helpers ---

/// An HTML document parsed by libxml2, with its XPath context. The document is
/// freed with the object; every node pointer handed out stays valid while the
/// object lives.
/// libxml2's global state has to be initialised once, before any worker thread
/// parses: concurrent first calls race inside the library and corrupt memory.
void ensureXmlRuntime() {
    static std::once_flag once;
    std::call_once(once, []() { xmlInitParser(); });
}

/// True when `text` is well-formed UTF-8 (no overlongs, no lone surrogates).
bool isValidUtf8(const std::string& text) {
    size_t i = 0;
    const size_t n = text.size();
    auto continuation = [&text, n](size_t at) {
        return at < n && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80;
    };
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF) {
            if (!continuation(i + 1)) return false;
            i += 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            if (i + 2 >= n || !continuation(i + 1) || !continuation(i + 2)) return false;
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            if (c == 0xE0 && c1 < 0xA0) return false;
            if (c == 0xED && c1 >= 0xA0) return false;
            i += 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            if (i + 3 >= n || !continuation(i + 1) || !continuation(i + 2) ||
                !continuation(i + 3)) {
                return false;
            }
            const unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
            if (c == 0xF0 && c1 < 0x90) return false;
            if (c == 0xF4 && c1 >= 0x90) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

/// The HTML is parsed as UTF-8 unconditionally. On some libxml2 builds (the
/// console's 2.13 with ICU) the HTML meta charset is not applied to a memory
/// buffer, and the parser falls back to ISO-8859-1: UTF-8 Chinese text comes
/// back double-encoded ("ç¬¬02é..."). The HTTP layer already transcoded the
/// page; normalise anything a caller handed us directly and make the encoding
/// explicit so every platform parses the same bytes identically.
std::string ensureUtf8Html(const std::string& html) {
    size_t start = 0;
    if (html.size() >= 3 && static_cast<unsigned char>(html[0]) == 0xEF &&
        static_cast<unsigned char>(html[1]) == 0xBB &&
        static_cast<unsigned char>(html[2]) == 0xBF) {
        start = 3;
    }
    std::string text = html.substr(start);
    if (isValidUtf8(text)) return text;

    // GBK/GB2312 pages are the common non-UTF-8 case; try the declared
    // charset first and then GB18030 as a forgiving fallback.
    const std::string declared = detectCharset("", text);
    std::string converted = toUtf8(text, declared);
    if (isValidUtf8(converted)) return converted;
    converted = toUtf8(text, "gb18030");
    if (isValidUtf8(converted)) return converted;
    return text;
}

class HtmlDocument {
public:
    explicit HtmlDocument(const std::string& input) {
        ensureXmlRuntime();
        const std::string html = ensureUtf8Html(input);
        // HTML_PARSE_NOERROR/NOWARNING keep malformed pages from spamming the
        // log; RECOVER is what lets a half-broken page still yield results.
        const int options = HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING |
                            HTML_PARSE_NONET | HTML_PARSE_NOBLANKS;
        document_ = htmlReadMemory(html.data(), static_cast<int>(html.size()), "rule.html",
                                   "UTF-8", options);
        if (document_ == nullptr) return;
        context_ = xmlXPathNewContext(document_);
        if (context_ == nullptr) {
            xmlFreeDoc(document_);
            document_ = nullptr;
        }
    }

    ~HtmlDocument() {
        if (context_ != nullptr) xmlXPathFreeContext(context_);
        if (document_ != nullptr) xmlFreeDoc(document_);
    }

    HtmlDocument(const HtmlDocument&) = delete;
    HtmlDocument& operator=(const HtmlDocument&) = delete;

    bool valid() const { return document_ != nullptr && context_ != nullptr; }
    xmlXPathContextPtr context() const { return context_; }

    /// Evaluates `expression` and returns the node set, or nullptr when the
    /// expression is not usable. The caller owns the returned object.
    xmlXPathObjectPtr eval(const std::string& expression) const {
        if (!valid()) return nullptr;
        return xmlXPathEvalExpression(reinterpret_cast<const xmlChar*>(expression.c_str()),
                                      context_);
    }

private:
    htmlDocPtr document_ = nullptr;
    xmlXPathContextPtr context_ = nullptr;
};

/// Text content of a node with the whitespace collapsed, which is what an
/// episode label or a title needs.
std::string nodeText(xmlNodePtr node) {
    if (node == nullptr) return "";
    xmlChar* content = xmlNodeGetContent(node);
    if (content == nullptr) return "";
    std::string text(reinterpret_cast<const char*>(content));
    xmlFree(content);
    return trim(collapseWhitespace(text));
}

/// The `href` (or `src`) attribute of a node.
std::string nodeHref(xmlNodePtr node) {
    if (node == nullptr) return "";
    for (const char* name : {"href", "src", "data-url", "data-href"}) {
        xmlChar* value = xmlGetProp(node, reinterpret_cast<const xmlChar*>(name));
        if (value != nullptr) {
            std::string result = trim(reinterpret_cast<const char*>(value));
            xmlFree(value);
            if (!result.empty()) return result;
        }
    }
    return "";
}

/// The outer HTML of a node, for the diagnostics log.
std::string nodeFragment(xmlNodePtr node) {
    if (node == nullptr) return "";
    xmlBufferPtr buffer = xmlBufferCreate();
    if (buffer == nullptr) return "";
    xmlNodeDump(buffer, node->doc, node, 0, 0);
    std::string out(reinterpret_cast<const char*>(xmlBufferContent(buffer)));
    xmlBufferFree(buffer);
    // A fragment can be long; the log only needs the head of it.
    return out.size() > 400 ? out.substr(0, 400) + "…" : out;
}

/// Rewrites a node-relative selector so a leading `/` or `//` stays inside the
/// current node. Kazumi rules write item fields (searchName / searchResult) and
/// chapterResult relative to each list node, using "//a" or "/div/text()" to
/// mean a descendant of that node; in libxml2 those start at the document root
/// instead. Every top-level `|` branch is rewritten: "//x" -> ".//x",
/// "/x" -> "./x". Selectors used at document level (searchList, chapterRoads)
/// are not passed through this.
std::string relativeXPath(const std::string& expression) {
    std::string out;
    out.reserve(expression.size() + 8);
    int brackets = 0;
    int parens = 0;
    char quote = 0;
    size_t start = 0;
    auto rewriteBranch = [&out](const std::string& branch) {
        size_t first = branch.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            out += branch;
            return;
        }
        const bool startsSlash = branch[first] == '/';
        out += branch.substr(0, first);
        if (startsSlash) out += '.';
        out += branch.substr(first);
    };
    for (size_t i = 0; i <= expression.size(); ++i) {
        const char c = i < expression.size() ? expression[i] : '|';
        if (quote != 0) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '\'' || c == '"') {
            quote = c;
            continue;
        }
        if (c == '[') ++brackets;
        else if (c == ']' && brackets > 0) --brackets;
        else if (c == '(') ++parens;
        else if (c == ')' && parens > 0) --parens;
        if (c == '|' && brackets == 0 && parens == 0) {
            if (i == expression.size()) break;
            rewriteBranch(expression.substr(start, i - start));
            out += '|';
            start = i + 1;
        }
    }
    rewriteBranch(expression.substr(start));
    return out;
}

/// Runs `expression` and collects the matched nodes. `ok` reports whether the
/// expression itself was usable, which is different from "matched nothing".
std::vector<xmlNodePtr> selectNodes(const HtmlDocument& document, const std::string& expression,
                                    bool& ok) {
    std::vector<xmlNodePtr> nodes;
    ok = false;
    if (trim(expression).empty()) return nodes;

    xmlXPathObjectPtr result = document.eval(expression);
    if (result == nullptr) return nodes;
    ok = true;
    if (result->nodesetval != nullptr) {
        nodes.reserve(result->nodesetval->nodeNr);
        for (int i = 0; i < result->nodesetval->nodeNr; ++i) {
            nodes.push_back(result->nodesetval->nodeTab[i]);
        }
    }
    xmlXPathFreeObject(result);
    return nodes;
}

/// The first node `expression` selects inside `parent`, or nullptr.
xmlNodePtr selectFirst(const HtmlDocument& document, xmlNodePtr parent,
                       const std::string& expression, bool& ok) {
    ok = false;
    if (trim(expression).empty()) return nullptr;
    if (document.context() == nullptr) return nullptr;

    // Re-root the context at `parent` so a rule's relative selector behaves the
    // way it does in Kazumi, where each list node is queried on its own.
    const xmlNodePtr previous = document.context()->node;
    document.context()->node = parent;
    xmlXPathObjectPtr result = document.eval(relativeXPath(expression));
    document.context()->node = previous;

    if (result == nullptr) return nullptr;
    ok = true;
    xmlNodePtr node = nullptr;
    if (result->nodesetval != nullptr && result->nodesetval->nodeNr > 0) {
        node = result->nodesetval->nodeTab[0];
    }
    xmlXPathFreeObject(result);
    return node;
}

// --------------------------------------------------------------- JSONPath ---

/// One step of the restricted JSONPath dialect.
struct PathStep {
    enum class Kind { Name, Index, Wildcard } kind = Kind::Name;
    std::string name;
    size_t index = 0;
};

/// Splits an expression into steps, validating as it goes. Throws
/// std::runtime_error with a readable message, which the strategies turn into
/// a rule error.
std::vector<PathStep> parsePath(const std::string& expression) {
    if (expression.empty() || expression[0] != '$') {
        throw std::runtime_error("JSONPath 必须以 $ 开头: " + expression);
    }

    std::vector<PathStep> steps;
    size_t i = 1;
    while (i < expression.size()) {
        const char c = expression[i];
        if (c == '.') {
            ++i;
            const size_t start = i;
            while (i < expression.size() &&
                   (std::isalnum(static_cast<unsigned char>(expression[i])) ||
                    expression[i] == '_' || expression[i] == '$' || expression[i] == '-')) {
                ++i;
            }
            if (i == start) throw std::runtime_error("不支持的 JSONPath: " + expression);
            PathStep step;
            step.kind = PathStep::Kind::Name;
            step.name = expression.substr(start, i - start);
            steps.push_back(step);
            continue;
        }
        if (c == '[') {
            // Find the matching bracket, honouring quotes inside it.
            size_t end = std::string::npos;
            char quote = 0;
            bool escaped = false;
            for (size_t j = i + 1; j < expression.size(); ++j) {
                const char inner = expression[j];
                if (escaped) {
                    escaped = false;
                    continue;
                }
                if (inner == '\\') {
                    escaped = true;
                    continue;
                }
                if (quote != 0) {
                    if (inner == quote) quote = 0;
                    continue;
                }
                if (inner == '\'' || inner == '"') {
                    quote = inner;
                    continue;
                }
                if (inner == ']') {
                    end = j;
                    break;
                }
            }
            if (end == std::string::npos) {
                throw std::runtime_error("JSONPath 缺少 ]: " + expression);
            }
            const std::string content = trim(expression.substr(i + 1, end - i - 1));
            PathStep step;
            if (content == "*") {
                step.kind = PathStep::Kind::Wildcard;
            } else if (!content.empty() && std::all_of(content.begin(), content.end(), [](char d) {
                           return std::isdigit(static_cast<unsigned char>(d));
                       })) {
                step.kind = PathStep::Kind::Index;
                step.index = static_cast<size_t>(std::stoul(content));
            } else if (content.size() >= 2 &&
                       ((content.front() == '\'' && content.back() == '\'') ||
                        (content.front() == '"' && content.back() == '"'))) {
                step.kind = PathStep::Kind::Name;
                step.name = content.substr(1, content.size() - 2);
            } else {
                throw std::runtime_error("不支持的 JSONPath 片段: [" + content + "]");
            }
            steps.push_back(step);
            i = end + 1;
            continue;
        }
        throw std::runtime_error("不支持的 JSONPath: " + expression);
    }
    return steps;
}

/// Applies one step to every node in `current`.
std::vector<json> applyStep(const std::vector<json>& current, const PathStep& step) {
    std::vector<json> next;
    for (const auto& node : current) {
        switch (step.kind) {
            case PathStep::Kind::Name: {
                if (node.is_object()) {
                    auto it = node.find(step.name);
                    if (it != node.end()) next.push_back(*it);
                }
                break;
            }
            case PathStep::Kind::Index: {
                if (node.is_array() && step.index < node.size()) next.push_back(node[step.index]);
                break;
            }
            case PathStep::Kind::Wildcard: {
                if (node.is_array()) {
                    for (const auto& item : node) next.push_back(item);
                } else if (node.is_object()) {
                    for (const auto& item : node.items()) next.push_back(item.value());
                }
                break;
            }
        }
    }
    return next;
}

/// Renders a JSON value as the string a rule template substitutes.
std::string jsonToString(const json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_null()) return "";
    if (value.is_boolean()) return value.get<bool>() ? "true" : "false";
    if (value.is_number()) return value.dump();
    return value.dump();
}

std::string stringValue(const json& value) {
    if (value.is_null()) return "";
    if (value.is_string()) return trim(value.get<std::string>());
    return trim(jsonToString(value));
}

/// Renders a value that may itself contain `@name` references, walking into
/// arrays and objects the way Kazumi's `_renderValue` does.
json renderValue(const json& value, const std::map<std::string, json>& variables,
                 std::string& error) {
    if (value.is_string()) {
        const std::string text = value.get<std::string>();
        // A value that is exactly "@name" keeps the variable's own JSON type
        // (a number stays a number); anything else is rendered as text.
        if (text.size() > 1 && text[0] == '@') {
            bool isExactName = std::isalpha(static_cast<unsigned char>(text[1])) || text[1] == '_';
            for (size_t i = 2; isExactName && i < text.size(); ++i) {
                isExactName = std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_';
            }
            if (isExactName) {
                const std::string name = text.substr(1);
                auto it = variables.find(name);
                if (it == variables.end()) {
                    error = "缺少模板变量 @" + name;
                    return json();
                }
                return it->second;
            }
        }
        return renderTemplate(text, variables, false, error);
    }
    if (value.is_array()) {
        json out = json::array();
        for (const auto& item : value) out.push_back(renderValue(item, variables, error));
        return out;
    }
    if (value.is_object()) {
        json out = json::object();
        for (const auto& item : value.items()) {
            out[item.key()] = renderValue(item.value(), variables, error);
        }
        return out;
    }
    return value;
}

std::map<std::string, std::string> renderMap(const std::map<std::string, std::string>& input,
                                             const std::map<std::string, json>& variables,
                                             std::string& error) {
    std::map<std::string, std::string> out;
    for (const auto& entry : input) {
        const std::string key = renderTemplate(entry.first, variables, false, error);
        const json value = renderValue(json(entry.second), variables, error);
        out[key] = jsonToString(value);
    }
    return out;
}

bool isHttpScheme(const std::string& scheme) { return scheme == "http" || scheme == "https"; }

/// True when `url` parses as an absolute URL with a scheme and a host.
bool hasSchemeAndHost(const std::string& url, std::string& scheme, std::string& authority) {
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos || schemeEnd == 0) return false;
    scheme = toLower(url.substr(0, schemeEnd));
    const size_t authorityStart = schemeEnd + 3;
    const size_t authorityEnd = url.find_first_of("/?#", authorityStart);
    authority = url.substr(authorityStart, authorityEnd == std::string::npos
                                               ? std::string::npos
                                               : authorityEnd - authorityStart);
    return !authority.empty();
}

/// Splits a URL into its parts for rebuilds.
struct UrlParts {
    std::string scheme;
    std::string authority;
    std::string path;
    std::string query;
    std::string fragment;
    bool hasQuery = false;
    bool hasFragment = false;
};

UrlParts splitUrl(const std::string& url) {
    UrlParts parts;
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) {
        parts.path = url;
        return parts;
    }
    parts.scheme = url.substr(0, schemeEnd);
    const size_t authorityStart = schemeEnd + 3;
    const size_t authorityEnd = url.find_first_of("/?#", authorityStart);
    parts.authority = url.substr(authorityStart, authorityEnd == std::string::npos
                                                    ? std::string::npos
                                                    : authorityEnd - authorityStart);
    if (authorityEnd == std::string::npos) return parts;

    std::string rest = url.substr(authorityEnd);
    const size_t fragmentPos = rest.find('#');
    if (fragmentPos != std::string::npos) {
        parts.hasFragment = true;
        parts.fragment = rest.substr(fragmentPos + 1);
        rest = rest.substr(0, fragmentPos);
    }
    const size_t queryPos = rest.find('?');
    if (queryPos != std::string::npos) {
        parts.hasQuery = true;
        parts.query = rest.substr(queryPos + 1);
        rest = rest.substr(0, queryPos);
    }
    parts.path = rest;
    return parts;
}

std::string buildUrl(const UrlParts& parts) {
    if (parts.scheme.empty()) return parts.path;
    std::string out = parts.scheme + "://" + parts.authority + parts.path;
    if (parts.hasQuery && !parts.query.empty()) out += "?" + parts.query;
    if (parts.hasFragment && !parts.fragment.empty()) out += "#" + parts.fragment;
    return out;
}

/// Host and port of an authority, ignoring any userinfo.
std::string authorityHostPort(const std::string& authority) {
    const size_t at = authority.rfind('@');
    return at == std::string::npos ? authority : authority.substr(at + 1);
}

}  // namespace

// ------------------------------------------------------------- shared API ---

RuleExecutionConfig RuleExecutionConfig::fromPlugin(const Plugin& plugin) {
    RuleExecutionConfig config;
    config.pluginName = plugin.name;
    config.baseUrl = plugin.baseUrl;
    config.usePost = plugin.usePost;
    config.searchMode = plugin.searchMode;
    config.chapterMode = plugin.chapterMode;
    config.searchUrl = plugin.searchURL;
    config.searchList = plugin.searchList;
    config.searchName = plugin.searchName;
    config.searchResult = plugin.searchResult;
    config.chapterRoads = plugin.chapterRoads;
    config.chapterResult = plugin.chapterResult;
    config.searchApiConfig = plugin.searchApiConfig;
    config.chapterApiConfig = plugin.chapterApiConfig;
    config.antiCrawlerConfig = plugin.antiCrawlerConfig;
    return config;
}

std::string normalizeEpisodeUrl(const std::string& baseUrl, const std::string& raw) {
    const std::string trimmed = trim(raw);
    if (trimmed.empty()) return "";

    std::string rawScheme, rawAuthority;
    const bool rawIsAbsolute = hasSchemeAndHost(trimmed, rawScheme, rawAuthority);

    std::string baseScheme, baseAuthority;
    const bool hasValidBase = hasSchemeAndHost(trim(baseUrl), baseScheme, baseAuthority);

    std::string resolved;
    if (rawIsAbsolute) {
        resolved = trimmed;
    } else if (hasValidBase) {
        resolved = resolveUrl(trim(baseUrl), trimmed);
    } else {
        return trimmed;
    }

    std::string resolvedScheme, resolvedAuthority;
    if (!hasSchemeAndHost(resolved, resolvedScheme, resolvedAuthority)) return trimmed;

    UrlParts parts = splitUrl(resolved);

    // An http/https mismatch on the same host adopts the base's scheme, so a
    // rule whose links say http still works on a site that moved to https.
    if (hasValidBase && isHttpScheme(baseScheme) && isHttpScheme(resolvedScheme) &&
        resolvedScheme != baseScheme &&
        authorityHostPort(resolvedAuthority) == authorityHostPort(baseAuthority)) {
        parts.scheme = baseScheme;
    }

    return buildUrl(parts);
}

/// Decodes percent escapes and '+' (the form/query encoding urlEncode produces)
/// so a POST form value that was rendered into a query string is not encoded a
/// second time when the request body is built.
std::string percentDecode(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        const char c = value[i];
        if (c == '+') {
            out += ' ';
        } else if (c == '%' && i + 2 < value.size() &&
                   std::isxdigit(static_cast<unsigned char>(value[i + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(value[i + 2]))) {
            const std::string hex = value.substr(i + 1, 2);
            out += static_cast<char>(std::stoi(hex, nullptr, 16));
            i += 2;
        } else {
            out += c;
        }
    }
    return out;
}

std::string episodeUrlKey(const std::string& url) {
    size_t pathEnd = url.size();
    for (const char* separator : {"?", "#"}) {
        const size_t index = url.find(separator);
        if (index != std::string::npos && index < pathEnd) pathEnd = index;
    }
    size_t end = pathEnd;
    while (end > 0 && url[end - 1] == '/') --end;
    return url.substr(0, end) + url.substr(pathEnd);
}

std::string renderTemplate(const std::string& templateText,
                           const std::map<std::string, json>& variables, bool encode,
                           std::string& error) {
    // A placeholder only counts when it is not preceded by a word character,
    // so "/GV@source" still substitutes while "mail@host" does not. This is
    // scanned by hand because std::regex has no lookbehind.
    auto isWord = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    auto isNameStart = [](char c) {
        return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
    };

    std::string out;
    out.reserve(templateText.size());
    size_t i = 0;
    while (i < templateText.size()) {
        if (templateText[i] != '@' || (i > 0 && isWord(templateText[i - 1])) ||
            i + 1 >= templateText.size() || !isNameStart(templateText[i + 1])) {
            out += templateText[i++];
            continue;
        }

        size_t end = i + 1;
        while (end < templateText.size() && isWord(templateText[end])) ++end;
        const std::string name = templateText.substr(i + 1, end - i - 1);

        auto variable = variables.find(name);
        if (variable == variables.end()) {
            error = "缺少模板变量 @" + name;
            return templateText;
        }
        const std::string value = jsonToString(variable->second);
        out += encode ? urlEncode(value) : value;
        i = end;
    }
    return out;
}

namespace JsonPath {

void validate(const std::string& expression) { parsePath(expression); }

std::vector<json> read(const json& document, const std::string& expression) {
    const std::vector<PathStep> steps = parsePath(expression);
    std::vector<json> current{document};
    for (const auto& step : steps) {
        current = applyStep(current, step);
        if (current.empty()) break;
    }
    return current;
}

json readFirst(const json& document, const std::string& expression) {
    const std::vector<json> values = read(document, expression);
    return values.empty() ? json() : values.front();
}

}  // namespace JsonPath

// ------------------------------------------------------- XPathRuleStrategy ---

PreparedRuleRequest XPathRuleStrategy::prepareSearchRequest(const RuleExecutionConfig& config,
                                                           const std::string& keyword,
                                                           RuleError& error) {
    PreparedRuleRequest request;
    const std::string queryUrl = replaceAll(config.searchUrl, "@keyword", urlEncode(keyword));
    if (!isValidHttpUrl(queryUrl)) {
        error.kind = RuleErrorKind::InvalidRule;
        error.pluginName = config.pluginName;
        error.message = "搜索 URL 无效: " + queryUrl;
        return request;
    }

    if (!config.usePost) {
        request.method = "GET";
        request.url = queryUrl;
        request.includeCookies = true;
        return request;
    }

    // A POST rule keeps the path and sends the query as a form body.
    const UrlParts parts = splitUrl(queryUrl);
    request.method = "POST";
    request.url = parts.scheme + "://" + parts.authority + parts.path;
    request.bodyType = ApiBodyType::kForm;
    request.includeCookies = true;

    json fields = json::object();
    if (parts.hasQuery) {
        for (const auto& pair : split(parts.query, '&')) {
            const size_t equals = pair.find('=');
            if (equals == std::string::npos) {
                fields[percentDecode(pair)] = "";
            } else {
                fields[percentDecode(pair.substr(0, equals))] =
                    percentDecode(pair.substr(equals + 1));
            }
        }
    }
    request.body = fields;
    return request;
}

PreparedRuleRequest XPathRuleStrategy::prepareChapterRequest(const RuleExecutionConfig& config,
                                                            const std::string& source,
                                                            RuleError& error) {
    PreparedRuleRequest request;
    const std::string url = normalizeEpisodeUrl(config.baseUrl, source);
    if (!isValidHttpUrl(url)) {
        error.kind = RuleErrorKind::InvalidRule;
        error.pluginName = config.pluginName;
        error.message = "章节 URL 无效: " + url;
        return request;
    }
    request.method = "GET";
    request.url = url;
    // Chapter pages historically go out without stored cookies.
    request.includeCookies = false;
    return request;
}

bool XPathRuleStrategy::detectsCaptchaChallenge(const std::string& raw,
                                                const AntiCrawlerConfig& config) {
    if (!config.enabled) return false;

    const std::string detectValue = trim(config.captchaDetectValue);
    if (!detectValue.empty()) {
        switch (config.captchaDetectType) {
            case CaptchaDetectType::kText:
                return contains(raw, detectValue);
            case CaptchaDetectType::kRegex:
                return regexMatches(raw, detectValue);
            case CaptchaDetectType::kXpath:
            default: {
                HtmlDocument document(raw);
                if (!document.valid()) return false;
                bool ok = false;
                const auto nodes = selectNodes(document, detectValue, ok);
                return ok && !nodes.empty();
            }
        }
    }

    // Fall back to the two structural selectors a rule may declare.
    HtmlDocument document(raw);
    if (!document.valid()) return false;
    for (const std::string& expression : {config.captchaImage, config.captchaButton}) {
        if (trim(expression).empty()) continue;
        bool ok = false;
        const auto nodes = selectNodes(document, expression, ok);
        if (ok && !nodes.empty()) return true;
    }
    return false;
}

RuleSearchResult XPathRuleStrategy::parseSearch(const std::string& raw,
                                                const RuleExecutionConfig& config) {
    RuleSearchResult result;
    result.error.pluginName = config.pluginName;

    if (trim(config.searchList).empty()) {
        result.error.kind = RuleErrorKind::InvalidRule;
        result.error.message = "搜索结果列表 XPath 不能为空";
        return result;
    }

    HtmlDocument document(raw);
    if (!document.valid()) {
        result.error.kind = RuleErrorKind::SearchError;
        result.error.message = "HTML 响应没有根节点";
        return result;
    }

    if (detectsCaptchaChallenge(raw, config.antiCrawlerConfig)) {
        result.error.kind = RuleErrorKind::CaptchaRequired;
        result.error.message = config.pluginName + " 需要人机验证";
        return result;
    }

    bool listOk = false;
    const std::vector<xmlNodePtr> nodes = selectNodes(document, config.searchList, listOk);
    if (!listOk) {
        result.error.kind = RuleErrorKind::InvalidRule;
        result.error.message = "搜索结果列表 XPath 无效: " + config.searchList;
        return result;
    }

    for (size_t index = 0; index < nodes.size(); ++index) {
        xmlNodePtr node = nodes[index];
        bool nameOk = false;
        bool sourceOk = false;
        const xmlNodePtr nameNode = selectFirst(document, node, config.searchName, nameOk);
        if (!nameOk && !trim(config.searchName).empty()) {
            result.error.kind = RuleErrorKind::InvalidRule;
            result.error.message = "条目名称 XPath 无效: " + config.searchName;
            return result;
        }
        const xmlNodePtr sourceNode = selectFirst(document, node, config.searchResult, sourceOk);
        if (!sourceOk && !trim(config.searchResult).empty()) {
            result.error.kind = RuleErrorKind::InvalidRule;
            result.error.message = "条目链接 XPath 无效: " + config.searchResult;
            return result;
        }

        const std::string name = nodeText(nameNode);
        const std::string source = nodeHref(sourceNode);
        if (name.empty() || source.empty()) {
            result.diagnostics.push_back("搜索节点 " + std::to_string(index) + " 缺少名称或来源，已跳过");
            continue;
        }

        SearchItem item;
        item.name = name;
        item.src = source;
        result.items.push_back(item);
    }

    if (result.items.empty()) {
        result.error.kind = RuleErrorKind::NoResult;
        result.error.message = config.pluginName + " 没有返回搜索结果";
    }
    return result;
}

RuleChapterResult XPathRuleStrategy::parseChapters(const std::string& raw,
                                                   const RuleExecutionConfig& config) {
    RuleChapterResult result;
    result.error.pluginName = config.pluginName;

    if (trim(config.chapterRoads).empty()) {
        result.error.kind = RuleErrorKind::InvalidRule;
        result.error.message = "播放线路列表 XPath 不能为空";
        return result;
    }

    HtmlDocument document(raw);
    if (!document.valid()) {
        result.error.kind = RuleErrorKind::ChapterError;
        result.error.message = "HTML 响应没有根节点";
        return result;
    }

    bool roadsOk = false;
    const std::vector<xmlNodePtr> roadNodes = selectNodes(document, config.chapterRoads, roadsOk);
    if (!roadsOk) {
        result.error.kind = RuleErrorKind::InvalidRule;
        result.error.message = "播放线路列表 XPath 无效: " + config.chapterRoads;
        return result;
    }

    for (size_t roadIndex = 0; roadIndex < roadNodes.size(); ++roadIndex) {
        // The episode selector is a node set relative to the road node, so the
        // context is re-rooted at that node before evaluating it.
        bool episodesOk = false;
        std::vector<xmlNodePtr> episodes;
        if (document.context() != nullptr) {
            const xmlNodePtr previous = document.context()->node;
            document.context()->node = roadNodes[roadIndex];
            episodes = selectNodes(document, relativeXPath(config.chapterResult), episodesOk);
            document.context()->node = previous;
        }
        if (!episodesOk && !trim(config.chapterResult).empty()) {
            result.error.kind = RuleErrorKind::InvalidRule;
            result.error.message = "剧集列表 XPath 无效: " + config.chapterResult;
            return result;
        }

        Road road;
        for (size_t episodeIndex = 0; episodeIndex < episodes.size(); ++episodeIndex) {
            xmlNodePtr episode = episodes[episodeIndex];
            const std::string source = nodeHref(episode);
            if (source.empty()) {
                result.diagnostics.push_back("线路 " + std::to_string(roadIndex) + " 的剧集节点 " +
                                             std::to_string(episodeIndex) + " 缺少 URL，已跳过");
                continue;
            }
            // Kazumi strips every whitespace character from the label, so
            // "第 1 集" and "第1集" are the same episode name.
            std::string name = removeWhitespace(nodeText(episode));
            if (name.empty()) name = "第" + std::to_string(episodeIndex + 1) + "集";
            road.data.push_back(normalizeEpisodeUrl(config.baseUrl, source));
            road.identifier.push_back(name);
        }

        if (road.data.empty()) {
            result.diagnostics.push_back("线路 " + std::to_string(roadIndex) + " 没有有效剧集，已跳过");
            continue;
        }
        road.name = "播放线路" + std::to_string(result.roads.size() + 1);
        result.roads.push_back(std::move(road));
    }

    if (result.roads.empty()) {
        result.error.kind = RuleErrorKind::ChapterError;
        result.error.message = config.pluginName + " 没有解析出播放线路";
    }
    return result;
}

std::vector<std::string> XPathRuleStrategy::validate(const RuleExecutionConfig& config) {
    std::vector<std::string> problems;
    // An expression is checked by compiling it against an empty document, which
    // is enough to catch a typo without fetching anything.
    HtmlDocument probe("<html><body></body></html>");
    if (!probe.valid()) return problems;

    struct Named {
        const char* label;
        const std::string* expression;
    };
    const std::vector<Named> selectors = {
        {"搜索结果列表", &config.searchList},
        {"条目名称", &config.searchName},
        {"条目链接", &config.searchResult},
        {"播放线路列表", &config.chapterRoads},
        {"剧集列表", &config.chapterResult},
    };
    for (const auto& selector : selectors) {
        if (trim(*selector.expression).empty()) continue;
        xmlXPathObjectPtr result = probe.eval(*selector.expression);
        if (result == nullptr) {
            problems.push_back(std::string(selector.label) + " XPath 无效: " + *selector.expression);
        } else {
            xmlXPathFreeObject(result);
        }
    }
    return problems;
}

// --------------------------------------------------------- ApiRuleStrategy ---

PreparedRuleRequest ApiRuleStrategy::prepareRequest(const ApiRequestConfig& config,
                                                    const std::map<std::string, json>& variables,
                                                    RuleError& error) {
    PreparedRuleRequest request;
    const std::string method = toUpper(config.method);
    if (method != "GET" && method != "POST") {
        error.kind = RuleErrorKind::InvalidRule;
        error.message = "仅支持 GET/POST，当前为 " + method;
        return request;
    }
    if (trim(config.url).empty()) {
        error.kind = RuleErrorKind::InvalidRule;
        error.message = "API 请求 URL 不能为空";
        return request;
    }

    std::string renderError;
    const std::string url = renderTemplate(trim(config.url), variables, true, renderError);
    if (!renderError.empty()) {
        error.kind = RuleErrorKind::InvalidRule;
        error.message = renderError;
        return request;
    }
    if (!isValidHttpUrl(url)) {
        error.kind = RuleErrorKind::InvalidRule;
        error.message = "API 请求 URL 无效: " + url;
        return request;
    }

    request.method = method;
    request.url = url;
    request.headers = renderMap(config.headers, variables, renderError);
    request.query = renderMap(config.query, variables, renderError);
    request.bodyType = config.bodyType;
    request.includeCookies = true;

    if (method == "POST" && config.bodyType != ApiBodyType::kNone && !config.body.is_null()) {
        request.body = renderValue(config.body, variables, renderError);
    }
    if (!renderError.empty()) {
        error.kind = RuleErrorKind::InvalidRule;
        error.message = renderError;
    }
    return request;
}

std::vector<std::string> ApiRuleStrategy::validateSearch(const ApiSearchConfig& config) {
    std::vector<std::string> problems;
    try {
        JsonPath::validate(config.listPath);
        JsonPath::validate(config.namePath);
        JsonPath::validate(config.sourcePath);
    } catch (const std::exception& error) {
        problems.emplace_back(error.what());
    }
    if (!config.sourceTemplate.empty() && !contains(config.sourceTemplate, "@source")) {
        problems.emplace_back("详情页地址模板必须引用 @source");
    }
    return problems;
}

RuleSearchResult ApiRuleStrategy::parseSearch(const std::string& raw,
                                              const ApiSearchConfig& config) {
    RuleSearchResult result;

    const std::vector<std::string> problems = validateSearch(config);
    if (!problems.empty()) {
        result.error.kind = RuleErrorKind::InvalidRule;
        result.error.message = problems.front();
        return result;
    }

    json document;
    try {
        document = json::parse(raw);
    } catch (const std::exception& error) {
        result.error.kind = RuleErrorKind::SearchError;
        result.error.message = std::string("API 响应不是有效 JSON: ") + error.what();
        // The head of the body says whether it was a block page or a redirect.
        result.error.message += "（响应开头: " + utf8Truncate(trim(raw), 60) + "）";
        return result;
    }

    std::vector<json> nodes;
    try {
        nodes = JsonPath::read(document, config.listPath);
    } catch (const std::exception& error) {
        result.error.kind = RuleErrorKind::InvalidRule;
        result.error.message = error.what();
        return result;
    }

    for (size_t index = 0; index < nodes.size(); ++index) {
        try {
            const std::string name = stringValue(JsonPath::readFirst(nodes[index], config.namePath));
            const std::string source = stringValue(JsonPath::readFirst(nodes[index], config.sourcePath));
            if (name.empty() || source.empty()) {
                result.diagnostics.push_back("搜索节点 " + std::to_string(index) + " 缺少名称或来源，已跳过");
                continue;
            }
            SearchItem item;
            item.name = name;
            // Plain replacement, so a template may put @source right after a
            // letter (`/GV@source`).
            item.src = config.sourceTemplate.empty()
                           ? source
                           : replaceAll(config.sourceTemplate, "@source", urlEncode(source));
            result.items.push_back(item);
        } catch (const std::exception& error) {
            result.diagnostics.push_back("搜索节点 " + std::to_string(index) + " 解析失败: " + error.what());
        }
    }

    if (result.items.empty()) {
        result.error.kind = RuleErrorKind::NoResult;
        result.error.message = "没有返回搜索结果";
    }
    return result;
}

std::vector<std::string> ApiRuleStrategy::validateChapter(const ApiChapterConfig& config) {
    std::vector<std::string> problems;
    try {
        for (const auto& entry : config.variables) JsonPath::validate(entry.second);

        if (config.format == ApiChapterFormat::kDelimited) {
            JsonPath::validate(config.roadNamesPath);
            JsonPath::validate(config.roadEpisodesPath);
            if (config.roadSeparator.empty() || config.episodeSeparator.empty() ||
                config.fieldSeparator.empty()) {
                problems.emplace_back("章节分隔符不能为空");
            }
            return problems;
        }

        if (!trim(config.roadsPath).empty()) JsonPath::validate(config.roadsPath);
        if (!trim(config.roadNamePath).empty()) JsonPath::validate(config.roadNamePath);
        JsonPath::validate(config.episodesPath);
        JsonPath::validate(config.episodeNamePath);
        if (!trim(config.episodeUrlPath).empty()) {
            JsonPath::validate(config.episodeUrlPath);
        } else if (!config.hasEpisodePage) {
            problems.emplace_back("必须配置播放入口地址路径或播放页地址模板");
        }
        if (config.hasEpisodePage && trim(config.episodePage.url).empty()) {
            problems.emplace_back("播放页地址模板不能为空");
        }
    } catch (const std::exception& error) {
        problems.emplace_back(error.what());
    }
    return problems;
}

namespace {

/// Builds the final playback URL for one episode, either from the response or
/// from the rule's page template.
std::string resolveEpisodeUrl(const ApiChapterConfig& config,
                              const std::map<std::string, json>& rootVariables,
                              const std::string& rawUrl, size_t roadIndex, size_t episodeIndex,
                              const std::string& baseUrl, std::string& error) {
    if (!config.hasEpisodePage) return normalizeEpisodeUrl(baseUrl, rawUrl);
    if (trim(config.episodePage.url).empty()) {
        error = "播放页地址模板不能为空";
        return "";
    }

    // The template language has no arithmetic, so both 0-based and 1-based
    // indices are offered; @episodeUrl carries the value the response held.
    std::map<std::string, json> variables = rootVariables;
    variables["episodeUrl"] = rawUrl;
    variables["roadIndex"] = static_cast<long long>(roadIndex);
    variables["roadNumber"] = static_cast<long long>(roadIndex + 1);
    variables["episodeIndex"] = static_cast<long long>(episodeIndex);
    variables["episodeNumber"] = static_cast<long long>(episodeIndex + 1);

    const std::string path = renderTemplate(config.episodePage.url, variables, true, error);
    if (!error.empty()) return "";

    UrlParts parts = splitUrl(path);
    const std::map<std::string, std::string> renderedQuery =
        renderMap(config.episodePage.query, variables, error);
    if (!error.empty()) return "";

    // Merge the template's own query with the rendered one, rendered wins.
    // The template path was rendered with encoding on, so its query is already
    // safe to keep; the config-provided query values are still raw and have to
    // be percent-encoded before they reach the URL.
    std::map<std::string, std::string> existing;
    if (parts.hasQuery) {
        for (const auto& pair : split(parts.query, '&')) {
            const size_t equals = pair.find('=');
            if (equals == std::string::npos) {
                existing[pair] = "";
            } else {
                existing[pair.substr(0, equals)] = pair.substr(equals + 1);
            }
        }
    }
    for (const auto& entry : renderedQuery) existing.erase(entry.first);

    std::string query;
    for (const auto& entry : existing) {
        if (!query.empty()) query += "&";
        query += entry.first + "=" + entry.second;
    }
    for (const auto& entry : renderedQuery) {
        if (!query.empty()) query += "&";
        query += urlEncode(entry.first) + "=" + urlEncode(entry.second);
    }
    parts.query = query;
    parts.hasQuery = !query.empty();

    return normalizeEpisodeUrl(baseUrl, buildUrl(parts));
}

}  // namespace

RuleChapterResult ApiRuleStrategy::parseChapters(const std::string& raw,
                                                 const ApiChapterConfig& config,
                                                 const std::string& source,
                                                 const std::string& baseUrl) {
    RuleChapterResult result;

    const std::vector<std::string> problems = validateChapter(config);
    if (!problems.empty()) {
        result.error.kind = RuleErrorKind::InvalidRule;
        result.error.message = problems.front();
        return result;
    }

    json document;
    try {
        document = json::parse(raw);
    } catch (const std::exception& error) {
        result.error.kind = RuleErrorKind::ChapterError;
        result.error.message = std::string("API 响应不是有效 JSON: ") + error.what();
        result.error.message += "（响应开头: " + utf8Truncate(trim(raw), 60) + "）";
        return result;
    }

    std::map<std::string, json> rootVariables;
    rootVariables["source"] = source;
    try {
        for (const auto& entry : config.variables) {
            const json value = JsonPath::readFirst(document, entry.second);
            if (value.is_null()) {
                result.error.kind = RuleErrorKind::ChapterError;
                result.error.message = "章节响应变量 " + entry.first + " 未匹配到值: " + entry.second;
                return result;
            }
            rootVariables[entry.first] = value;
        }
    } catch (const std::exception& error) {
        result.error.kind = RuleErrorKind::InvalidRule;
        result.error.message = error.what();
        return result;
    }

    if (config.format == ApiChapterFormat::kDelimited) {
        const std::string namesValue =
            stringValue(JsonPath::readFirst(document, config.roadNamesPath));
        const std::string episodesValue =
            stringValue(JsonPath::readFirst(document, config.roadEpisodesPath));
        if (episodesValue.empty()) {
            result.error.kind = RuleErrorKind::ChapterError;
            result.error.message = "章节接口没有返回剧集数据";
            return result;
        }

        // The separators are multi-character strings, so the splitting is done
        // by hand rather than through the single-character helper.
        auto splitBy = [](const std::string& text, const std::string& separator) {
            std::vector<std::string> parts;
            if (separator.empty()) {
                parts.push_back(text);
                return parts;
            }
            size_t position = 0;
            while (true) {
                const size_t found = text.find(separator, position);
                if (found == std::string::npos) {
                    parts.push_back(text.substr(position));
                    break;
                }
                parts.push_back(text.substr(position, found - position));
                position = found + separator.size();
            }
            return parts;
        };

        const std::vector<std::string> nameParts = splitBy(namesValue, config.roadSeparator);
        const std::vector<std::string> groups = splitBy(episodesValue, config.roadSeparator);

        for (size_t roadIndex = 0; roadIndex < groups.size(); ++roadIndex) {
            Road road;
            const std::vector<std::string> entries = splitBy(groups[roadIndex], config.episodeSeparator);
            for (size_t episodeIndex = 0; episodeIndex < entries.size(); ++episodeIndex) {
                const std::string entry = trim(entries[episodeIndex]);
                if (entry.empty()) continue;
                const size_t separatorIndex = entry.find(config.fieldSeparator);
                if (separatorIndex == std::string::npos) {
                    result.diagnostics.push_back("线路 " + std::to_string(roadIndex) + " 的剧集条目 " +
                                                 std::to_string(episodeIndex) + " 缺少字段分隔符，已跳过");
                    continue;
                }
                const std::string name = trim(entry.substr(0, separatorIndex));
                const std::string rawUrl =
                    trim(entry.substr(separatorIndex + config.fieldSeparator.size()));
                std::string error;
                const std::string pageUrl = resolveEpisodeUrl(config, rootVariables, rawUrl,
                                                             roadIndex, episodeIndex, baseUrl, error);
                if (!error.empty()) {
                    result.error.kind = RuleErrorKind::InvalidRule;
                    result.error.message = error;
                    return result;
                }
                if (pageUrl.empty()) {
                    result.diagnostics.push_back("线路 " + std::to_string(roadIndex) + " 的剧集条目 " +
                                                 std::to_string(episodeIndex) + " 缺少 URL，已跳过");
                    continue;
                }
                road.data.push_back(pageUrl);
                road.identifier.push_back(name.empty() ? "第" + std::to_string(episodeIndex + 1) + "集"
                                                       : name);
            }
            if (road.data.empty()) {
                result.diagnostics.push_back("线路 " + std::to_string(roadIndex) + " 没有有效剧集，已跳过");
                continue;
            }
            const std::string configuredName =
                roadIndex < nameParts.size() ? trim(nameParts[roadIndex]) : "";
            road.name = configuredName.empty() ? "播放线路" + std::to_string(result.roads.size() + 1)
                                               : configuredName;
            result.roads.push_back(std::move(road));
        }
    } else {
        const bool hasRoads = !trim(config.roadsPath).empty();
        std::vector<json> roadNodes;
        try {
            roadNodes = hasRoads ? JsonPath::read(document, config.roadsPath)
                                 : std::vector<json>{document};
        } catch (const std::exception& error) {
            result.error.kind = RuleErrorKind::InvalidRule;
            result.error.message = error.what();
            return result;
        }

        for (size_t roadIndex = 0; roadIndex < roadNodes.size(); ++roadIndex) {
            const json& roadNode = roadNodes[roadIndex];
            Road road;
            std::string roadName;
            if (hasRoads && !trim(config.roadNamePath).empty()) {
                roadName = stringValue(JsonPath::readFirst(roadNode, config.roadNamePath));
            }

            std::vector<json> episodeNodes;
            try {
                episodeNodes = JsonPath::read(roadNode, config.episodesPath);
            } catch (const std::exception& error) {
                result.error.kind = RuleErrorKind::InvalidRule;
                result.error.message = error.what();
                return result;
            }

            for (size_t episodeIndex = 0; episodeIndex < episodeNodes.size(); ++episodeIndex) {
                const json& episodeNode = episodeNodes[episodeIndex];
                const std::string episodeName =
                    stringValue(JsonPath::readFirst(episodeNode, config.episodeNamePath));
                const std::string rawUrl = trim(config.episodeUrlPath).empty()
                                               ? ""
                                               : stringValue(JsonPath::readFirst(episodeNode,
                                                                                config.episodeUrlPath));
                std::string error;
                const std::string pageUrl = resolveEpisodeUrl(config, rootVariables, rawUrl,
                                                             roadIndex, episodeIndex, baseUrl, error);
                if (!error.empty()) {
                    result.error.kind = RuleErrorKind::InvalidRule;
                    result.error.message = error;
                    return result;
                }
                if (pageUrl.empty()) {
                    result.diagnostics.push_back("线路 " + std::to_string(roadIndex) + " 的剧集节点 " +
                                                 std::to_string(episodeIndex) + " 缺少 URL，已跳过");
                    continue;
                }
                road.data.push_back(pageUrl);
                road.identifier.push_back(episodeName.empty()
                                              ? "第" + std::to_string(episodeIndex + 1) + "集"
                                              : episodeName);
            }

            if (road.data.empty()) {
                result.diagnostics.push_back("线路节点 " + std::to_string(roadIndex) + " 没有有效剧集，已跳过");
                continue;
            }
            road.name = roadName.empty() ? "播放线路" + std::to_string(result.roads.size() + 1) : roadName;
            result.roads.push_back(std::move(road));
        }
    }

    if (result.roads.empty()) {
        result.error.kind = RuleErrorKind::ChapterError;
        result.error.message = "没有解析出播放线路";
    }
    return result;
}

// -------------------------------------------------------------- RuleEngine ---

namespace {

/// The default executor: real HTTP through HttpClient with the rule's
/// User-Agent, Referer and stored cookies.
std::string defaultExecutor(const PreparedRuleRequest& request, const Plugin& plugin,
                            RuleError& error) {
    HttpRequest httpRequest;
    httpRequest.method = request.method;
    httpRequest.url = request.url;
    httpRequest.useCookies = request.includeCookies;
    // Rule engines ran with the generic 20 s default, leaving a source search
    // stuck behind an unreachable site; bound them per request instead.
    httpRequest.timeoutMs = 12000;
    httpRequest.connectTimeoutMs = 6000;

    // Header names are lower-cased so a rule-supplied "User-Agent" replaces
    // ours instead of being sent as a second, conflicting header.
    httpRequest.headers["referer"] =
        plugin.referer.empty() ? resolveUrl(plugin.baseUrl, "/") : plugin.referer;
    if (!plugin.userAgent.empty()) httpRequest.headers["user-agent"] = plugin.userAgent;
    for (const auto& entry : request.headers) {
        httpRequest.headers[toLower(entry.first)] = entry.second;
    }

    if (!request.query.empty()) {
        std::string query;
        for (const auto& entry : request.query) {
            if (!query.empty()) query += "&";
            query += urlEncode(entry.first) + "=" + urlEncode(entry.second);
        }
        httpRequest.url += (httpRequest.url.find('?') == std::string::npos ? "?" : "&") + query;
    }

    if (request.method == "POST") {
        httpRequest.bodyType = request.bodyType;
        if (request.bodyType == ApiBodyType::kJson) {
            httpRequest.body = request.body.dump();
        } else if (request.bodyType == ApiBodyType::kForm) {
            std::string encoded;
            if (request.body.is_object()) {
                for (const auto& entry : request.body.items()) {
                    if (!encoded.empty()) encoded += "&";
                    encoded += urlEncode(entry.key()) + "=" + urlEncode(jsonToString(entry.value()));
                }
            }
            httpRequest.body = encoded;
        }
    }

    const HttpResponse response = HttpClient::instance().send(httpRequest);
    error.httpStatus = response.status;
    if (!response.error.empty()) {
        error.kind = RuleErrorKind::Network;
        error.pluginName = plugin.name;
        error.message = response.errorSummary();
        return "";
    }
    // Protected sites commonly answer a challenge with 403/429/503, so the body
    // is still handed back and the parser decides whether it is a challenge.
    return response.text;
}

}  // namespace

RuleEngine::RuleEngine(RuleRequestExecutor executor) : executor_(std::move(executor)) {}

RuleSearchResult RuleEngine::search(const Plugin& plugin, const std::string& keyword) {
    RuleSearchResult result;
    result.error.pluginName = plugin.name;
    const RuleExecutionConfig config = RuleExecutionConfig::fromPlugin(plugin);

    PreparedRuleRequest request;
    if (config.searchMode == RuleMode::kApi) {
        std::map<std::string, json> variables;
        variables["keyword"] = keyword;
        request = ApiRuleStrategy::prepareRequest(config.searchApiConfig.request, variables,
                                                  result.error);
    } else {
        request = XPathRuleStrategy::prepareSearchRequest(config, keyword, result.error);
    }
    if (!result.error.ok()) return result;

    RuleError sendError;
    const std::string raw = executor_ ? executor_(request, plugin, sendError)
                                      : defaultExecutor(request, plugin, sendError);
    if (!sendError.ok()) {
        result.error = sendError;
        return result;
    }

    RuleSearchResult parsed = config.searchMode == RuleMode::kApi
                                  ? ApiRuleStrategy::parseSearch(raw, config.searchApiConfig)
                                  : XPathRuleStrategy::parseSearch(raw, config);
    parsed.error.pluginName = plugin.name;
    if (parsed.error.httpStatus == 0) parsed.error.httpStatus = sendError.httpStatus;
    // A non-2xx answer explains itself: say so instead of "not valid JSON".
    const bool hasHttpError = !parsed.error.ok() && parsed.error.httpStatus >= 400;
    if (parsed.error.kind == RuleErrorKind::NoResult) {
        parsed.error.message = plugin.name + " 没有返回搜索结果" +
                               (hasHttpError ? "（HTTP " + std::to_string(parsed.error.httpStatus) + "）" : "");
    } else if (parsed.error.kind == RuleErrorKind::CaptchaRequired) {
        parsed.error.message = plugin.name + " 需要人机验证";
    } else if (hasHttpError) {
        parsed.error.message += "（HTTP " + std::to_string(parsed.error.httpStatus) + "）";
    }
    return parsed;
}

bool RuleEngine::tryParseHarvestedSearch(const Plugin& plugin, const std::string& raw,
                                         RuleSearchResult& out) {
    if (trim(raw).empty()) return false;
    const RuleExecutionConfig config = RuleExecutionConfig::fromPlugin(plugin);
    // The harvested page was loaded with GET; an API or POST rule renders a
    // different page than the real search response would.
    if (config.searchMode == RuleMode::kApi || config.usePost) return false;
    try {
        RuleSearchResult parsed = XPathRuleStrategy::parseSearch(raw, config);
        if (parsed.items.empty()) return false;
        parsed.error.pluginName = plugin.name;
        out = parsed;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

RuleChapterResult RuleEngine::queryChapters(const Plugin& plugin, const std::string& source) {
    RuleChapterResult result;
    result.error.pluginName = plugin.name;
    const RuleExecutionConfig config = RuleExecutionConfig::fromPlugin(plugin);

    PreparedRuleRequest request;
    if (config.chapterMode == RuleMode::kApi) {
        std::map<std::string, json> variables;
        variables["source"] = source;
        request = ApiRuleStrategy::prepareRequest(config.chapterApiConfig.request, variables,
                                                  result.error);
    } else {
        request = XPathRuleStrategy::prepareChapterRequest(config, source, result.error);
    }
    if (!result.error.ok()) return result;

    RuleError sendError;
    const std::string raw = executor_ ? executor_(request, plugin, sendError)
                                      : defaultExecutor(request, plugin, sendError);
    if (!sendError.ok()) {
        result.error = sendError;
        return result;
    }

    RuleChapterResult parsed =
        config.chapterMode == RuleMode::kApi
            ? ApiRuleStrategy::parseChapters(raw, config.chapterApiConfig, source, config.baseUrl)
            : XPathRuleStrategy::parseChapters(raw, config);
    parsed.error.pluginName = plugin.name;
    if (parsed.error.httpStatus == 0) parsed.error.httpStatus = sendError.httpStatus;
    const bool hasHttpError = !parsed.error.ok() && parsed.error.httpStatus >= 400;
    if (parsed.error.kind == RuleErrorKind::ChapterError) {
        parsed.error.message = plugin.name + " 章节解析失败" +
                               (hasHttpError ? "（HTTP " + std::to_string(parsed.error.httpStatus) + "）" : "");
    } else if (hasHttpError) {
        parsed.error.message += "（HTTP " + std::to_string(parsed.error.httpStatus) + "）";
    }
    return parsed;
}

// -------------------------------------------------------- PluginRepository ---

struct PluginRepository::Impl {
    mutable std::mutex mutex;
    std::vector<Plugin> plugins;
    std::set<std::string> disabled;
    bool loaded = false;

    static std::string fileNameFor(const std::string& name) {
        // A rule name becomes a file name; anything that is not safe on a
        // console file system is replaced.
        std::string safe;
        for (char c : name) {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') {
                safe += c;
            } else {
                safe += '_';
            }
        }
        if (safe.empty()) safe = "rule";
        return safe + ".json";
    }

    std::string pathFor(const std::string& name) const {
        return paths::rulesDirectory() + "/" + fileNameFor(name);
    }

    static std::string indexPath() { return paths::rulesDirectory() + "/index.json"; }

    /// The consumer title's directory listing can fail (opendir EPERM in the
    /// sandbox), so the set of rule files is also remembered in index.json.
    /// The update merges with what is already on disk so a rule that failed to
    /// load for one session is not dropped from the index.
    static void updateIndex(const std::string& fileName, bool add) {
        std::vector<std::string> names;
        std::string content;
        if (fsutil::readFile(indexPath(), content) && !content.empty()) {
            try {
                const json parsed = json::parse(content);
                if (parsed.is_array()) {
                    for (const auto& entry : parsed) {
                        if (entry.is_string() && !entry.get<std::string>().empty()) {
                            names.push_back(entry.get<std::string>());
                        }
                    }
                }
            } catch (const std::exception&) {
            }
        }
        auto it = std::find(names.begin(), names.end(), fileName);
        if (add) {
            if (it == names.end()) names.push_back(fileName);
        } else if (it != names.end()) {
            names.erase(it);
        }
        fsutil::ensureDirectory(paths::rulesDirectory());
        json out = json::array();
        for (const auto& name : names) out.push_back(name);
        fsutil::writeFileAtomic(indexPath(), out.dump(1));
    }
};

PluginRepository& PluginRepository::instance() {
    static PluginRepository repository;
    return repository;
}

PluginRepository::PluginRepository() : impl_(new Impl) {}

void PluginRepository::load() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->plugins.clear();
    impl_->disabled.clear();

    const std::string directory = paths::rulesDirectory();
    fsutil::ensureDirectory(directory);

    // Collect the files to read from every source available:
    //  1. the directory itself (works on a PC and on consoles that allow it);
    //  2. rules/index.json, maintained on every import;
    //  3. the cached KazumiRules catalogue, whose names map to rule file names
    //     (this recovers rules written before index.json existed even when
    //     the directory cannot be enumerated in the title sandbox).
    std::vector<std::string> candidates;
    auto addCandidate = [&candidates](const std::string& fileName) {
        if (fileName.empty() || fileName == "index.json" || !endsWith(fileName, ".json")) return;
        if (std::find(candidates.begin(), candidates.end(), fileName) == candidates.end()) {
            candidates.push_back(fileName);
        }
    };

    size_t listed = 0;
    for (const auto& fileName : fsutil::listDirectory(directory)) {
        ++listed;
        addCandidate(fileName);
    }
    std::string indexContent;
    if (fsutil::readFile(Impl::indexPath(), indexContent) && !indexContent.empty()) {
        try {
            const json entries = json::parse(indexContent);
            if (entries.is_array()) {
                for (const auto& entry : entries) {
                    if (!entry.is_string()) continue;
                    const std::string value = entry.get<std::string>();
                    addCandidate(endsWith(value, ".json") ? value : Impl::fileNameFor(value));
                }
            }
        } catch (const std::exception&) {
        }
    }
    std::string catalogContent;
    if (fsutil::readFile(paths::cacheDirectory() + "/rules_catalog.json", catalogContent) &&
        !catalogContent.empty()) {
        try {
            const json entries = json::parse(catalogContent);
            if (entries.is_array()) {
                for (const auto& entry : entries) {
                    if (entry.is_object() && entry.contains("name") && entry["name"].is_string()) {
                        addCandidate(Impl::fileNameFor(entry["name"].get<std::string>()));
                    }
                }
            }
        } catch (const std::exception&) {
        }
    }

    size_t readFailed = 0;
    std::set<std::string> namesLoaded;
    for (const auto& fileName : candidates) {
        std::string content;
        if (!fsutil::readFile(directory + "/" + fileName, content)) {
            ++readFailed;
            continue;
        }
        try {
            const json value = json::parse(content);
            auto addPlugin = [&](const json& entry) {
                Plugin plugin = Plugin::fromJson(entry);
                const std::string key = toLower(trim(plugin.name));
                if (key.empty() || namesLoaded.count(key) != 0) return;
                namesLoaded.insert(key);
                impl_->plugins.push_back(plugin);
            };
            // A rule file may hold one rule or a list of them.
            if (value.is_array()) {
                for (const auto& entry : value) addPlugin(entry);
            } else if (value.is_object()) {
                addPlugin(value);
            }
        } catch (const std::exception& error) {
            Logger::instance().error("rules", fileName + " 不是有效的规则文件: " + error.what());
        }
    }

    // Rebuild the index from what was actually loaded plus whatever was there.
    if (!impl_->plugins.empty()) {
        std::vector<std::string> names;
        std::string existing;
        if (fsutil::readFile(Impl::indexPath(), existing) && !existing.empty()) {
            try {
                const json parsed = json::parse(existing);
                if (parsed.is_array()) {
                    for (const auto& entry : parsed) {
                        if (entry.is_string()) names.push_back(entry.get<std::string>());
                    }
                }
            } catch (const std::exception&) {
            }
        }
        for (const auto& plugin : impl_->plugins) {
            const std::string fileName = Impl::fileNameFor(plugin.name);
            if (std::find(names.begin(), names.end(), fileName) == names.end()) {
                names.push_back(fileName);
            }
        }
        json out = json::array();
        for (const auto& name : names) out.push_back(name);
        fsutil::writeFileAtomic(Impl::indexPath(), out.dump(1));
    }

    // The enabled flags live beside the rules, so removing a rule cannot
    // resurrect a stale flag.
    std::string flags;
    if (fsutil::readFile(paths::dataRoot() + "/rules_state.json", flags)) {
        try {
            const json state = json::parse(flags);
            if (state.is_object() && state.contains("disabled") && state["disabled"].is_array()) {
                for (const auto& entry : state["disabled"]) {
                    if (entry.is_string()) impl_->disabled.insert(toLower(entry.get<std::string>()));
                }
            }
        } catch (const std::exception&) {
            // A corrupt state file just means every rule starts enabled.
        }
    }

    std::sort(impl_->plugins.begin(), impl_->plugins.end(),
              [](const Plugin& a, const Plugin& b) { return a.nameKey() < b.nameKey(); });
    impl_->loaded = true;
    Logger::instance().info("rules", "loaded " + std::to_string(impl_->plugins.size()) +
                                         " rules (listed " + std::to_string(listed) +
                                         ", candidates " + std::to_string(candidates.size()) +
                                         ", unreadable " + std::to_string(readFailed) + ")");
}

bool PluginRepository::save(const Plugin& plugin) {
    if (trim(plugin.name).empty()) return false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const std::string path = impl_->pathFor(plugin.name);
        fsutil::ensureDirectory(paths::rulesDirectory());
        if (!fsutil::writeFileAtomic(path, plugin.toJson().dump(2))) return false;
        Impl::updateIndex(Impl::fileNameFor(plugin.name), true);

        bool replaced = false;
        for (auto& existing : impl_->plugins) {
            if (existing.nameKey() == plugin.nameKey()) {
                existing = plugin;
                replaced = true;
                break;
            }
        }
        if (!replaced) impl_->plugins.push_back(plugin);
    }
    return true;
}

bool PluginRepository::remove(const std::string& name) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const std::string key = toLower(name);
    const std::string path = impl_->pathFor(name);
    const bool removedFile = fsutil::remove(path);
    Impl::updateIndex(Impl::fileNameFor(name), false);
    impl_->plugins.erase(std::remove_if(impl_->plugins.begin(), impl_->plugins.end(),
                                        [&key](const Plugin& plugin) {
                                            return plugin.nameKey() == key;
                                        }),
                         impl_->plugins.end());
    impl_->disabled.erase(key);
    return removedFile;
}

std::vector<Plugin> PluginRepository::all() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->plugins;
}

std::vector<Plugin> PluginRepository::enabled() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<Plugin> result;
    for (const auto& plugin : impl_->plugins) {
        if (impl_->disabled.find(plugin.nameKey()) == impl_->disabled.end()) {
            result.push_back(plugin);
        }
    }
    return result;
}

bool PluginRepository::find(const std::string& name, Plugin& out) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const std::string key = toLower(name);
    for (const auto& plugin : impl_->plugins) {
        if (plugin.nameKey() == key) {
            out = plugin;
            return true;
        }
    }
    return false;
}

bool PluginRepository::exists(const std::string& name) const {
    Plugin ignored;
    return find(name, ignored);
}

bool PluginRepository::isEnabled(const std::string& name) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->disabled.find(toLower(name)) == impl_->disabled.end();
}

void PluginRepository::setEnabled(const std::string& name, bool enabled) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const std::string key = toLower(name);
        if (enabled) {
            impl_->disabled.erase(key);
        } else {
            impl_->disabled.insert(key);
        }
    }
    // Persist the flags next to the rules.
    json state = json::object();
    json disabled = json::array();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (const auto& key : impl_->disabled) disabled.push_back(key);
    }
    state["disabled"] = disabled;
    fsutil::ensureDirectory(paths::dataRoot());
    fsutil::writeFileAtomic(paths::dataRoot() + "/rules_state.json", state.dump(2));
}

void PluginRepository::upsert(const std::vector<Plugin>& plugins, int* added, int* updated) {
    int addedCount = 0;
    int updatedCount = 0;
    for (const auto& plugin : plugins) {
        if (trim(plugin.name).empty()) continue;
        const bool existed = exists(plugin.name);
        if (save(plugin)) {
            if (existed) {
                ++updatedCount;
            } else {
                ++addedCount;
            }
        }
    }
    if (added != nullptr) *added = addedCount;
    if (updated != nullptr) *updated = updatedCount;
}

size_t PluginRepository::count() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->plugins.size();
}

}  // namespace animes5
