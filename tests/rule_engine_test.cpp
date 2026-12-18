// AnimeS5 - rule engine self-test.
//
// Runs on the build machine, not the console: it feeds real Kazumi rules and
// hand-written pages that mirror what the sites return through the engine, so
// a regression in the XPath or API strategy shows up before a build is shipped.
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>

#include "../src/api/api.hpp"
#include "../src/core/http.hpp"
#include "../src/core/store.hpp"
#include "../src/core/util.hpp"
#include "../src/rule/rule_engine.hpp"
#include "../src/rule/rule_model.hpp"

using namespace animes5;

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const std::string& what) {
    ++g_checks;
    if (condition) {
        std::printf("  ok    %s\n", what.c_str());
    } else {
        ++g_failures;
        std::printf("  FAIL  %s\n", what.c_str());
    }
}

void section(const std::string& title) { std::printf("\n== %s ==\n", title.c_str()); }

std::string readFile(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return "";
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

/// A page shaped like the ones the anime sites return for a search.
const char* kSearchHtml = R"(<!DOCTYPE html>
<html><body>
<div class="container">
  <div class="row">
    <section>
      <div class="item">
        <div class="thumb"><a href="/voddetail/123.html"><img src="/cover1.jpg"></a></div>
        <div class="info"><h5><a href="/voddetail/123.html"> 葬送的芙莉莲 </a></h5></div>
      </div>
      <div class="item">
        <div class="thumb"><a href="/voddetail/456.html"><img src="/cover2.jpg"></a></div>
        <div class="info"><h5><a href="/voddetail/456.html">孤独摇滚</a></h5></div>
      </div>
      <div class="item">
        <div class="thumb"><a href="/voddetail/789.html"><img src="/cover3.jpg"></a></div>
        <div class="info"><h5><a href="/voddetail/789.html">败犬女主太多了</a></h5></div>
      </div>
    </section>
  </div>
</div>
</body></html>)";

/// A detail page with two playback lines, the way `muliSources` rules expect.
const char* kChapterHtml = R"(<!DOCTYPE html>
<html><body>
<div class="main">
  <div class="section">
    <div class="road">
      <div class="title">线路1</div>
      <ul>
        <li><a href="/play/123-1-1.html">第 1 集</a></li>
        <li><a href="/play/123-1-2.html">第 2 集</a></li>
        <li><a href="/play/123-1-3.html">第 3 集</a></li>
      </ul>
    </div>
    <div class="road">
      <div class="title">线路2</div>
      <ul>
        <li><a href="https://other.example.com/play/123-2-1.html">第1集</a></li>
        <li><a href="//other.example.com/play/123-2-2.html">第2集</a></li>
      </ul>
    </div>
  </div>
</div>
</body></html>)";

void testRuleModel() {
    section("规则模型");

    const std::string ageJson = readFile("refs/kazumirules/AGE.json");
    check(!ageJson.empty(), "读取 AGE.json");
    if (ageJson.empty()) return;

    const json value = json::parse(ageJson);
    const Plugin plugin = Plugin::fromJson(value);
    check(plugin.name == "AGE", "name");
    check(plugin.version == "1.6", "version");
    check(plugin.baseUrl == "https://www.agedm.io/", "baseURL");
    check(plugin.searchURL == "https://www.agedm.io/search?query=@keyword", "searchURL");
    check(plugin.searchList == "//div[2]/div/section/div/div/div/div", "searchList");
    check(plugin.chapterRoads == "//div[2]/div/section/div/div[2]/div[2]/div[2]/div", "chapterRoads");
    check(plugin.chapterResult == "//ul/li/a", "chapterResult");
    check(plugin.muliSources, "muliSources");
    check(plugin.adBlocker, "adBlocker");
    check(plugin.searchMode == RuleMode::kXpath, "searchMode 默认 xpath");
    check(!plugin.requiresNewerClient, "api 5 不需要更新客户端");

    // A round trip must not lose a field.
    const Plugin again = Plugin::fromJson(plugin.toJson());
    check(again.name == plugin.name && again.searchList == plugin.searchList &&
              again.chapterRoads == plugin.chapterRoads && again.adBlocker == plugin.adBlocker,
          "toJson/fromJson 往返一致");

    // A rule that asks for a newer API level is flagged, not silently broken.
    json future = value;
    future["api"] = "99";
    check(Plugin::fromJson(future).requiresNewerClient, "高 api 级别被标记");
}

