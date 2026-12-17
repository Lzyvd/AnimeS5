// AnimeS5 - live rule engine check.
//
// Runs a real Kazumi rule against its real site through the full pipeline
// (HTTP + XPath). Used during development to confirm the engine matches what
// the sites actually serve; it is not part of the shipped application.
#include <cstdio>
#include <string>

#include "../src/core/http.hpp"
#include "../src/core/logger.hpp"
#include "../src/core/util.hpp"
#include "../src/rule/rule_engine.hpp"

using namespace animes5;

int main(int argc, char** argv) {
    const std::string ruleName = argc > 1 ? argv[1] : "LMM";
    const std::string keyword = argc > 2 ? argv[2] : "孤独摇滚";

    Logger::instance().setLevel(LogLevel::Warn);

    const std::string url = "https://raw.githubusercontent.com/Predidit/KazumiRules/main/" +
                            ruleName + ".json";
    std::string body;
    if (!HttpClient::instance().fetchBytes(url, body)) {
        std::printf("无法下载规则 %s\n", ruleName.c_str());
        return 1;
    }

    Plugin plugin;
    try {
        plugin = Plugin::fromJson(json::parse(body));
    } catch (const std::exception& error) {
        std::printf("规则解析失败: %s\n", error.what());
        return 1;
    }

    std::printf("规则: %s v%s (api %s)\n", plugin.name.c_str(), plugin.version.c_str(),
                plugin.api.c_str());
    std::printf("基础地址: %s\n", plugin.baseUrl.c_str());
    std::printf("搜索地址: %s\n", plugin.searchURL.c_str());
    const std::vector<std::string> problems = plugin.validate();
    if (!problems.empty()) {
        for (const auto& problem : problems) std::printf("  校验: %s\n", problem.c_str());
    }

    RuleEngine engine;
    const RuleSearchResult result = engine.search(plugin, keyword);
    if (!result.ok()) {
        std::printf("搜索失败: %s\n", result.error.message.c_str());
        return 1;
    }

    std::printf("搜索「%s」得到 %zu 条:\n", keyword.c_str(), result.items.size());
    for (size_t i = 0; i < result.items.size() && i < 5; ++i) {
        std::printf("  [%zu] %s\n       %s\n", i, result.items[i].name.c_str(),
                    result.items[i].src.c_str());
    }
    if (!result.diagnostics.empty()) {
        std::printf("  跳过 %zu 个节点\n", result.diagnostics.size());
    }

    if (result.items.empty()) return 1;

    const RuleChapterResult chapters = engine.queryChapters(plugin, result.items[0].src);
    if (!chapters.ok()) {
        std::printf("章节失败: %s\n", chapters.error.message.c_str());
        return 1;
    }

    std::printf("第一条的播放线路: %zu 条\n", chapters.roads.size());
    for (const auto& road : chapters.roads) {
        std::printf("  %s: %zu 集\n", road.name.c_str(), road.data.size());
        for (size_t i = 0; i < road.data.size() && i < 3; ++i) {
            std::printf("    %s -> %s\n", road.identifier[i].c_str(), road.data[i].c_str());
        }
    }
    return 0;
}
