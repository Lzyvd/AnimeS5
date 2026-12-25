// AnimeS5 - overlays: the search filter, the detail page, the player, the rule
// manager and the settings pages.
#include "pages.hpp"

#include <algorithm>
#include <atomic>
#include <map>

#include <borealis.hpp>
#include <borealis/core/thread.hpp>
#include <borealis/core/input.hpp>
#include <borealis/views/button.hpp>
#include <borealis/views/dialog.hpp>
#include <borealis/views/progress_spinner.hpp>

#include "../core/collect.hpp"
#include "../core/image_cache.hpp"
#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"
#include "../player/danmaku.hpp"
#include "../player/mpv_player.hpp"
#include "../player/super_res.hpp"
#include "../rule/rule_engine.hpp"
#include "overlay_base.hpp"
#include "overlays.hpp"

namespace animes5 {
namespace {

using ::animes5::nvgColor;
using ::animes5::Overlay;
using ::animes5::SettingRow;
using ::animes5::makeLoading;
using ::animes5::pickValue;

}  // namespace

// ------------------------------------------------------------------ toast ---

void showToast(Shell* shell, const std::string& message) {
    if (shell == nullptr || message.empty()) return;
    brls::Application::notify(message);
}

// ----------------------------------------------------------- search filter ---

void openSearchFilter(Shell* shell, const SearchFilter& initial,
                      const std::function<void(const SearchFilter&)>& onApply) {
    if (shell == nullptr) return;

    // Heap-owned: every callback below outlives this function.
    auto draft = std::make_shared<SearchFilter>(initial);
    auto* overlay = new Overlay("筛选");
    overlay->setCloseCallback([shell]() { shell->popOverlay(); });

    auto* content = overlay->content();
    auto* scroller = new brls::ScrollingFrame();
    scroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    scroller->setGrow(1.0f);
    scroller->setWidthPercentage(100);
    auto* inner = new brls::Box(brls::Axis::COLUMN);
    inner->setWidthPercentage(100);
    scroller->setContentView(inner);
    content->addView(scroller);

    // 排序方式
    auto* sortHeader = new SectionHeader();
    sortHeader->setTitle("排序方式");
    inner->addView(sortHeader);

    const std::vector<std::string> sortLabels = {"按热度排序", "按排名排序", "按评分排序", "按匹配排序"};
    const std::vector<std::string> sortValues = {"heat", "rank", "score", "match"};
    auto* sortRow = new SettingRow("排序", "", []() {});
    sortRow->registerClickAction([sortRow, sortLabels, sortValues, draft](brls::View*) {
        pickValue("排序方式", sortLabels, sortValues, draft->sort,
                  [draft, sortRow, sortLabels, sortValues](const std::string& value) {
                      draft->sort = value;
                      const auto it = std::find(sortValues.begin(), sortValues.end(), value);
                      if (it != sortValues.end()) {
                          sortRow->setValue(sortLabels[static_cast<size_t>(it - sortValues.begin())]);
                      }
                  });
        return true;
    });
    {
        const auto it = std::find(sortValues.begin(), sortValues.end(), draft->sort);
        sortRow->setValue(sortLabels[static_cast<size_t>(
            it == sortValues.end() ? 0 : (it - sortValues.begin()))]);
    }
    inner->addView(sortRow);

    // 题材标签
    auto* tagHeader = new SectionHeader();
    tagHeader->setTitle("题材标签");
    tagHeader->setSubtitle("可多选");
    inner->addView(tagHeader);

    static const char* kCommonTags[] = {"日本", "TV", "漫画改", "轻小说改", "原创", "日常", "喜剧",
                                        "恋爱", "奇幻", "科幻", "战斗", "音乐", "校园", "悬疑",
                                        "运动", "百合", "热血", "治愈"};
    std::vector<std::string> tagLabels;
    std::vector<bool> tagSelected;
    for (const char* tag : kCommonTags) {
        tagLabels.emplace_back(tag);
        tagSelected.push_back(std::find(draft->tags.begin(), draft->tags.end(), tag) !=
                              draft->tags.end());
    }
    auto* tagRow = new ChipRow();
    tagRow->setChips(tagLabels, tagSelected);
    tagRow->setSelectCallback([draft, tagLabels](int index, bool selected) {
        if (index < 0 || index >= static_cast<int>(tagLabels.size())) return;
        const std::string tag = tagLabels[static_cast<size_t>(index)];
        auto it = std::find(draft->tags.begin(), draft->tags.end(), tag);
        if (selected && it == draft->tags.end()) {
            draft->tags.push_back(tag);
        } else if (!selected && it != draft->tags.end()) {
            draft->tags.erase(it);
        }
    });
    inner->addView(tagRow);

    // 放送星期
    auto* weekdayHeader = new SectionHeader();
    weekdayHeader->setTitle("放送星期");
    inner->addView(weekdayHeader);

    std::vector<bool> weekdaySelected;
    for (int day = 1; day <= 7; ++day) {
        weekdaySelected.push_back(std::find(draft->weekdays.begin(), draft->weekdays.end(), day) !=
                                  draft->weekdays.end());
    }
    auto* weekdayRow = new ChipRow();
    weekdayRow->setChips({"周一", "周二", "周三", "周四", "周五", "周六", "周日"}, weekdaySelected);
    weekdayRow->setSelectCallback([draft](int index, bool selected) {
        const int day = index + 1;
        auto it = std::find(draft->weekdays.begin(), draft->weekdays.end(), day);
        if (selected && it == draft->weekdays.end()) {
            draft->weekdays.push_back(day);
        } else if (!selected && it != draft->weekdays.end()) {
            draft->weekdays.erase(it);
        }
    });
    inner->addView(weekdayRow);

    // 放送季度
    auto* seasonHeader = new SectionHeader();
    seasonHeader->setTitle("放送季度");
    inner->addView(seasonHeader);

    std::vector<std::string> seasonLabels = {"不限"};
    std::vector<std::string> seasonValues = {""};
    const long long now = nowMs();
    for (int i = 0; i < 12; ++i) {
        const long long shifted = now - static_cast<long long>(i) * 91LL * 24LL * 3600LL * 1000LL;
        const std::string candidate = seasonOf(shifted);
        if (std::find(seasonValues.begin(), seasonValues.end(), candidate) == seasonValues.end()) {
            seasonValues.push_back(candidate);
            seasonLabels.push_back(candidate);
        }
    }
    auto* seasonRow = new SettingRow("季度", "", []() {});
    seasonRow->registerClickAction([seasonRow, draft, seasonLabels, seasonValues](brls::View*) {
        pickValue("放送季度", seasonLabels, seasonValues, draft->season,
                  [draft, seasonRow](const std::string& value) {
                      draft->season = value;
                      // A season and a custom range are mutually exclusive.
                      draft->hasDateRange = false;
                      seasonRow->setValue(value.empty() ? "不限" : value);
                  });
        return true;
    });
    seasonRow->setValue(draft->season.empty() ? "不限" : draft->season);
    inner->addView(seasonRow);

    // 评分区间
    auto* scoreHeader = new SectionHeader();
    scoreHeader->setTitle("评分与排名");
    inner->addView(scoreHeader);

    std::vector<std::string> scoreLabels = {"不限", "6 分以上", "7 分以上", "8 分以上", "9 分以上"};
    std::vector<std::string> scoreValues = {"0", "6", "7", "8", "9"};
    auto* scoreRow = new SettingRow("最低评分", "", []() {});
    scoreRow->registerClickAction([scoreRow, draft, scoreLabels, scoreValues](brls::View*) {
        pickValue("最低评分", scoreLabels, scoreValues,
                  formatDouble(draft->hasScoreRange ? draft->scoreMin : 0.0, 1),
                  [draft, scoreRow](const std::string& value) {
                      const double minimum = parseDouble(value, 0.0);
                      if (minimum <= 0.0) {
                          draft->hasScoreRange = false;
                          draft->scoreMin = 0.0;
                          draft->scoreMax = 0.0;
                          scoreRow->setValue("不限");
                      } else {
                          draft->hasScoreRange = true;
                          draft->scoreMin = minimum;
                          draft->scoreMax = 10.0;
                          scoreRow->setValue(formatDouble(minimum, 1) + " 分以上");
                      }
                  });
        return true;
    });
    scoreRow->setValue(draft->hasScoreRange ? formatDouble(draft->scoreMin, 1) + " 分以上" : "不限");
    inner->addView(scoreRow);

    // NSFW
    auto* nsfwRow = new SettingRow("显示 NSFW 条目", "默认关闭", []() {});
    nsfwRow->registerClickAction([draft, nsfwRow](brls::View*) {
        draft->nsfw = !draft->nsfw;
        nsfwRow->setValue(draft->nsfw ? "开启" : "关闭");
        return true;
    });
    nsfwRow->setValue(draft->nsfw ? "开启" : "关闭");
    inner->addView(nsfwRow);

    // The apply and reset actions.
    auto* actions = new brls::Box(brls::Axis::ROW);
    actions->setWidthPercentage(100);
    actions->setMarginTop(space::lg);

    auto* applyButton = new brls::Button();
    applyButton->setStyle(&brls::BUTTONSTYLE_PRIMARY);
    applyButton->setText("应用筛选");
    applyButton->setMarginRight(space::md);
    applyButton->registerClickAction([shell, onApply, draft](brls::View*) {
        onApply(*draft);
        shell->popOverlay();
        return true;
    });
    actions->addView(applyButton);

    auto* resetButton = new brls::Button();
    resetButton->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
    resetButton->setText("重置");
    resetButton->registerClickAction([shell, onApply, initial](brls::View*) {
        SearchFilter cleared;
        cleared.keyword = initial.keyword;
        onApply(cleared);
        shell->popOverlay();
        return true;
    });
    actions->addView(resetButton);
    inner->addView(actions);

    shell->pushOverlay(overlay);
}

// ------------------------------------------------------------------ detail ---

namespace {

/// The detail page: cover, synopsis, the source picker and the episode list.
class DetailOverlay : public Overlay {
public:
    ~DetailOverlay() override { alive->store(false); }