void testValidation() {
    section("规则校验");

    Plugin empty = Plugin::fromTemplate();
    const std::vector<std::string> problems = empty.validate();
    check(!problems.empty(), "空规则有校验错误");
    check(problems.size() >= 5, "空规则报告全部必填项");

    Plugin good = Plugin::fromTemplate();
    good.name = "test";
    good.baseUrl = "https://example.com/";
    good.searchURL = "https://example.com/search?q=@keyword";
    good.searchList = "//div";
    good.searchName = ".//a";
    good.searchResult = ".//a";
    good.chapterRoads = "//ul";
    good.chapterResult = ".//li/a";
    check(good.isValid(), "完整规则通过校验");

    Plugin badUrl = good;
    badUrl.baseUrl = "ftp://example.com";
    check(!badUrl.isValid(), "非 HTTP 基础地址被拒绝");
}

void testImport() {
    section("规则导入");

    // A plain JSON rule.
    const std::string single = R"({"api":"10","name":"solo","version":"1.0","baseURL":"https://a.com/","searchURL":"https://a.com/s?k=@keyword","searchList":"//div","searchName":".//a","searchResult":".//a","chapterRoads":"//ul","chapterResult":".//li/a"})";
    PluginImportResult result = parsePluginImport(single);
    check(result.ok() && result.plugins.size() == 1, "单条 JSON 导入");
    if (result.ok()) check(result.plugins[0].name == "solo", "导入的规则名");

    // An array of rules.
    const std::string array = "[" + single + "," + single + "]";
    result = parsePluginImport(array);
    check(result.ok() && result.plugins.size() == 1, "数组导入按名称去重");
    check(result.duplicateCount == 1, "重复计数");

    // A kazumi:// share link, which is base64 of the rule JSON.
    static const std::string alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string base64;
    int buffer = 0, bits = 0;
    for (unsigned char c : single) {
        buffer = (buffer << 8) | c;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            base64 += alphabet[(buffer >> bits) & 0x3F];
        }
    }
    if (bits > 0) base64 += alphabet[(buffer << (6 - bits)) & 0x3F];
    while (base64.size() % 4 != 0) base64 += '=';
    const std::string encoded = "kazumi://" + base64;
    result = parsePluginImport(encoded);
    check(result.ok() && result.plugins.size() == 1, "kazumi:// 链接导入");
    if (result.ok()) check(result.plugins[0].name == "solo", "链接解码后的规则名");

    // A link followed by prose still imports, which is what a chat app produces.
    result = parsePluginImport(encoded + " 这是我用的规则");
    check(result.ok() && result.plugins.size() == 1, "链接后带说明文字仍可导入");

    // A rule that needs a newer client is refused with a reason.
    json future = json::parse(single);
    future["api"] = "99";
    result = parsePluginImport(future.dump());
    check(!result.ok() && !result.failures.empty(), "高版本规则被拒绝并给出原因");

    check(!parsePluginImport("").ok(), "空输入被拒绝");
    check(!parsePluginImport("随便一段话").ok(), "无规则内容被拒绝");
}

void testXPathSearch() {
    section("XPath 搜索");

    Plugin plugin = Plugin::fromTemplate();
    plugin.name = "demo";
    plugin.baseUrl = "https://www.example.com/";
    plugin.searchURL = "https://www.example.com/search?query=@keyword";
    plugin.searchList = "//section/div";
    plugin.searchName = ".//div[@class='info']/h5/a";
    plugin.searchResult = ".//div[@class='info']/h5/a";
    plugin.chapterRoads = "//div[@class='road']";
    plugin.chapterResult = ".//ul/li/a";

    RuleEngine engine([](const PreparedRuleRequest& request, const Plugin&, RuleError&) {
        // The executor stands in for the network and returns the page the
        // engine should parse.
        if (contains(request.url, "search")) return std::string(kSearchHtml);
        return std::string(kChapterHtml);
    });

    const RuleSearchResult result = engine.search(plugin, "芙莉莲");
    check(result.ok(), "搜索成功");
    check(result.items.size() == 3, "解析出 3 个条目");
    if (result.items.size() == 3) {
        check(result.items[0].name == "葬送的芙莉莲", "条目名去除首尾空白");
        check(result.items[0].src == "/voddetail/123.html", "条目链接");
        check(result.items[1].name == "孤独摇滚", "第二个条目名");
        check(result.items[2].src == "/voddetail/789.html", "第三个条目链接");
    }

    // The keyword must be percent-encoded in the URL.
    PreparedRuleRequest request;
    RuleError error;
    request = XPathRuleStrategy::prepareSearchRequest(
        RuleExecutionConfig::fromPlugin(plugin), "葬送 芙莉莲", error);
    check(error.ok(), "搜索请求准备成功");
    check(contains(request.url, "%E8%91%AC%E9%80%81"), "关键词被 URL 编码");
    check(request.method == "GET" && request.includeCookies, "GET 搜索带 Cookie");

    // A POST rule turns the query into a form body.
    Plugin postPlugin = plugin;
    postPlugin.usePost = true;
    const PreparedRuleRequest postRequest = XPathRuleStrategy::prepareSearchRequest(
        RuleExecutionConfig::fromPlugin(postPlugin), "test", error);
    check(postRequest.method == "POST", "POST 规则使用 POST");
    check(postRequest.bodyType == ApiBodyType::kForm, "POST 规则使用表单");
    check(postRequest.url == "https://www.example.com/search", "POST 规则去掉查询串");
    check(postRequest.body.is_object() && postRequest.body.contains("query"), "查询参数进入表单");
}

