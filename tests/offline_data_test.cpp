// AnimeS5 - host self-test for the offline snapshot, error codes and the
// rule catalogue cache. Runs on the build machine (no console needed).
#include <cstdio>
#include <string>

#include "../src/api/api.hpp"
#include "../src/core/http.hpp"
#include "../src/core/offline.hpp"
#include "../src/core/store.hpp"
#include "../src/core/util.hpp"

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

}  // namespace

int main(int argc, char** argv) {
    const std::string assets = argc > 1 ? argv[1] : "assets";
    paths::setAssetsRoot(assets);

    section("错误代码");
    {
        HttpResponse timeout;
        timeout.code = 28;
        timeout.error = "Timeout was reached";
        check(timeout.errorCodeText().find("28") != std::string::npos, "超时包含错误代码 28");
        check(timeout.errorCodeText().find("超时") != std::string::npos, "超时带中文说明");
        check(timeout.errorSummary().find("Timeout") != std::string::npos, "summary 保留详情");

        HttpResponse dns;
        dns.code = 6;
        dns.error = "Could not resolve host: api.kazumi.fyi";
        check(dns.errorCodeText().find("无法解析主机") != std::string::npos, "DNS 错误说明");
        check(dns.errorSummary().find("api.kazumi.fyi") != std::string::npos, "DNS 错误保留主机名");

        HttpResponse http404;
        http404.status = 404;
        check(http404.errorCodeText() == "HTTP 404", "HTTP 状态码格式");

        HttpResponse ok;
        ok.status = 200;
        check(ok.errorCodeText().empty(), "成功响应没有错误代码");
    }

    section("离线快照");
    {
        check(OfflineData::available(), "离线快照可读");
        check(!OfflineData::generatedAt().empty(), "快照带生成日期");
        check(OfflineData::catalog().size() > 200, "离线目录条目充足");

        const std::vector<BangumiItem> popular = OfflineData::popular("", 24, 0);
        check(popular.size() == 24, "首页离线取 24 条");
        check(OfflineData::hasCover(popular.front().id), "内置封面索引可查询");
        {
            BangumiItem remote = popular.front();
            remote.imageUrl = "https://lain.bgm.tv/example.jpg";
            std::vector<BangumiItem> items = {remote};
            OfflineData::applyLocalCovers(items);
            check(startsWith(items.front().imageUrl, "offline:"), "联网结果复用内置封面");
        }
        bool hasCover = false;
        bool hasOfflineUrl = false;
        for (const auto& item : popular) {
            if (!item.imageUrl.empty()) hasCover = true;
            if (startsWith(item.imageUrl, "offline:")) hasOfflineUrl = true;
        }
        check(hasCover, "离线条目带封面地址");
        check(hasOfflineUrl, "离线条目使用内置封面");
        if (hasOfflineUrl) {
            std::string bytes;
            check(OfflineData::readCover(popular.front().imageUrl, bytes) && bytes.size() > 1024,
                  "内置封面可读");
            check(bytes.size() > 2 && static_cast<unsigned char>(bytes[0]) == 0xFF &&
                      static_cast<unsigned char>(bytes[1]) == 0xD8,
                  "内置封面是 JPEG");
        }

        const std::vector<BangumiItem> fantasy = OfflineData::popular("奇幻", 30, 0);
        check(!fantasy.empty(), "离线标签筛选有结果");
        bool allTagged = true;
        for (const auto& item : fantasy) {
            const bool tagged =
                std::find(item.tags.begin(), item.tags.end(), "奇幻") != item.tags.end() ||
                std::find(item.metaTags.begin(), item.metaTags.end(), "奇幻") != item.metaTags.end();
            if (!tagged) allTagged = false;
        }
        check(allTagged, "离线标签筛选结果都带该标签");

        const std::vector<BangumiItem> page2 = OfflineData::popular("", 24, 24);
        check(page2.size() == 24 && page2.front().id != popular.front().id, "离线分页生效");

        bool anyDay = false;
        for (const auto& day : OfflineData::calendar()) anyDay = anyDay || !day.empty();
        check(anyDay, "离线时间表有数据");
    }

    section("条目解析");
    {
        // The mirror's popularity list carries the date inside `info`.
        const json mirrorItem = json::parse(R"({
            "id": 554779,
            "name": "テスト",
            "nameCN": "测试番剧",
            "info": "12话 / 2026年10月3日 / スタッフ",
            "metaTags": ["奇幻", "校园"],
            "rating": {"score": 7.85, "rank": 367},
            "images": {"common": "https://lain.bgm.tv/common.jpg"},
            "type": 2
        })");
        const BangumiItem item = BangumiItem::fromJson(mirrorItem);
        check(item.id == 554779, "条目 id");
        check(item.displayName() == "测试番剧", "中文名优先");
        check(item.airDate == "2026-10-03", "从 info 提取放送日期");
        check(item.airWeekday == 6, "放送星期正确");
        check(item.metaTags.size() == 2, "metaTags 读取");
        check(item.score > 7.8 && item.rank == 367, "评分与排名");
    }

    section("数据源与回退");
    {
        // In the sandbox the mirror answers, so this exercises the real path.
        PopularResult page = BangumiApi::instance().popular("", 12, 0);
        if (!page.items.empty()) {
            check(!page.report.source.empty(), "热门列表记录数据源");
            check(page.items.size() <= 12, "热门列表遵守 limit");
        } else {
            check(page.report.hasFailures(), "无数据时带失败原因");
        }

        // A failure report prints the error codes of every host tried.
        FetchReport report;
        report.addFailure("api.kazumi.fyi", "错误代码 6（无法解析主机）");
        report.addFailure("next.bgm.tv", "错误代码 6（无法解析主机）");
        check(report.failureText().find("错误代码 6") != std::string::npos, "失败报告含错误代码");
        check(report.failureText().find("api.kazumi.fyi") != std::string::npos, "失败报告含主机名");
        check(report.failureText().find("；") != std::string::npos, "多源失败用分号连接");
        report.addFailure("api.kazumi.fyi", "错误代码 6（无法解析主机）");
        check(report.failures.size() == 2, "重复失败不重复记录");

        FetchReport calReport;
        auto week = BangumiApi::instance().calendar(&calReport);
        bool any = false;
        for (const auto& day : week) any = any || !day.empty();
        if (any) check(!calReport.source.empty(), "日历记录数据源");

        // Break the network (an unreachable proxy) and verify the home page
        // still loads from the snapshot and reports every source's error code.
        ProxyConfig broken;
        broken.type = ProxyConfig::Type::Http;
        broken.host = "127.0.0.1";
        broken.port = 1;
        HttpClient::instance().setProxy(broken);
        PopularResult fallback = BangumiApi::instance().popular("", 24, 0);
        check(fallback.report.offline, "全部数据源失败时回退到离线快照");
        check(fallback.items.size() == 24, "离线回退仍有 24 条");
        check(fallback.report.failureText().find("错误代码 7") != std::string::npos,
              "失败报告包含连接错误代码 7");
        check(fallback.report.failureText().find("api.kazumi.fyi") != std::string::npos,
              "失败报告点名镜像主机");

        FetchReport searchReport;
        SearchFilter filter;
        filter.keyword = "";
        BangumiSearchPage offlineSearch = BangumiApi::instance().search(filter, 10, 0, &searchReport);
        check(!offlineSearch.items.empty(), "断网时搜索走离线目录");
        check(searchReport.source.find("离线") != std::string::npos, "搜索标注离线目录");
        HttpClient::instance().setProxy(ProxyConfig());
    }

    section("规则镜像");
    {
        check(RulesMirror::options().size() >= 8, "规则镜像候选不少于 8 个");
        bool hasPreload = false;
        for (const auto& option : RulesMirror::options()) {
            if (option.first == RulesMirror::kGhProxy) hasPreload = option.second == "gh-proxy";
        }
        check(hasPreload, "gh-proxy 在候选列表里");
        check(RulesMirror::baseUrl(RulesMirror::kGhProxy) == "https://gh-proxy.org/", "gh-proxy 地址");
        check(RulesMirror::baseUrl(RulesMirror::kGhFast) == "https://ghfast.top/", "ghfast 地址");
        check(RulesMirror::baseUrl(RulesMirror::kGhProxyCom) == "https://gh-proxy.com/",
              "gh-proxy.com 地址");
        check(RulesMirror::baseUrl(RulesMirror::kGhProxyNet) == "https://ghproxy.net/",
              "ghproxy.net 地址");

        paths::setDataRoot("/tmp/animes5-selftest");
        fsutil::ensureDirectory(paths::dataRoot());
        fsutil::ensureDirectory(paths::cacheDirectory());
        std::vector<RuleCatalogEntry> catalog;
        std::string catalogError;
        const bool fetched = RulesRepositoryClient::instance().fetchCatalog(catalog, catalogError);
        if (fetched) {
            check(catalog.size() >= 10, "规则目录可下载");
            check(catalog.front().name.size() > 0, "目录条目有名称");
            std::vector<RuleCatalogEntry> cached;
            check(RulesRepositoryClient::instance().loadCachedCatalog(cached), "规则目录写入缓存");
            check(cached.size() == catalog.size(), "缓存目录条目数一致");
            Plugin plugin;
            std::string ruleError;
            const bool ruleOk = RulesRepositoryClient::instance().fetchRule(catalog.front().name,
                                                                              plugin, ruleError);
            check(ruleOk && !plugin.name.empty(), "单条规则可下载");
        } else {
            // The sandbox has no route to the repository: the error must at
            // least carry error codes for the sources that were tried.
            check(catalogError.find("：") != std::string::npos, "目录失败信息列出各镜像");
        }
    }

    std::printf("\n%d 项检查，%d 项失败\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