    DetailOverlay(Shell* shell, const BangumiItem& item)
        : Overlay(item.displayName()), shell_(shell), item_(item) {
        // The ambient backdrop follows the anime being looked at.
        if (shell != nullptr && !item.imageUrl.empty()) shell->setBackdropCover(item.imageUrl);
        auto* content = this->content();

        // One outer scroller: at the larger UI scales (150-200%) the fixed
        // ticket has to scroll as a whole instead of squeezing the source list
        // into a few pixels.
        auto* scroller = new brls::ScrollingFrame();
        scroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
        scroller->setGrow(1.0f);
        scroller->setWidthPercentage(100);
        auto* page = new brls::Box(brls::Axis::COLUMN);
        page->setWidthPercentage(100);

        auto* top = new brls::Box(brls::Axis::ROW);
        top->setWidthPercentage(100);
        top->setMarginBottom(space::lg);

        auto* cover = new brls::Image();
        cover->setWidth(200.0f);
        cover->setHeight(284.0f);
        cover->setScalingType(brls::ImageScalingType::FILL);
        cover->setCornerRadius(shape::cornerLarge);
        cover->setBackgroundColor(nvgColor(currentScheme().surfaceContainerHigh));
        top->addView(cover);

        if (!item.imageUrl.empty()) {
            auto aliveFlag = alive;
            ImageCache::instance().load(
                BangumiApi::accelerateImage(item.imageUrl),
                [cover, aliveFlag](const std::string& bytes) {
                    brls::sync([cover, aliveFlag, bytes]() {
                        if (!aliveFlag->load() || bytes.empty()) return;
                        cover->setImageFromMem(
                            reinterpret_cast<const unsigned char*>(bytes.data()),
                            static_cast<int>(bytes.size()));
                    });
                });
        }

        auto* info = new brls::Box(brls::Axis::COLUMN);
        info->setGrow(1.0f);
        info->setMarginLeft(space::lg);

        auto* name = new brls::Label();
        name->setText(item.displayName());
        name->setFontSize(type::headlineMedium);
        name->setTextColor(nvgColor(currentScheme().onSurface));
        info->addView(name);

        if (!item.name.empty() && item.name != item.displayName()) {
            auto* original = new brls::Label();
            original->setText(item.name);
            original->setFontSize(type::bodyMedium);
            original->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            info->addView(original);
        }

        auto* meta = new brls::Label();
        std::string metaText;
        if (item.score > 0.0) metaText += "★ " + formatDouble(item.score, 1) + "  ";
        if (item.rank > 0) metaText += "排名 " + std::to_string(item.rank) + "  ";
        if (!item.airDate.empty()) metaText += item.airDate;
        meta->setText(metaText);
        meta->setFontSize(type::bodyMedium);
        meta->setTextColor(nvgColor(currentScheme().primary));
        meta->setMarginTop(space::xs);
        info->addView(meta);

        auto* tags = new brls::Label();
        tags->setText(join(item.tags, " · "));
        tags->setFontSize(type::bodySmall);
        tags->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        tags->setMarginTop(space::xs);
        info->addView(tags);

        auto* summary = new brls::Label();
        summary->setText(utf8Truncate(item.summary.empty() ? "暂无简介" : item.summary, 180));
        summary->setFontSize(type::bodyMedium);
        summary->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        summary->setMarginTop(space::md);
        info->addView(summary);

        // The action row: collect and source selection.
        auto* actions = new brls::Box(brls::Axis::ROW);
        actions->setMarginTop(space::lg);

        auto* collectButton = new brls::Button();
        collectButton->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        collectButton->setText(collectTypeLabel(CollectStore::instance().typeOf(item.id)) == "未收藏"
                                   ? "加入追番"
                                   : collectTypeLabel(CollectStore::instance().typeOf(item.id)));
        collectButton->setMarginRight(space::md);
        collectButton->registerClickAction([this](brls::View*) {
            openCollectPicker();
            return true;
        });
        actions->addView(collectButton);

        auto* sourceButton = new brls::Button();
        sourceButton->setStyle(&brls::BUTTONSTYLE_BORDERED);
        sourceButton->setText("选择播放源");
        sourceButton->registerClickAction([this](brls::View*) {
            searchSources();
            return true;
        });
        actions->addView(sourceButton);
        info->addView(actions);

        top->addView(info);
        page->addView(top);

        episodesBox = new brls::Box(brls::Axis::COLUMN);
        episodesBox->setWidthPercentage(100);
        page->addView(episodesBox);

        scroller->setContentView(page);
        content->addView(scroller);

        episodesBox->addView(makeLoading("正在搜索播放源…"));
        searchSources();
    }