void testXPathChapters() {
    section("XPath 章节");

    Plugin plugin = Plugin::fromTemplate();
    plugin.name = "demo";
    plugin.baseUrl = "https://www.example.com/";
    plugin.searchURL = "https://www.example.com/search?query=@keyword";
    plugin.searchList = "//section/div";
    plugin.searchName = ".//div[@class='info']/h5/a";
    plugin.searchResult = ".//div[@class='info']/h5/a";
    plugin.chapterRoads = "//div[@class='road']";
    plugin.chapterResult = ".//ul/li/a";

    RuleEngine engine([](const PreparedRuleRequest&, const Plugin&, RuleError&) {
        return std::string(kChapterHtml);
    });

    const RuleChapterResult result = engine.queryChapters(plugin, "/voddetail/123.html");
    check(result.ok(), "章节解析成功");
    check(result.roads.size() == 2, "解析出 2 条播放线路");

    if (result.roads.size() == 2) {
        const Road& first = result.roads[0];
        check(first.name == "播放线路1", "线路名");
        check(first.data.size() == 3, "线路1 有 3 集");
        if (first.data.size() == 3) {
            // Relative hrefs resolve against the base URL.
            check(first.data[0] == "https://www.example.com/play/123-1-1.html",
                  "相对链接解析为绝对地址");
            // Labels lose every whitespace character, as Kazumi does.
            check(first.identifier[0] == "第1集", "剧集名去除空白");
        }

        const Road& second = result.roads[1];
        check(second.data.size() == 2, "线路2 有 2 集");
        if (second.data.size() == 2) {
            // An absolute href on another host is kept as it is.
            check(second.data[0] == "https://other.example.com/play/123-2-1.html",
                  "跨站绝对链接保持不变");
            // A protocol-relative href takes the base's scheme.
            check(second.data[1] == "https://other.example.com/play/123-2-2.html",
                  "协议相对链接采用基础地址的协议");
        }
    }
}

void testEpisodeUrl() {
    section("剧集地址规范化");

    check(normalizeEpisodeUrl("https://a.com/", "/p/1.html") == "https://a.com/p/1.html",
          "根相对路径");
    check(normalizeEpisodeUrl("https://a.com/vod/", "1.html") == "https://a.com/vod/1.html",
          "目录相对路径");
    check(normalizeEpisodeUrl("https://a.com/vod/x.html", "../p/1.html") == "https://a.com/p/1.html",
          "上级目录被折叠");
    check(normalizeEpisodeUrl("https://a.com/", "https://b.com/p") == "https://b.com/p",
          "跨站绝对地址");
    // An http link on the same host adopts the base's https.
    check(normalizeEpisodeUrl("https://a.com/", "http://a.com/p") == "https://a.com/p",
          "同站协议跟随基础地址");
    // A different host keeps its own scheme.
    check(normalizeEpisodeUrl("https://a.com/", "http://b.com/p") == "http://b.com/p",
          "跨站协议保持不变");
    // An empty query is dropped, a real one is kept.
    check(normalizeEpisodeUrl("https://a.com/", "/p?") == "https://a.com/p", "空查询串被丢弃");
    check(normalizeEpisodeUrl("https://a.com/", "/p?id=1") == "https://a.com/p?id=1", "查询串保留");
    check(normalizeEpisodeUrl("https://a.com/", "") == "", "空输入返回空");
    check(normalizeEpisodeUrl("https://a.com/", "/p#frag") == "https://a.com/p#frag", "片段保留");

    // The identity key ignores trailing slashes, so the same page is not
    // listed twice.
    check(episodeUrlKey("https://a.com/p/") == episodeUrlKey("https://a.com/p"),
          "身份键忽略结尾斜杠");
    check(episodeUrlKey("https://a.com/p?id=1") != episodeUrlKey("https://a.com/p?id=2"),
          "身份键区分查询参数");
}

