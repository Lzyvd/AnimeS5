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

#include "../api/api.hpp"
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
    ~DetailOverlay() override {
        alive->store(false);
        // Invalidate any in-flight source or chapter request.
        ++searchGeneration_;
        ++chapterGeneration_;
    }

    DetailOverlay(Shell* shell, const BangumiItem& item, const DetailResume* resume = nullptr)
        : Overlay(item.displayName()), shell_(shell), item_(item) {
        if (resume != nullptr) {
            resume_ = *resume;
            hasResume_ = true;
        }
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
        info->setShrink(1.0f);
        info->setMarginLeft(space::lg);

        nameLabel_ = new brls::Label();
        nameLabel_->setFontSize(type::headlineMedium);
        nameLabel_->setTextColor(nvgColor(currentScheme().onSurface));
        info->addView(nameLabel_);

        if (!item.name.empty() && item.name != item.displayName()) {
            auto* original = new brls::Label();
            original->setText(item.name);
            original->setFontSize(type::bodyMedium);
            original->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            info->addView(original);
        }

        metaLabel_ = new brls::Label();
        metaLabel_->setFontSize(type::bodyMedium);
        metaLabel_->setTextColor(nvgColor(currentScheme().primary));
        metaLabel_->setMarginTop(space::xs);
        metaLabel_->setWidthPercentage(100);
        info->addView(metaLabel_);

        tagsLabel_ = new brls::Label();
        tagsLabel_->setFontSize(type::bodySmall);
        tagsLabel_->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        tagsLabel_->setMarginTop(space::xs);
        tagsLabel_->setWidthPercentage(100);
        info->addView(tagsLabel_);

        summaryLabel_ = new brls::Label();
        summaryLabel_->setFontSize(type::bodyMedium);
        summaryLabel_->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        summaryLabel_->setMarginTop(space::md);
        summaryLabel_->setWidthPercentage(100);
        info->addView(summaryLabel_);

        // The action row: collect and source selection.
        auto* actions = new brls::Box(brls::Axis::ROW);
        actions->setMarginTop(space::lg);

        collectButton_ = new brls::Button();
        collectButton_->setStyle(&brls::BUTTONSTYLE_PRIMARY);
        collectButton_->setText(collectTypeLabel(CollectStore::instance().typeOf(item.id)) == "未收藏"
                                    ? "加入追番"
                                    : collectTypeLabel(CollectStore::instance().typeOf(item.id)));
        collectButton_->setMarginRight(space::md);
        collectButton_->registerClickAction([this](brls::View*) {
            openCollectPicker();
            return true;
        });
        actions->addView(collectButton_);

        sourceButton_ = new brls::Button();
        sourceButton_->setStyle(&brls::BUTTONSTYLE_BORDERED);
        sourceButton_->setText("选择播放源");
        sourceButton_->registerClickAction([this](brls::View*) {
            searchSources();
            return true;
        });
        actions->addView(sourceButton_);
        info->addView(actions);

        top->addView(info);
        page->addView(top);

        episodesBox = new brls::Box(brls::Axis::COLUMN);
        episodesBox->setWidthPercentage(100);
        page->addView(episodesBox);

        scroller->setContentView(page);
        content->addView(scroller);

        applyItemMeta();
        refreshDetails();
        if (hasResume_ && !resume_.pluginName.empty()) resumePending_ = true;
        searchSources();
        if (hasResume_ && !resume_.sourceUrl.empty()) {
            Plugin plugin;
            if (PluginRepository::instance().find(resume_.pluginName, plugin)) {
                resumePending_ = false;
                loadChapters(plugin, resume_.sourceUrl);
            }
        }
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
                      if (collectButton_ != nullptr) {
                          collectButton_->setText(collectTypeLabel(entry.type));
                      }
                      showToast(shell_, "已设为「" + collectTypeLabel(entry.type) + "」");
                  });
    }