    void openCollectPicker() {
        static const CollectType kTypes[] = {CollectType::Watching, CollectType::Wish,
                                             CollectType::Watched, CollectType::OnHold,
                                             CollectType::Dropped};
        std::vector<std::string> labels;
        std::vector<std::string> values;
        for (CollectType type : kTypes) {
            labels.push_back(collectTypeLabel(type));
            values.push_back(std::to_string(collectTypeToInt(type)));
        }
        const int current = collectTypeToInt(CollectStore::instance().typeOf(item_.id));
        pickValue("追番状态", labels, values, std::to_string(current),
                  [this](const std::string& value) {
                      CollectItem entry;
                      entry.bangumiId = item_.id;
                      entry.name = item_.name;
                      entry.nameCn = item_.nameCn;
                      entry.imageUrl = item_.imageUrl;
                      entry.airDate = item_.airDate;
                      entry.score = item_.score;
                      entry.type = collectTypeFromInt(parseInt(value, 0));
                      entry.updatedAt = nowMs();
                      CollectStore::instance().upsert(entry);
                      showToast(shell_, "已设为「" + collectTypeLabel(entry.type) + "」");
                  });
    }

    void searchSources() {
        episodesBox->clearViews();
        episodesBox->addView(makeLoading("正在搜索播放源…"));

        const BangumiItem item = item_;
        const std::vector<Plugin> plugins = PluginRepository::instance().enabled();
        const int generation = ++searchGeneration_;
        if (plugins.empty()) {
            sources.clear();
            sourceFailures_.clear();
            renderSources();
            return;
        }

        // One task per rule, no outer coordinator: the pool's six workers all
        // search at once and each result is collected under a shared lock.
        struct Shared {
            std::mutex mutex;
            std::vector<std::pair<Plugin, std::vector<SearchItem>>> results;
            std::vector<std::string> failures;
            size_t done = 0;
            size_t total = 0;
        };
        auto shared = std::make_shared<Shared>();
        shared->total = plugins.size();
        auto aliveFlag = alive;
        for (const Plugin& plugin : plugins) {
            ThreadPool::instance().post([this, aliveFlag, generation, plugin, item, shared]() {
                RuleSearchResult result;
                try {
                    RuleEngine engine;
                    result = engine.search(plugin, item.displayName());
                } catch (const std::exception& error) {
                    result.error.message = std::string("内部错误: ") + error.what();
                } catch (...) {
                    result.error.message = "内部未知错误";
                }
                bool finished = false;
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    if (!result.items.empty()) {
                        shared->results.emplace_back(plugin, result.items);
                    } else if (!result.error.message.empty()) {
                        shared->failures.push_back(plugin.name + ": " + result.error.message);
                    }
                    ++shared->done;
                    finished = shared->done >= shared->total;
                }
                if (finished) {
                    brls::sync([this, aliveFlag, generation, shared]() {
                        if (!aliveFlag->load() || generation != searchGeneration_) return;
                        sources = std::move(shared->results);
                        sourceFailures_ = std::move(shared->failures);
                        renderSources();
                    });
                }
            });
        }
    }