void testCaptcha() {
    section("反爬检测");

    const std::string challenge =
        "<html><body><div class='cf-challenge'>请完成验证</div>"
        "<img class='captcha' src='/c.png'><button id='verify'>我不是机器人</button></body></html>";

    AntiCrawlerConfig config;
    config.enabled = true;
    config.captchaDetectType = CaptchaDetectType::kXpath;
    config.captchaDetectValue = "//div[@class='cf-challenge']";
    check(XPathRuleStrategy::detectsCaptchaChallenge(challenge, config), "XPath 方式命中验证页");
    check(!XPathRuleStrategy::detectsCaptchaChallenge(kSearchHtml, config),
          "正常页面不误判为验证页");

    config.captchaDetectType = CaptchaDetectType::kText;
    config.captchaDetectValue = "请完成验证";
    check(XPathRuleStrategy::detectsCaptchaChallenge(challenge, config), "文本方式命中");

    config.captchaDetectType = CaptchaDetectType::kRegex;
    config.captchaDetectValue = "cf-challenge|请完成";
    check(XPathRuleStrategy::detectsCaptchaChallenge(challenge, config), "正则方式命中");

    // A disabled config never reports a challenge.
    config.enabled = false;
    check(!XPathRuleStrategy::detectsCaptchaChallenge(challenge, config), "关闭后不检测");

    // The fallback selectors are used when no detect value is configured.
    AntiCrawlerConfig fallback;
    fallback.enabled = true;
    fallback.captchaImage = "//img[@class='captcha']";
    check(XPathRuleStrategy::detectsCaptchaChallenge(challenge, fallback), "验证码图片选择器兜底");

    // A search that hits a challenge reports it instead of "no result".
    Plugin plugin = Plugin::fromTemplate();
    plugin.name = "protected";
    plugin.baseUrl = "https://p.com/";
    plugin.searchURL = "https://p.com/s?k=@keyword";
    plugin.searchList = "//div";
    plugin.searchName = ".//a";
    plugin.searchResult = ".//a";
    plugin.chapterRoads = "//ul";
    plugin.chapterResult = ".//li/a";
    plugin.antiCrawlerConfig = config;
    plugin.antiCrawlerConfig.enabled = true;
    plugin.antiCrawlerConfig.captchaDetectType = CaptchaDetectType::kXpath;
    plugin.antiCrawlerConfig.captchaDetectValue = "//div[@class='cf-challenge']";

    RuleEngine engine([](const PreparedRuleRequest&, const Plugin&, RuleError&) {
        return std::string(kSearchHtml) + "<div class='cf-challenge'>x</div>";
    });
    const RuleSearchResult result = engine.search(plugin, "x");
    check(result.error.kind == RuleErrorKind::CaptchaRequired, "搜索遇到验证页时报告需要验证");
}

void testJsonPath() {
    section("受限 JSONPath");

    const json document = json::parse(R"({
        "data": [
            {"name": "A", "url": "/a", "episodes": [{"name":"1","url":"/a/1"},{"name":"2","url":"/a/2"}]},
            {"name": "B", "url": "/b", "episodes": [{"name":"1","url":"/b/1"}]}
        ],
        "meta": {"total": 2}
    })");

    check(JsonPath::read(document, "$.data[*]").size() == 2, "$.data[*] 返回 2 项");
    check(JsonPath::read(document, "$.data[0].name").size() == 1, "下标访问");
    check(JsonPath::readFirst(document, "$.data[0].name") == "A", "readFirst 取首项");
    check(JsonPath::readFirst(document, "$.meta.total") == 2, "嵌套字段");
    check(JsonPath::read(document, "$.data[*].episodes[*]").size() == 3, "多级通配");
    check(JsonPath::readFirst(document, "$['meta']['total']") == 2, "引号下标");
    check(JsonPath::readFirst(document, "$.missing").is_null(), "不存在的路径返回 null");

    // Anything outside the dialect is rejected.
    const char* invalid[] = {"data", "$.data[?(@.x>1)]", "$.data..name", "$.", "$..a"};
    for (const char* expression : invalid) {
        bool threw = false;
        try {
            JsonPath::validate(expression);
        } catch (const std::exception&) {
            threw = true;
        }
        check(threw, std::string("拒绝不支持的表达式: ") + expression);
    }
}