private:
    struct SourceEntry {
        Plugin plugin;
        int state = 0;  ///< 0 pending, 1 available, 2 unavailable
        std::vector<SearchItem> items;
        std::string failure;
        std::string bestSrc;
        std::string bestName;
        brls::Box* row = nullptr;
        brls::Label* status = nullptr;
        brls::Label* detail = nullptr;
        bool actionBound = false;
    };

    Shell* shell_ = nullptr;
    BangumiItem item_;
    brls::Label* nameLabel_ = nullptr;
    brls::Label* metaLabel_ = nullptr;
    brls::Label* tagsLabel_ = nullptr;
    brls::Label* summaryLabel_ = nullptr;
    brls::Button* collectButton_ = nullptr;
    brls::Button* sourceButton_ = nullptr;
    brls::Box* episodesBox = nullptr;
    SectionHeader* sourcesHeader_ = nullptr;
    std::vector<SourceEntry> sourceEntries_;
    size_t sourcesDone_ = 0;
    size_t sourcesOk_ = 0;
    int searchGeneration_ = 0;
    int chapterGeneration_ = 0;
    bool pendingFocusSource_ = false;
    bool detailsLoading_ = false;
    bool detailsFailed_ = false;
    DetailResume resume_;
    bool hasResume_ = false;
    bool resumePending_ = false;
    int resumeRoadIndex_ = -1;
    int resumeEpisodeIndex_ = -1;
    bool autoPlayResume_ = false;
    double resumePlayPosition_ = 0.0;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);

    void applyItemMeta() {
        if (nameLabel_ != nullptr) nameLabel_->setText(item_.displayName());
        if (metaLabel_ != nullptr) {
            std::string metaText;
            if (item_.score > 0.0) metaText += "★ " + formatDouble(item_.score, 1) + "  ";
            if (item_.rank > 0) metaText += "排名 " + std::to_string(item_.rank) + "  ";
            if (!item_.airDate.empty()) metaText += item_.airDate;
            if (item_.episodeCount > 0) {
                if (!metaText.empty()) metaText += "  ";
                metaText += "全 " + std::to_string(item_.episodeCount) + " 话";
            }
            metaLabel_->setText(metaText);
        }
        if (tagsLabel_ != nullptr) tagsLabel_->setText(join(item_.tags, " · "));
        if (summaryLabel_ != nullptr) {
            std::string text = trim(item_.summary);
            // The API appends the Japanese original after `[简介原文]`; the
            // translated synopsis alone is what a detail page needs.
            const size_t original = text.find("[简介原文]");
            if (original != std::string::npos) text = trimRight(text.substr(0, original));
            if (!text.empty()) {
                summaryLabel_->setText(text);
            } else if (detailsLoading_) {
                summaryLabel_->setText("正在加载简介…");
            } else {
                summaryLabel_->setText(detailsFailed_ ? "暂无简介（详情接口不可用）" : "暂无简介");
            }
        }
    }

    /// The list endpoints only carry a compact subject; the synopsis lives on
    /// the detail endpoint. Fetch it as soon as the page opens so the synopsis
    /// fills in even when the item came from the offline snapshot.
    void refreshDetails() {
        const int id = item_.id;
        if (id <= 0) return;
        detailsLoading_ = true;
        detailsFailed_ = false;
        applyItemMeta();
        auto aliveFlag = alive;
        ThreadPool::instance().post([this, aliveFlag, id]() {
            BangumiItem fetched;
            FetchReport report;
            const bool ok = BangumiApi::instance().subject(id, fetched, &report);
            brls::sync([this, aliveFlag, id, ok, fetched = std::move(fetched)]() {
                if (!aliveFlag->load() || id != item_.id) return;
                detailsLoading_ = false;
                detailsFailed_ = !ok || trim(fetched.summary).empty();
                if (ok) {
                    if (!trim(fetched.summary).empty()) item_.summary = fetched.summary;
                    if (!fetched.tags.empty()) item_.tags = fetched.tags;
                    if (!fetched.metaTags.empty()) item_.metaTags = fetched.metaTags;
                    if (fetched.score > 0.0) item_.score = fetched.score;
                    if (fetched.rank > 0) item_.rank = fetched.rank;
                    if (!fetched.airDate.empty()) item_.airDate = fetched.airDate;
                    if (fetched.episodeCount > 0) item_.episodeCount = fetched.episodeCount;
                    // Keep the cover already on screen (and cached); use the
                    // detail cover only when the list entry had none.
                    if (item_.imageUrl.empty()) item_.imageUrl = fetched.imageUrl;
                }
                applyItemMeta();
            });
        });
    }

    void resetSourceRowPointers() {
        sourcesHeader_ = nullptr;
        for (auto& entry : sourceEntries_) {
            entry.row = nullptr;
            entry.status = nullptr;
            entry.detail = nullptr;
            entry.actionBound = false;
        }
    }

    std::string sourceSummaryText() const {
        if (sourceEntries_.empty()) return "";
        std::string text = "共 " + std::to_string(sourceEntries_.size()) + " 个源 · 可用 " +
                           std::to_string(sourcesOk_) + " 个";
        if (sourcesDone_ < sourceEntries_.size()) {
            text += " · 已检测 " + std::to_string(sourcesDone_) + "/" +
                    std::to_string(sourceEntries_.size());
        } else {
            text += " · 检测完成";
        }
        return text;
    }

    void updateSourceSummary() {
        if (sourcesHeader_ != nullptr) sourcesHeader_->setSubtitle(sourceSummaryText());
    }

    brls::Box* makeSourceRow(size_t index) {
        SourceEntry& entry = sourceEntries_[index];
        const Md3Scheme scheme = currentScheme();
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setWidthPercentage(100);
        row->setAlignItems(brls::AlignItems::CENTER);
        row->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        row->setPadding(space::md, space::lg, space::md, space::lg);
        row->setMarginBottom(space::xs);
        row->setCornerRadius(shape::cornerLarge);
        row->setBackgroundColor(nvgColor(scheme.surfaceContainerLow));

        auto* left = new brls::Box(brls::Axis::COLUMN);
        left->setGrow(1.0f);
        left->setShrink(1.0f);
        left->setMarginRight(space::sm);
        auto* name = new brls::Label();
        name->setText(entry.plugin.name);
        name->setFontSize(type::titleMedium);
        name->setTextColor(nvgColor(scheme.onSurface));
        name->setSingleLine(true);
        left->addView(name);

        entry.detail = new brls::Label();
        entry.detail->setFontSize(type::bodySmall);
        entry.detail->setTextColor(nvgColor(scheme.onSurfaceVariant));
        entry.detail->setSingleLine(true);
        left->addView(entry.detail);
        row->addView(left);

        entry.status = new brls::Label();
        entry.status->setFontSize(type::labelLarge);
        entry.status->setSingleLine(true);
        entry.status->setShrink(0.0f);
        entry.status->setMarginLeft(space::sm);
        row->addView(entry.status);

        entry.row = row;
        entry.actionBound = false;
        applySourceRowState(index);
        return row;
    }

    void applySourceRowState(size_t index) {
        SourceEntry& entry = sourceEntries_[index];
        if (entry.row == nullptr || entry.status == nullptr || entry.detail == nullptr) return;
        const Md3Scheme scheme = currentScheme();
        if (entry.state == 0) {
            entry.status->setText("检测中…");
            entry.status->setTextColor(nvgColor(scheme.onSurfaceVariant));
            entry.detail->setText("正在检测播放源…");
            entry.detail->setTextColor(nvgColor(scheme.onSurfaceVariant));
            entry.row->setBackgroundColor(nvgColor(scheme.surfaceContainerLow));
            entry.row->setFocusable(false);
            return;
        }
        if (entry.state == 1) {
            entry.status->setText("可用 · " + std::to_string(entry.items.size()) + " 个结果");
            entry.status->setTextColor(nvgColor(scheme.primary));
            entry.detail->setText(entry.bestName.empty() ? "已匹配到番剧"
                                                         : "匹配：" + entry.bestName);
            entry.detail->setTextColor(nvgColor(scheme.onSurfaceVariant));
            entry.row->setBackgroundColor(nvgColor(scheme.surfaceContainer));
            entry.row->setFocusable(true);
            if (!entry.actionBound) {
                entry.actionBound = true;
                const Plugin plugin = entry.plugin;
                const std::string source = entry.bestSrc;
                entry.row->registerClickAction([this, plugin, source](brls::View*) {
                    loadChapters(plugin, source);
                    return true;
                });
            }
            return;
        }
        entry.status->setText("不可用");
        entry.status->setTextColor(nvgColor(scheme.error));
        entry.detail->setText(entry.failure.empty() ? "没有返回可用结果"
                                                    : utf8Truncate(entry.failure, 60));
        entry.detail->setTextColor(nvgColor(scheme.onSurfaceVariant));
        entry.row->setBackgroundColor(nvgColor(scheme.surfaceContainerLowest));
        entry.row->setFocusable(false);
    }

    void renderSources() {
        episodesBox->clearViews();
        resetSourceRowPointers();

        if (sourceEntries_.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("没有可用的规则");
            empty->setMessage("请在「我的 → 规则管理」中导入或启用规则。");
            empty->setRetry([this]() { searchSources(); });
            episodesBox->addView(empty);
            return;
        }

        sourcesHeader_ = new SectionHeader();
        sourcesHeader_->setTitle("播放源");
        sourcesHeader_->setSubtitle(sourceSummaryText());
        episodesBox->addView(sourcesHeader_);

        auto* list = new brls::Box(brls::Axis::COLUMN);
        list->setWidthPercentage(100);
        for (size_t i = 0; i < sourceEntries_.size(); ++i) {
            list->addView(makeSourceRow(i));
        }
        episodesBox->addView(list);

        // Returning from a chapter list rebuilds the rows: put the focus back
        // on the first usable source instead of losing it with the old tree.
        // On the initial open the focus stays on the top action so the page
        // does not scroll away from the cover and synopsis by itself.
        if (pendingFocusSource_) {
            for (auto& entry : sourceEntries_) {
                if (entry.state == 1 && entry.row != nullptr) {
                    brls::Application::giveFocus(entry.row);
                    pendingFocusSource_ = false;
                    break;
                }
            }
        }
    }

    void searchSources() {
        markStage("animes5: source-search");
        const int generation = ++searchGeneration_;
        ++chapterGeneration_;
        sourceEntries_.clear();
        sourcesDone_ = 0;
        sourcesOk_ = 0;
        pendingFocusSource_ = false;

        const std::vector<Plugin> plugins = PluginRepository::instance().enabled();
        sourceEntries_.reserve(plugins.size());
        for (const Plugin& plugin : plugins) {
            SourceEntry entry;
            entry.plugin = plugin;
            sourceEntries_.push_back(std::move(entry));
        }
        renderSources();

        const BangumiItem item = item_;
        auto aliveFlag = alive;
        for (size_t i = 0; i < sourceEntries_.size(); ++i) {
            const Plugin plugin = sourceEntries_[i].plugin;
            ThreadPool::instance().post([this, aliveFlag, generation, i, plugin, item]() {
                RuleSearchResult result;
                try {
                    RuleEngine engine;
                    result = engine.search(plugin, item.displayName());
                } catch (const std::exception& error) {
                    result = RuleSearchResult{};
                    result.error.kind = RuleErrorKind::SearchError;
                    result.error.pluginName = plugin.name;
                    result.error.message = std::string("内部错误: ") + error.what();
                } catch (...) {
                    result = RuleSearchResult{};
                    result.error.kind = RuleErrorKind::SearchError;
                    result.error.pluginName = plugin.name;
                    result.error.message = "内部未知错误";
                }
                const bool ok = !result.items.empty();
                std::string failure;
                if (!ok) {
                    failure = result.error.message.empty()
                                  ? (plugin.name + " 没有返回搜索结果")
                                  : result.error.message;
                }
                brls::sync([this, aliveFlag, generation, i, ok, plugin, item,
                            items = std::move(result.items), failure]() {
                    if (!aliveFlag->load() || generation != searchGeneration_) return;
                    if (i >= sourceEntries_.size()) return;
                    SourceEntry& entry = sourceEntries_[i];
                    if (entry.state != 0) return;  // a duplicate completion cannot happen
                    entry.state = ok ? 1 : 2;
                    entry.failure = failure;
                    if (ok) {
                        entry.items = std::move(items);
                        const SearchItem* best = &entry.items.front();
                        int bestScore = -1;
                        for (const auto& candidate : entry.items) {
                            int score = 0;
                            if (containsIgnoreCase(candidate.name, item.displayName())) score += 2;
                            if (equalsIgnoreCase(trim(candidate.name), item.displayName())) score += 3;
                            if (score > bestScore) {
                                bestScore = score;
                                best = &candidate;
                            }
                        }
                        entry.bestSrc = best->src;
                        entry.bestName = best->name;
                    }
                    ++sourcesDone_;
                    if (ok) ++sourcesOk_;
                    applySourceRowState(i);
                    updateSourceSummary();

                    Logger::instance().info(
                        "rules", "source " + plugin.name + (ok ? " available" : " unavailable") +
                                     (ok ? " (" + std::to_string(entry.items.size()) + ")" : ": " + failure));

                    // Restoring a history entry without a stored source URL:
                    // load the recorded rule's source as soon as it is ready.
                    if (resumePending_ && ok && entry.plugin.name == resume_.pluginName &&
                        !entry.bestSrc.empty()) {
                        resumePending_ = false;
                        const Plugin matched = entry.plugin;
                        const std::string matchedSource = entry.bestSrc;
                        loadChapters(matched, matchedSource);
                    }
                });
            });
        }
    }

    void loadChapters(const Plugin& plugin, const std::string& source) {
        markStage("animes5: chapters-load");
        const int generation = ++chapterGeneration_;
        // The clicked source row is about to be destroyed; park the focus on a
        // control that stays in the tree until the episode list is ready.
        if (collectButton_ != nullptr) brls::Application::giveFocus(collectButton_);
        episodesBox->clearViews();
        resetSourceRowPointers();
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
            [this, aliveFlag, generation, plugin, item, source](RuleChapterResult result) {
                brls::sync([this, aliveFlag, generation, plugin, item, source,
                            result = std::move(result)]() {
                    if (!aliveFlag->load() || generation != chapterGeneration_) return;
                    renderChapters(plugin, source, item, result);
                });
            });
    }

    void renderChapters(const Plugin& plugin, const std::string& source, const BangumiItem& item,
                        const RuleChapterResult& result) {
        episodesBox->clearViews();
        resetSourceRowPointers();
        if (!result.ok() || result.roads.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("没有解析出剧集");
            empty->setMessage(result.error.message.empty() ? "该源可能已失效。" : result.error.message);
            empty->setRetry([this, plugin, source]() { loadChapters(plugin, source); });
            episodesBox->addView(empty);
            return;
        }

        auto* header = new SectionHeader();
        header->setTitle(plugin.name);
        header->setSubtitle("共 " + std::to_string(result.roads.size()) + " 条线路");
        header->setAction("返回", [this]() {
            pendingFocusSource_ = true;
            renderSources();
        });
        episodesBox->addView(header);

        // Restoring from watch history: pick the same line and episode.
        int initialRoad = 0;
        int resumeEpisode = -1;
        const bool restoreResume =
            hasResume_ && (resume_.pluginName.empty() || plugin.name == resume_.pluginName);
        if (restoreResume) {
            if (!resume_.roadName.empty()) {
                for (size_t i = 0; i < result.roads.size(); ++i) {
                    if (result.roads[i].name == resume_.roadName) {
                        initialRoad = static_cast<int>(i);
                        break;
                    }
                }
            }
            const Road& road = result.roads[static_cast<size_t>(initialRoad)];
            if (!resume_.episodeUrl.empty()) {
                for (size_t i = 0; i < road.data.size(); ++i) {
                    if (road.data[i] == resume_.episodeUrl) {
                        resumeEpisode = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (resumeEpisode < 0 && resume_.episodeIndex >= 0 &&
                resume_.episodeIndex < static_cast<int>(road.data.size())) {
                resumeEpisode = resume_.episodeIndex;
            }
            resumeRoadIndex_ = initialRoad;
            resumeEpisodeIndex_ = resumeEpisode;
            autoPlayResume_ = true;
            resumePlayPosition_ = resume_.position;
            hasResume_ = false;
            if (shell_ != nullptr) {
                showToast(shell_, "已恢复上次的源与选集");
            }
        }

        // A road picker, when the source publishes several lines.
        std::vector<std::string> roadNames;
        std::vector<bool> roadSelected;
        for (size_t i = 0; i < result.roads.size(); ++i) {
            roadNames.push_back(result.roads[i].name);
            roadSelected.push_back(static_cast<int>(i) == initialRoad);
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
        auto renderRoad = [this, plugin, roads, episodeArea, item, source](int index) {
            episodeArea->clearViews();
            if (index < 0 || index >= static_cast<int>(roads->size())) return;
            const Road& road = (*roads)[static_cast<size_t>(index)];
            int focusIndex = -1;
            if (index == resumeRoadIndex_) {
                focusIndex = resumeEpisodeIndex_;
                resumeRoadIndex_ = -1;
                resumeEpisodeIndex_ = -1;
            }

            // A malformed rule can publish fewer names than URLs; give the
            // unnamed episodes a numbered label instead of reading past the end.
            std::vector<std::string> allNames = road.identifier;
            allNames.resize(road.data.size());
            for (size_t k = road.identifier.size(); k < allNames.size(); ++k) {
                allNames[k] = "第" + std::to_string(k + 1) + "集";
            }
            // Make sure a gap in the rule's labels never yields an empty button.
            for (size_t k = 0; k < allNames.size(); ++k) {
                if (trim(allNames[k]).empty()) allNames[k] = "第" + std::to_string(k + 1) + "集";
            }

            // Episodes wrap into rows; the buttons are 150 logical pixels
            // wide, so the count per row follows the current UI scale.
            const float logicalW = static_cast<float>(brls::Application::ORIGINAL_WINDOW_WIDTH);
            int perRow = static_cast<int>((logicalW - 2.0f * layout::sidePadding - 60.0f) / 158.0f);
            if (perRow < 2) perRow = 2;
            if (perRow > 6) perRow = 6;
            auto* column = new GridBox();
            column->setWidthPercentage(100);
            brls::Box* row = nullptr;
            brls::Button* firstEpisodeButton = nullptr;
            brls::Button* resumeButton = nullptr;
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
                if (firstEpisodeButton == nullptr) firstEpisodeButton = button;
                if (static_cast<int>(i) == focusIndex) resumeButton = button;

                const std::string url = road.data[i];
                const std::string name = allNames[i];
                const int episodeIndex = static_cast<int>(i);
                const std::vector<std::string> allUrls = road.data;
                const std::string roadName = road.name;
                button->registerClickAction([this, plugin, url, name, episodeIndex, allUrls,
                                             allNames, roadName, item, source](brls::View*) {
                    openPlayer(shell_, item, plugin.name, url, name, episodeIndex, allUrls,
                               allNames, roadName, source);
                    return true;
                });
                row->addView(button);
            }

            episodeArea->addView(column);
            // The list was rebuilt under the old focus; land on episode one so
            // the remote always has a visible target again.
            brls::Button* targetButton =
                resumeButton != nullptr ? resumeButton : firstEpisodeButton;
            if (targetButton != nullptr) {
                brls::Application::giveFocus(targetButton);
            }
            // Opening a history entry goes straight to the recorded episode;
            // the player then seeks to the saved position once it is loaded.
            if (autoPlayResume_ && shell_ != nullptr && !road.data.empty()) {
                autoPlayResume_ = false;
                const int playIndex =
                    focusIndex >= 0 && focusIndex < static_cast<int>(road.data.size())
                        ? focusIndex
                        : 0;
                const std::string playName =
                    playIndex < static_cast<int>(allNames.size()) ? allNames[playIndex]
                                                                  : "第" + std::to_string(playIndex + 1) + "集";
                openPlayer(shell_, item, plugin.name, road.data[static_cast<size_t>(playIndex)],
                           playName, playIndex, road.data, allNames, road.name, source,
                           resumePlayPosition_);
            }
        };

        roadRow->setSelectCallback([roadRow, renderRoad](int index, bool) {
            for (int i = 0; i < static_cast<int>(roadRow->selection().size()); ++i) {
                roadRow->setSelected(i, i == index);
            }
            renderRoad(index);
        });
        renderRoad(initialRoad);
    }
};

}  // namespace

void openDetail(Shell* shell, const BangumiItem& item, const DetailResume* resume) {
    if (shell == nullptr || item.id <= 0) return;
    auto* overlay = new DetailOverlay(shell, item, resume);
    overlay->setCloseCallback([shell]() { shell->popOverlay(); });
    shell->pushOverlay(overlay);
}

// ------------------------------------------------------------------ player ---

void openPlayer(Shell* shell, const BangumiItem& item, const std::string& pluginName,
                const std::string& episodeUrl, const std::string& episodeName, int episodeIndex,
                const std::vector<std::string>& roadEpisodes,
                const std::vector<std::string>& roadNames, const std::string& roadName,
                const std::string& sourceUrl, double initialPosition) {
    if (shell == nullptr) return;
    openPlayerOverlay(shell, item, pluginName, episodeUrl, episodeName, episodeIndex, roadEpisodes,
                      roadNames, roadName, sourceUrl, initialPosition);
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