    void renderSources() {
        episodesBox->clearViews();
        if (sources.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("没有找到播放源");
            empty->setMessage("请在「我的 → 规则管理」中导入或更新规则。");
            empty->setRetry([this]() { searchSources(); });
            episodesBox->addView(empty);
            return;
        }

        auto* header = new SectionHeader();
        header->setTitle("播放源");
        header->setSubtitle("共 " + std::to_string(sources.size()) + " 个源有结果");
        episodesBox->addView(header);

        auto* list = new brls::Box(brls::Axis::COLUMN);
        list->setWidthPercentage(100);

        for (const auto& entry : sources) {
            const Plugin& plugin = entry.first;
            // The hit whose name is closest to the subject is the one to open.
            const SearchItem* best = &entry.second.front();
            int bestScore = -1;
            for (const auto& candidate : entry.second) {
                int score = 0;
                if (containsIgnoreCase(candidate.name, item_.displayName())) score += 2;
                if (equalsIgnoreCase(trim(candidate.name), item_.displayName())) score += 3;
                if (score > bestScore) {
                    bestScore = score;
                    best = &candidate;
                }
            }

            auto* row = new brls::Box(brls::Axis::ROW);
            row->setWidthPercentage(100);
            row->setAlignItems(brls::AlignItems::CENTER);
            row->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
            row->setPadding(space::md, space::lg, space::md, space::lg);
            row->setMarginBottom(space::xs);
            row->setCornerRadius(shape::cornerLarge);
            row->setBackgroundColor(nvgColor(currentScheme().surfaceContainer));
            row->setFocusable(true);

            auto* left = new brls::Box(brls::Axis::COLUMN);
            auto* name = new brls::Label();
            name->setText(plugin.name);
            name->setFontSize(type::titleMedium);
            name->setTextColor(nvgColor(currentScheme().onSurface));
            left->addView(name);

            auto* matched = new brls::Label();
            matched->setText(utf8Truncate(best->name, 40));
            matched->setFontSize(type::bodySmall);
            matched->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            left->addView(matched);
            row->addView(left);

            auto* count = new brls::Label();
            count->setText(std::to_string(entry.second.size()) + " 个结果");
            count->setFontSize(type::labelMedium);
            count->setTextColor(nvgColor(currentScheme().primary));
            row->addView(count);

            const std::string source = best->src;
            row->registerClickAction([this, plugin, source](brls::View*) {
                loadChapters(plugin, source);
                return true;
            });
            list->addView(row);
        }

        episodesBox->addView(list);

        // Rules that matched nothing or failed, so a missing source can be
        // told apart from a site that simply has no results.
        if (!sourceFailures_.empty()) {
            std::string text = "未返回结果的规则（" + std::to_string(sourceFailures_.size()) + "）：";
            for (size_t i = 0; i < sourceFailures_.size() && i < 4; ++i) {
                if (i > 0) text += "；";
                text += sourceFailures_[i];
            }
            if (sourceFailures_.size() > 4) text += " …";
            auto* note = new brls::Label();
            note->setText(utf8Truncate(text, 160));
            note->setFontSize(type::bodySmall);
            note->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            note->setMarginTop(space::sm);
            note->setWidthPercentage(100);
            episodesBox->addView(note);
        }
    }