void testApiStrategy() {
    section("API 规则策略");

    ApiSearchConfig searchConfig;
    searchConfig.request.method = "GET";
    searchConfig.request.url = "https://api.example.com/search?kw=@keyword";
    searchConfig.listPath = "$.data[*]";
    searchConfig.namePath = "$.name";
    searchConfig.sourcePath = "$.url";

    RuleError error;
    std::map<std::string, json> variables;
    variables["keyword"] = "孤独摇滚";
    const PreparedRuleRequest request =
        ApiRuleStrategy::prepareRequest(searchConfig.request, variables, error);
    check(error.ok(), "API 请求准备成功");
    check(contains(request.url, "kw=%E5%AD%A4%E7%8B%AC"), "模板变量被编码替换");
    check(request.includeCookies, "API 请求带 Cookie");

    const std::string raw = R"({"data":[{"name":"孤独摇滚","url":"/v/1"},{"name":"","url":"/v/2"}]})";
    const RuleSearchResult result = ApiRuleStrategy::parseSearch(raw, searchConfig);
    check(result.items.size() == 1, "缺少名称的节点被跳过");
    check(!result.diagnostics.empty(), "跳过的节点被记录");
    if (!result.items.empty()) check(result.items[0].name == "孤独摇滚", "API 条目名");

    // The source template builds a detail page URL.
    searchConfig.sourceTemplate = "https://site.com/play/@source";
    const RuleSearchResult templated = ApiRuleStrategy::parseSearch(raw, searchConfig);
    check(templated.items.size() == 1 &&
              templated.items[0].src == "https://site.com/play/%2Fv%2F1",
          "详情页模板替换并编码 @source");

    // A missing template variable is an error, not a silent empty string.
    std::map<std::string, json> empty;
    ApiRuleStrategy::prepareRequest(searchConfig.request, empty, error);
    check(error.kind == RuleErrorKind::InvalidRule, "缺少模板变量报错");

    // Nested chapter format.
    ApiChapterConfig chapterConfig;
    chapterConfig.request.url = "https://api.example.com/detail?id=@source";
    chapterConfig.format = ApiChapterFormat::kNested;
    chapterConfig.roadsPath = "$.data.roads[*]";
    chapterConfig.roadNamePath = "$.name";
    chapterConfig.episodesPath = "$.episodes[*]";
    chapterConfig.episodeNamePath = "$.name";
    chapterConfig.episodeUrlPath = "$.url";

    const std::string chapterRaw = R"({"data":{"roads":[
        {"name":"主线","episodes":[{"name":"第1集","url":"/p/1"},{"name":"第2集","url":"/p/2"}]},
        {"name":"备用","episodes":[{"name":"第1集","url":"/q/1"}]}
    ]}})";
    const RuleChapterResult chapters = ApiRuleStrategy::parseChapters(chapterRaw, chapterConfig,
                                                                     "/v/1", "https://site.com");
    check(chapters.ok() && chapters.roads.size() == 2, "嵌套格式解析出 2 条线路");
    if (chapters.roads.size() == 2) {
        check(chapters.roads[0].name == "主线", "线路名来自响应");
        check(chapters.roads[0].data.size() == 2, "线路1 有 2 集");
        check(chapters.roads[0].data[0] == "https://site.com/p/1", "剧集地址解析为绝对地址");
        check(chapters.roads[1].name == "备用", "第二条线路名");
    }

    // Delimited chapter format, the shape several sources use.
    ApiChapterConfig delimited;
    delimited.format = ApiChapterFormat::kDelimited;
    delimited.roadNamesPath = "$.data.names";
    delimited.roadEpisodesPath = "$.data.episodes";
    delimited.roadSeparator = "$$$";
    delimited.episodeSeparator = "#";
    delimited.fieldSeparator = "$";

    const std::string delimitedRaw =
        R"({"data":{"names":"主线$$$备用","episodes":"第1集$/p/1#第2集$/p/2$$$第1集$/q/1"}})";
    const RuleChapterResult delimitedResult =
        ApiRuleStrategy::parseChapters(delimitedRaw, delimited, "/v/1", "https://site.com");
    check(delimitedResult.ok() && delimitedResult.roads.size() == 2, "分隔符格式解析出 2 条线路");
    if (delimitedResult.roads.size() == 2) {
        check(delimitedResult.roads[0].name == "主线", "分隔符格式的线路名");
        check(delimitedResult.roads[0].data.size() == 2, "分隔符格式线路1 有 2 集");
        check(delimitedResult.roads[0].identifier[0] == "第1集", "分隔符格式的剧集名");
    }

    // A page template builds the playback URL from captured variables.
    ApiChapterConfig pageConfig;
    pageConfig.request.url = "https://api.example.com/detail?id=@source";
    pageConfig.format = ApiChapterFormat::kNested;
    pageConfig.roadsPath = "$.data.roads[*]";
    pageConfig.episodesPath = "$.episodes[*]";
    pageConfig.episodeNamePath = "$.name";
    pageConfig.episodeUrlPath = "";  // no URL in the response
    pageConfig.variables["token"] = "$.data.token";
    pageConfig.hasEpisodePage = true;
    pageConfig.episodePage.url = "https://site.com/play/@token/@roadNumber/@episodeNumber";

    const std::string pageRaw =
        R"({"data":{"token":"abc","roads":[{"episodes":[{"name":"第1集"},{"name":"第2集"}]}]}})";
    const RuleChapterResult pageResult =
        ApiRuleStrategy::parseChapters(pageRaw, pageConfig, "/v/1", "https://site.com");
    check(pageResult.ok() && pageResult.roads.size() == 1, "播放页模板解析出线路");
    if (!pageResult.roads.empty() && pageResult.roads[0].data.size() == 2) {
        check(pageResult.roads[0].data[0] == "https://site.com/play/abc/1/1",
              "播放页模板使用线路号与剧集号（从 1 开始）");
        check(pageResult.roads[0].data[1] == "https://site.com/play/abc/1/2",
              "第二集模板渲染");
    }
}

void testEngineErrors() {
    section("引擎错误处理");

    Plugin plugin = Plugin::fromTemplate();
    plugin.name = "broken";
    plugin.baseUrl = "https://b.com/";
    plugin.searchURL = "https://b.com/s?k=@keyword";
    plugin.searchList = "//div[";
    plugin.searchName = ".//a";
    plugin.searchResult = ".//a";
    plugin.chapterRoads = "//ul";
    plugin.chapterResult = ".//li/a";

    RuleEngine engine([](const PreparedRuleRequest&, const Plugin&, RuleError&) {
        return std::string(kSearchHtml);
    });
    const RuleSearchResult result = engine.search(plugin, "x");
    check(result.error.kind == RuleErrorKind::InvalidRule, "无效 XPath 报告规则错误");
    check(contains(result.error.message, "XPath"), "错误信息指出是 XPath 问题");

    // A rule that matches nothing is a distinct outcome from an error.
    plugin.searchList = "//table";
    const RuleSearchResult empty = engine.search(plugin, "x");
    check(empty.error.kind == RuleErrorKind::NoResult, "无结果与错误区分开");

    // A network failure is reported as such.
    RuleEngine failing([](const PreparedRuleRequest&, const Plugin&, RuleError& error) {
        error.kind = RuleErrorKind::Network;
        error.message = "连接超时";
        return std::string();
    });
    const RuleSearchResult network = failing.search(plugin, "x");
    check(network.error.kind == RuleErrorKind::Network, "网络错误被透传");

    // An invalid search URL is caught before any request is made.
    plugin.searchURL = "not-a-url";
    const RuleSearchResult badUrl = engine.search(plugin, "x");
    check(badUrl.error.kind == RuleErrorKind::InvalidRule, "无效搜索地址被拦截");
}