    void loadChapters(const Plugin& plugin, const std::string& source) {
        episodesBox->clearViews();
        episodesBox->addView(makeLoading("正在加载剧集…"));

        const BangumiItem item = item_;
        auto aliveFlag = alive;
        ThreadPool::instance().postThen<RuleChapterResult>([plugin, source]() {
                try {
                    RuleEngine engine;
                    return engine.queryChapters(plugin, source);
                } catch (const std::exception& error) {
                    RuleChapterResult failed;
                    failed.error.kind = RuleErrorKind::Network;
                    failed.error.pluginName = plugin.name;
                    failed.error.message = std::string("内部错误: ") + error.what();
                    return failed;
                } catch (...) {
                    RuleChapterResult failed;
                    failed.error.kind = RuleErrorKind::Network;
                    failed.error.pluginName = plugin.name;
                    failed.error.message = "内部未知错误";
                    return failed;
                }
            },
            [this, aliveFlag, plugin, item](RuleChapterResult result) {
                brls::sync([this, aliveFlag, plugin, item, result = std::move(result)]() {
                    if (!aliveFlag->load()) return;
                    renderChapters(plugin, result);
                });
            });
    }

    void renderChapters(const Plugin& plugin, const RuleChapterResult& result) {
        episodesBox->clearViews();
        if (!result.ok() || result.roads.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("没有解析出剧集");
            empty->setMessage(result.error.message.empty() ? "该源可能已失效。" : result.error.message);
            empty->setRetry([this]() { searchSources(); });
            episodesBox->addView(empty);
            return;
        }

        auto* header = new SectionHeader();
        header->setTitle(plugin.name);
        header->setSubtitle("共 " + std::to_string(result.roads.size()) + " 条线路");
        header->setAction("返回", [this]() { renderSources(); });
        episodesBox->addView(header);

        // A road picker, when the source publishes several lines.
        std::vector<std::string> roadNames;
        std::vector<bool> roadSelected;
        for (size_t i = 0; i < result.roads.size(); ++i) {
            roadNames.push_back(result.roads[i].name);
            roadSelected.push_back(i == 0);
        }
        auto* roadRow = new ChipRow();
        roadRow->setChips(roadNames, roadSelected);
        episodesBox->addView(roadRow);

        auto* episodeArea = new brls::Box(brls::Axis::COLUMN);
        episodeArea->setGrow(1.0f);
        episodeArea->setWidthPercentage(100);
        episodesBox->addView(episodeArea);

        // The callback outlives renderChapters, so it owns a copy of the roads
        // instead of referencing the result parameter.
        auto roads = std::make_shared<std::vector<Road>>(result.roads);
        auto renderRoad = [this, plugin, roads, episodeArea](int index) {
            episodeArea->clearViews();
            if (index < 0 || index >= static_cast<int>(roads->size())) return;
            const Road& road = (*roads)[static_cast<size_t>(index)];

            // A malformed rule can publish fewer names than URLs; give the
            // unnamed episodes a numbered label instead of reading past the end.
            std::vector<std::string> allNames = road.identifier;
            allNames.resize(road.data.size());
            for (size_t k = road.identifier.size(); k < allNames.size(); ++k) {
                allNames[k] = "第" + std::to_string(k + 1) + "集";
            }

            // Episodes wrap into rows; the buttons are 150 logical pixels
            // wide, so the count per row follows the current UI scale.
            const float logicalW = static_cast<float>(brls::Application::ORIGINAL_WINDOW_WIDTH);
            int perRow = static_cast<int>((logicalW - 2.0f * layout::sidePadding - 60.0f) / 158.0f);
            if (perRow < 2) perRow = 2;
            if (perRow > 6) perRow = 6;
            auto* column = new brls::Box(brls::Axis::COLUMN);
            column->setWidthPercentage(100);
            brls::Box* row = nullptr;
            for (size_t i = 0; i < road.data.size(); ++i) {
                if (i % static_cast<size_t>(perRow) == 0) {
                    row = new brls::Box(brls::Axis::ROW);
                    row->setWidthPercentage(100);
                    column->addView(row);
                }
                auto* button = new brls::Button();
                button->setStyle(&brls::BUTTONSTYLE_BORDERED);
                button->setText(utf8Truncate(allNames[i], 10));
                button->setMarginRight(space::xs);
                button->setMarginBottom(space::xs);
                button->setWidth(150.0f);

                const std::string url = road.data[i];
                const std::string name = allNames[i];
                const int episodeIndex = static_cast<int>(i);
                const std::vector<std::string> allUrls = road.data;
                const std::string roadName = road.name;
                button->registerClickAction([this, plugin, url, name, episodeIndex, allUrls,
                                             allNames, roadName](brls::View*) {
                    openPlayer(shell_, item_, plugin.name, url, name, episodeIndex, allUrls,
                               allNames, roadName);
                    return true;
                });
                row->addView(button);
            }

            episodeArea->addView(column);
        };

        roadRow->setSelectCallback([roadRow, renderRoad](int index, bool) {
            for (int i = 0; i < static_cast<int>(roadRow->selection().size()); ++i) {
                roadRow->setSelected(i, i == index);
            }
            renderRoad(index);
        });
        renderRoad(0);
    }

private:
    Shell* shell_ = nullptr;
    BangumiItem item_;
    brls::Box* episodesBox = nullptr;
    std::vector<std::pair<Plugin, std::vector<SearchItem>>> sources;
    std::vector<std::string> sourceFailures_;
    int searchGeneration_ = 0;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
};

}  // namespace