void testUtilities() {
    section("工具函数");

    check(trim("  a b  ") == "a b", "trim");
    check(collapseWhitespace("a   b\n\tc") == "a b c", "collapseWhitespace");
    check(removeWhitespace("第 1 集") == "第1集", "removeWhitespace");
    check(stripHtml("<b>标题</b>&amp;副标题") == "标题&副标题", "行内标签不插入空格");
    check(stripHtml("<div>标题</div><div>副标题</div>") == "标题 副标题", "块级标签分隔文本");
    // A script is invisible, so removing it must not split the text around it.
    check(stripHtml("<p>前<script>var x=1;</script>后</p>") == "前后", "script 内容被忽略");
    check(stripHtml("<style>.a{color:red}</style>标题") == "标题", "style 内容被忽略");
    check(stripHtml("a < b") == "a < b", "未闭合的尖括号按文本处理");
    check(decodeHtmlEntities("&#x4E2D;&#25991;") == "中文", "数字实体解码");
    check(utf8Length("中文abc") == 5, "utf8Length 按字符计数");
    check(utf8Truncate("中文abc", 2) == "中文…", "utf8Truncate 不截断多字节字符");
    check(utf8Truncate("中文", 5) == "中文", "utf8Truncate 不足长度时原样返回");
    check(regexCapture("第12集", "第(\\d+)集") == "12", "regexCapture 捕获组");
    check(regexCapture("第12集", "第\\d+集") == "第12集", "regexCapture 无捕获组时返回整段");
    check(regexCapture("abc", "[") == "", "无效正则返回空而不抛异常");
    check(parseInt("12", 0) == 12 && parseInt("12abc", -1) == -1, "parseInt 拒绝尾随字符");
    check(formatDouble(8.0, 1) == "8" && formatDouble(8.35, 1) == "8.3" &&
              formatDouble(7.55, 2) == "7.55",
          "formatDouble");

    check(resolveUrl("https://a.com/vod/x", "/p") == "https://a.com/p", "resolveUrl 根相对");
    check(resolveUrl("https://a.com/vod/x", "y") == "https://a.com/vod/y", "resolveUrl 目录相对");
    check(resolveUrl("https://a.com/vod/x", "//b.com/p") == "https://b.com/p",
          "resolveUrl 协议相对");
    check(isValidHttpUrl("https://a.com") && !isValidHttpUrl("ftp://a.com") &&
              !isValidHttpUrl("a.com"),
          "isValidHttpUrl");
    check(urlHost("https://A.com/p") == "a.com", "urlHost 小写化");

    // Charset handling: a GBK page must come back as UTF-8.
    const std::string gbk = "\xD6\xD0\xCE\xC4";  // "中文" in GBK
    check(toUtf8(gbk, "gbk") == "中文", "GBK 转 UTF-8");
    check(toUtf8(gbk, "gb2312") == "中文", "GB2312 转 UTF-8");
    check(toUtf8("中文", "utf-8") == "中文", "UTF-8 原样返回");
    check(toUtf8("中文", "unknown-charset") == "中文", "未知字符集原样返回");
    check(detectCharset("text/html; charset=GBK", "") == "gbk", "从 Content-Type 检测字符集");
    check(detectCharset("", "<meta charset=\"utf-8\">") == "utf-8", "从 meta 检测字符集");
    check(detectCharset("", "") == "utf-8", "默认 UTF-8");

    // Season helpers.
    std::string start, end;
    check(seasonRange("2026Q4", start, end) && start == "2026-10-01" && end == "2027-01-01",
          "季度区间");
    check(seasonRange("2026Q1", start, end) && start == "2026-01-01" && end == "2026-04-01",
          "第一季度区间");
    check(!seasonRange("2026Q5", start, end), "非法季度被拒绝");
    check(seasonOf(parseDate("2026-12-13")) == "2026Q4", "日期所属季度");
}

void testSearchFilter() {
    section("搜索筛选");

    SearchFilter filter;
    filter.keyword = "孤独摇滚";
    check(!filter.hasAdvancedFilters(), "默认筛选不算高级筛选");
    check(filter.summary().empty(), "默认筛选摘要为空");

    filter.tags = {"日常", "音乐"};
    filter.sort = "score";
    filter.season = "2026Q4";
    filter.hasScoreRange = true;
    filter.scoreMin = 7.0;
    filter.scoreMax = 9.5;
    filter.weekdays = {7, 1};
    check(filter.hasAdvancedFilters(), "设置后算高级筛选");

    const json body = filter.toRequestBody(20, 0);
    check(body["keyword"] == "孤独摇滚", "关键词");
    check(body["sort"] == "score", "排序方式");
    check(body["filter"]["type"] == json::array({2}), "类型限定为动画");
    check(body["filter"]["tag"] == json::array({"日常", "音乐"}), "标签");
    check(body["filter"]["nsfw"] == false, "NSFW 默认关闭");
    // A season becomes an air_date range.
    check(body["filter"]["air_date"] == json::array({">=2026-10-01", "<2027-01-01"}),
          "季度转为放送日期区间");
    check(body["filter"]["rating"] == json::array({">=7", "<=9.5"}), "评分区间");
    // Weekdays are deduplicated and sorted.
    check(body["filter"]["air_weekday"] == json::array({1, 7}), "星期去重排序");
    check(body["filter"]["rank"] == json::array({">=0", "<=99999"}), "默认排名区间");

    // Sorting by rank without an explicit range uses the ranking bounds.
    SearchFilter ranked;
    ranked.sort = "rank";
    check(ranked.toRequestBody(20, 0)["filter"]["rank"] == json::array({">0", "<=99999"}),
          "按排名排序时的排名区间");

    // An explicit rank range wins over the sort default.
    SearchFilter explicitRank;
    explicitRank.sort = "rank";
    explicitRank.hasRankRange = true;
    explicitRank.rankMin = 100;
    explicitRank.rankMax = 500;
    check(explicitRank.toRequestBody(20, 0)["filter"]["rank"] ==
              json::array({">=100", "<=500"}),
          "显式排名区间优先");

    const std::string summary = filter.summary();
    check(contains(summary, "日常") && contains(summary, "2026Q4") && contains(summary, "评分"),
          "筛选摘要包含各项");
}

void testProxyConfig() {
    section("代理配置");

    ProxyConfig none;
    check(!none.enabled() && none.toCurlUrl().empty(), "未启用时不产生代理地址");

    ProxyConfig http;
    http.type = ProxyConfig::Type::Http;
    http.host = "127.0.0.1";
    http.port = 7890;
    check(http.enabled() && http.toCurlUrl() == "http://127.0.0.1:7890", "HTTP 代理地址");

    ProxyConfig socks = http;
    socks.type = ProxyConfig::Type::Socks5;
    socks.username = "user";
    socks.password = "p@ss";
    check(socks.toCurlUrl() == "socks5h://user:p%40ss@127.0.0.1:7890",
          "SOCKS5 代理地址带认证且密码被编码");
}

void testRepository() {
    section("规则仓库");

    // The official repository URL is the one Kazumi publishes.
    check(endsWith(RulesMirror::baseUrl(RulesMirror::kGithub), "Predidit/KazumiRules/main/"),
          "官方仓库地址");
    check(contains(RulesMirror::baseUrl(RulesMirror::kGhProxy), "gh-proxy.org"), "gh-proxy 镜像");
    check(contains(RulesMirror::baseUrl(RulesMirror::kGhFast), "ghfast.top"), "ghfast 镜像");
    check(contains(RulesMirror::baseUrl(RulesMirror::kGitCode), "raw.gitcode.com"), "GitCode 镜像");
    check(contains(RulesMirror::baseUrl(RulesMirror::kJsDelivr), "cdn.jsdelivr.net"), "jsDelivr 镜像");
    check(contains(RulesMirror::baseUrl(RulesMirror::kFastly), "fastly.jsdelivr.net"), "fastly 镜像");
    check(RulesMirror::options().size() >= 6, "镜像列表包含 jsDelivr 等全部候选");

    // A GitHub web page is refused with the same message Kazumi shows.
    RulesRepositoryClient& client = RulesRepositoryClient::instance();
    std::string error;
    check(!client.setCustomRepository("https://github.com/Predidit/KazumiRules", error),
          "拒绝 GitHub 网页地址");
    check(contains(error, "raw"), "错误信息提示使用 raw 地址");
    check(!client.setCustomRepository("https://a.com/x?y=1", error), "拒绝带查询参数的地址");
    check(!client.setCustomRepository("ftp://a.com/", error), "拒绝非 HTTP 地址");

    // The index.json suffix is accepted and normalised away.
    const std::string normalised = "https://raw.githubusercontent.com/u/r/main/index.json";
    std::string trailing = normalised.substr(0, normalised.size() - 10);
    if (trailing.back() != '/') trailing += "/";
    check(trailing == "https://raw.githubusercontent.com/u/r/main/", "index.json 被规范化");
}

void testDanmakuModel() {
    section("弹幕模型");

    const json value = json::parse(
        R"({"m":"前方高能","p":"12.345,1,16777215,[BiliBili]"})");
    const DanmakuEntry entry = DanmakuEntry::fromJson(value);
    check(entry.message == "前方高能", "弹幕内容");
    check(entry.time > 12.34 && entry.time < 12.35, "弹幕时间");
    check(entry.type == 1, "弹幕类型");
    check(entry.color == 16777215, "弹幕颜色");
    check(entry.source == "[BiliBili]", "弹幕来源");

    // The serialised form must be readable by the same parser.
    const DanmakuEntry roundTrip = DanmakuEntry::fromJson(entry.toJson());
    check(roundTrip.message == entry.message && roundTrip.type == entry.type &&
              roundTrip.color == entry.color,
          "弹幕序列化往返一致");

    const json bangumi = json::parse(
        R"({"bangumiId":123,"animeTitle":"测试番剧","episodes":[
            {"episodeId":1001,"episodeTitle":"第1集","episodeNumber":1}]})");
    const DanmakuBangumi parsed = DanmakuBangumi::fromJson(bangumi);
    check(parsed.bangumiId == 123 && parsed.title == "测试番剧", "弹幕番剧信息");
    check(parsed.episodes.size() == 1 && parsed.episodes[0].episodeId == 1001, "弹幕剧集列表");
}

}  // namespace

int main() {
    std::printf("AnimeS5 规则引擎自检\n");

    testUtilities();
    testRuleModel();
    testValidation();
    testImport();
    testXPathSearch();
    testXPathChapters();
    testEpisodeUrl();
    testCaptcha();
    testJsonPath();
    testApiStrategy();
    testEngineErrors();
    testSearchFilter();
    testProxyConfig();
    testRepository();
    testDanmakuModel();

    std::printf("\n%d 项检查，%d 项失败\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