void openDetail(Shell* shell, const BangumiItem& item) {
    if (shell == nullptr || item.id <= 0) return;
    auto* overlay = new DetailOverlay(shell, item);
    overlay->setCloseCallback([shell]() { shell->popOverlay(); });
    shell->pushOverlay(overlay);
}

// ------------------------------------------------------------------ player ---

void openPlayer(Shell* shell, const BangumiItem& item, const std::string& pluginName,
                const std::string& episodeUrl, const std::string& episodeName, int episodeIndex,
                const std::vector<std::string>& roadEpisodes,
                const std::vector<std::string>& roadNames, const std::string& roadName) {
    if (shell == nullptr) return;
    openPlayerOverlay(shell, item, pluginName, episodeUrl, episodeName, episodeIndex, roadEpisodes,
                      roadNames, roadName);
}

// ------------------------------------------------------------ rule manager ---

void openRuleManager(Shell* shell) {
    if (shell == nullptr) return;
    openRuleManagerOverlay(shell);
}

void openRuleEditor(Shell* shell, const Plugin* plugin) {
    if (shell == nullptr) return;
    openRuleEditorOverlay(shell, plugin);
}

// ---------------------------------------------------------------- settings ---

void openSettingsPage(Shell* shell, const std::string& id) {
    if (shell == nullptr) return;
    openSettingsOverlay(shell, id);
}

}  // namespace animes5
