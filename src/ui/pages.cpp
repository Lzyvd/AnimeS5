// AnimeS5 - the five primary pages.
#include "pages.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>

#include <borealis.hpp>
#include <borealis/core/thread.hpp>
#include <borealis/core/input.hpp>
#include <borealis/views/button.hpp>
#include <borealis/views/dialog.hpp>
#include <borealis/views/edit_text_dialog.hpp>
#include <borealis/views/progress_spinner.hpp>

#include "../core/collect.hpp"
#include "../core/image_cache.hpp"
#include "../core/logger.hpp"
#include "../core/offline.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"
#include "../rule/rule_engine.hpp"
#include "overlay_base.hpp"
#include "overlays.hpp"

namespace animes5 {
namespace {

NVGcolor nvg(const Color& color) { return nvgRGBAf(color.r, color.g, color.b, color.a); }

/// A grid that lays cards out in rows, which is what a console page needs.
class CardGrid : public GridBox {
public:
    CardGrid() : GridBox() {
        this->setWidthPercentage(100);
    }

    void clear() {
        for (auto* row : rows) {
            // Deferred: removeView queues the row through the frame's deletion
            // pool, which is safe even if a card inside was focused.
            this->removeView(row);
        }
        rows.clear();
        current = nullptr;
    }

    void beginRow() {
        current = new brls::Box(brls::Axis::ROW);
        current->setWidthPercentage(100);
        current->setAlignItems(brls::AlignItems::FLEX_START);
        rows.push_back(current);
        this->addView(current);
    }

    void add(brls::View* card) {
        if (current == nullptr) beginRow();
        current->addView(card);
    }

    void endRow() { current = nullptr; }

private:
    std::vector<brls::Box*> rows;
    brls::Box* current = nullptr;
};

/// Wraps content in a scrolling frame, which is what the pages need.
brls::ScrollingFrame* makeScroller(brls::View* content) {
    auto* scroller = new brls::ScrollingFrame();
    scroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    scroller->setGrow(1.0f);
    scroller->setWidthPercentage(100);
    scroller->setContentView(content);
    return scroller;
}

/// Builds the list of items in the style chosen in the settings:
///   card    - cover grid that fills the full width (columns computed from
///             the logical canvas so there is no blank strip on the right);
///   double  - two dense detail rows per line separated by a vertical rule;
///   triple  - three dense rows per line with two vertical rules;
///   detail  - one full-width horizontal row per item.
brls::View* buildItemsView(const std::vector<BangumiItem>& items,
                           const std::function<void(const BangumiItem&)>& onOpen) {
    const std::string style = Settings::instance().getString(settings::kCardStyle, "card");
    const Md3Scheme scheme = currentScheme();
    const float logicalW = static_cast<float>(brls::Application::ORIGINAL_WINDOW_WIDTH);
    const float contentW = logicalW - 2.0f * layout::sidePadding;

    if (style == "detail") {
        auto* list = new brls::Box(brls::Axis::COLUMN);
        list->setWidthPercentage(100);
        for (const auto& item : items) {
            auto* row = new BangumiDetailRow(false);
            row->setMarginBottom(space::xs);
            row->setItem(item);
            const BangumiItem copy = item;
            row->registerClickAction([onOpen, copy](brls::View*) {
                onOpen(copy);
                return true;
            });
            list->addView(row);
        }
        return list;
    }

    if (style == "double" || style == "triple") {
        const int perRow = style == "double" ? 2 : 3;
        const float dividerW = 2.0f;
        const float dividerGap = 8.0f;  // each side
        const float totalDivider = static_cast<float>(perRow - 1) * (dividerW + 2.0f * dividerGap);
        const float cellW = (contentW - totalDivider) / static_cast<float>(perRow);
        auto* list = new GridBox();
        list->setWidthPercentage(100);
        for (size_t start = 0; start < items.size(); start += static_cast<size_t>(perRow)) {
            auto* row = new brls::Box(brls::Axis::ROW);
            row->setWidthPercentage(100);
            row->setAlignItems(brls::AlignItems::STRETCH);
            row->setMarginBottom(space::xs);
            for (int col = 0; col < perRow; ++col) {
                if (col > 0) {
                    auto* divider = new brls::Rectangle();
                    divider->setWidth(dividerW);
                    divider->setMarginLeft(dividerGap);
                    divider->setMarginRight(dividerGap);
                    divider->setColor(nvgColor(scheme.outlineVariant.withAlpha(0.6f)));
                    row->addView(divider);
                }
                const size_t index = start + static_cast<size_t>(col);
                if (index >= items.size()) {
                    auto* filler = new brls::Box();
                    filler->setWidth(cellW);
                    row->addView(filler);
                    continue;
                }
                auto* cell = new brls::Box(brls::Axis::COLUMN);
                cell->setWidth(cellW);
                auto* itemRow = new BangumiDetailRow(true);
                itemRow->setWidthPercentage(100);
                itemRow->setItem(items[index]);
                const BangumiItem copy = items[index];
                itemRow->registerClickAction([onOpen, copy](brls::View*) {
                    onOpen(copy);
                    return true;
                });
                cell->addView(itemRow);
                row->addView(cell);
            }
            list->addView(row);
        }
        return list;
    }

    // The cover grid: choose the column count that fills the content width,
    // then size the cards so their row spans edge to edge.
    const float gap = layout::cardGap;
    int cols = static_cast<int>(
        std::lround((contentW + gap) / (layout::cardWidth + gap)));
    if (cols < 2) cols = 2;
    if (cols > 9) cols = 9;
    const float cardW = (contentW - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    const float cardH = cardW * layout::cardHeight / layout::cardWidth;
    auto* grid = new CardGrid();
    grid->clear();
    for (size_t i = 0; i < items.size(); ++i) {
        if (i % static_cast<size_t>(cols) == 0) grid->beginRow();
        auto* card = new AsyncBangumiCard();
        card->setCardMetrics(cardW, cardH);
        const bool lastInRow =
            ((i + 1) % static_cast<size_t>(cols) == 0) || (i + 1 == items.size());
        card->setMarginRight(lastInRow ? 0.0f : gap);
        card->setItemWithCover(items[i]);
        const BangumiItem copy = items[i];
        card->registerClickAction([onOpen, copy](brls::View*) {
            onOpen(copy);
            return true;
        });
        grid->add(card);
    }
    grid->endRow();
    return grid;
}

/// The loading placeholder a page shows while its data is on the way.
brls::View* makeLoading() {
    auto* box = new brls::Box(brls::Axis::COLUMN);
    box->setWidthPercentage(100);
    box->setGrow(1.0f);
    box->setAlignItems(brls::AlignItems::CENTER);
    box->setJustifyContent(brls::JustifyContent::CENTER);
    auto* spinner = new brls::ProgressSpinner();
    spinner->setWidth(48.0f);
    spinner->setHeight(48.0f);
    box->addView(spinner);
    auto* label = new brls::Label();
    label->setText("加载中…（超时会显示错误代码）");
    label->setFontSize(type::bodyMedium);
    label->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
    label->setMarginTop(space::md);
    box->addView(label);
    return box;
}

/// A focusable banner that summarises a failed load; activating it opens the
/// network diagnostics page with the complete per-source error-code list.
brls::View* makeErrorBanner(Shell* shell, const std::string& summary,
                            const std::string& details) {
    const Md3Scheme scheme = currentScheme();
    auto* banner = new brls::Box(brls::Axis::COLUMN);
    banner->setWidthPercentage(100);
    banner->setPadding(space::sm, space::lg, space::sm, space::lg);
    banner->setMarginBottom(space::xs);
    banner->setCornerRadius(shape::cornerLarge);
    banner->setBackgroundColor(nvgColor(scheme.errorContainer));
    banner->setFocusable(true);

    auto* title = new brls::Label();
    title->setText("网络加载失败 · 按 × 键查看完整错误代码与联网测试");
    title->setFontSize(type::titleSmall);
    title->setTextColor(nvgColor(scheme.onErrorContainer));
    banner->addView(title);

    auto* line = new brls::Label();
    line->setText(utf8Truncate(summary, 120));
    line->setFontSize(type::bodySmall);
    line->setTextColor(nvgColor(scheme.onErrorContainer));
    line->setMarginTop(space::xxs);
    line->setWidthPercentage(100);
    banner->addView(line);

    banner->registerClickAction([shell, details](brls::View*) {
        openNetworkTestOverlay(shell, details);
        return true;
    });
    return banner;
}

// ------------------------------------------------------------ recommend ---

/// 推荐：与 Kazumi 相同的「热门番组」——镜像的缓存热门榜，失败时依次
/// 回退官方接口与内置离线快照，并在页面上给出每个数据源的错误代码。
class RecommendPage : public ShellPage {
public:
    ~RecommendPage() override { alive->store(false); }
    explicit RecommendPage(Shell* shell) : shell_(shell) {}

    void onShow() override {
        if (built) {
            return;
        }
        built = true;

        header = new SectionHeader();
        header->setTitle("热门番组");
        header->setSubtitle("与 Kazumi 相同的 Bangumi 热门榜单");
        this->addView(header);

        tagLabels = {"全部", "奇幻", "战斗", "恋爱", "校园", "日常", "原创", "科幻",
                     "百合", "悬疑", "穿越", "喜剧"};
        std::vector<bool> tagSelected(tagLabels.size(), false);
        tagSelected[0] = true;
        tagRow = new ChipRow();
        tagRow->setChips(tagLabels, tagSelected);
        tagRow->setSelectCallback([this](int index, bool) {
            for (int i = 0; i < static_cast<int>(tagLabels.size()); ++i) {
                tagRow->setSelected(i, i == index);
            }
            currentTag = index <= 0 ? "" : tagLabels[static_cast<size_t>(index)];
            items.clear();
            offset = 0;
            load();
        });
        this->addView(tagRow);

        notice = new brls::Label();
        notice->setFontSize(type::bodySmall);
        notice->setTextColor(nvgColor(currentScheme().error));
        notice->setMarginBottom(space::xs);
        notice->setVisibility(brls::Visibility::GONE);
        this->addView(notice);

        body = new brls::Box(brls::Axis::COLUMN);
        body->setGrow(1.0f);
        body->setWidthPercentage(100);
        this->addView(body);

        load();
    }

    bool onPageButton(int button) override {
        if (button == brls::BUTTON_Y) {
            if (loading) return true;
            items.clear();
            offset = 0;
            load(true);
            return true;
        }
        return false;
    }

    std::vector<ButtonHint> hints() const override {
        return {{brls::BUTTON_A, "打开"}, {brls::BUTTON_Y, "刷新"}, {brls::BUTTON_LB, "上一页"},
                {brls::BUTTON_RB, "下一页"}};
    }

    std::string title() const override { return "推荐"; }

private:
    Shell* shell_ = nullptr;
    SectionHeader* header = nullptr;
    ChipRow* tagRow = nullptr;
    brls::Label* notice = nullptr;
    brls::Box* body = nullptr;
    std::vector<std::string> tagLabels;
    std::string currentTag;
    std::vector<BangumiItem> items;
    FetchReport report;
    int offset = 0;
    int generation = 0;
    bool provisional = false;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    bool loading = false;

    void load(bool force = false) {
        loading = true;
        const int gen = ++generation;
        const int currentOffset = offset;
        const std::string tag = currentTag;
        provisional = false;

        // Show the bundled snapshot at once on the first page, then let the
        // network refresh replace it when an answer arrives. A console network
        // that black-holes a host can take seconds, and the page should never
        // sit on a spinner meanwhile.
        bool showingSnapshot = false;
        if (currentOffset == 0 && OfflineData::available()) {
            std::vector<BangumiItem> local = OfflineData::popular(tag, 24, 0);
            if (!local.empty()) {
                items = std::move(local);
                report = FetchReport{};
                report.offline = true;
                report.source = "离线数据 " + OfflineData::generatedAt();
                provisional = true;
                showingSnapshot = true;
                render();
            }
        }
        if (!showingSnapshot) {
            body->clearViews();
            body->addView(makeLoading());
            notice->setVisibility(brls::Visibility::GONE);
        }

        auto aliveFlag = alive;
        ThreadPool::instance().postThen<PopularResult>(
            [tag, currentOffset, force]() {
                try {
                    return BangumiApi::instance().popular(tag, 24, currentOffset, force);
                } catch (const std::exception& error) {
                    PopularResult failed;
                    failed.report.addFailure("首页加载", std::string("内部错误：") + error.what());
                    return failed;
                } catch (...) {
                    PopularResult failed;
                    failed.report.addFailure("首页加载", "错误代码 -3（内部未知错误）");
                    return failed;
                }
            },
            [this, aliveFlag, currentOffset, gen](PopularResult result) {
                brls::sync([this, aliveFlag, currentOffset, gen, result = std::move(result)]() {
                    if (!aliveFlag->load()) return;
                    // A newer tag or refresh makes this answer stale.
                    if (gen != generation) return;
                    loading = false;
                    provisional = false;
                    report = result.report;
                    if (currentOffset == 0) items.clear();
                    // The mirror can repeat an entry across pages; keep the list unique.
                    for (const auto& item : result.items) {
                        const bool known = std::any_of(items.begin(), items.end(),
                                                       [&item](const BangumiItem& existing) {
                                                           return existing.id == item.id;
                                                       });
                        if (!known) items.push_back(item);
                    }
                    if (!items.empty()) offset = static_cast<int>(items.size());
                    render();
                });
            });

        // A hard watchdog: even if a worker never calls back, the spinner
        // (or the refresh notice) turns into a timeout error with a code.
        auto aliveGuard = alive;
        brls::delay(15000, [this, aliveGuard, gen, currentOffset]() {
            if (!aliveGuard->load() || gen != generation || !loading) return;
            loading = false;
            provisional = false;
            report = FetchReport{};
            report.addFailure("首页加载", "错误代码 28（请求超时：15 秒内没有完成）");
            Logger::instance().warn("bangumi", "popular watchdog timeout");
            render();
        });
    }

    void render() {
        body->clearViews();
        if (provisional) {
            const std::string text = "已显示内置离线榜单（" + OfflineData::generatedAt() + "），正在联网刷新…";
            notice->setText(text);
            notice->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            notice->setVisibility(brls::Visibility::VISIBLE);
        } else if (report.hasFailures()) {
            notice->setVisibility(brls::Visibility::GONE);
            const std::string summary =
                report.offline
                    ? ("当前显示内置离线榜单（" + OfflineData::generatedAt() +
                       "）。网络加载失败：" + report.failureText())
                    : ("部分数据源失败：" + report.failureText());
            body->addView(makeErrorBanner(shell_, summary, report.failureText()));
        } else {
            notice->setVisibility(brls::Visibility::GONE);
        }

        if (items.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("无法加载首页");
            const std::string detail =
                report.hasFailures() ? report.failureText() : "没有获取到番剧数据";
            empty->setMessage("网络加载失败：" + utf8Truncate(detail, 180));
            empty->setRetry([this]() {
                items.clear();
                offset = 0;
                load(true);
            });
            body->addView(empty);
            return;
        }

        body->addView(makeScroller(buildItemsView(
            items, [this](const BangumiItem& item) { openDetail(shell_, item); })));
    }
};

// --------------------------------------------------------------- search ---

/// 搜索：关键词 + 筛选面板。
class SearchPage : public ShellPage {
public:
    ~SearchPage() override { alive->store(false); }
    explicit SearchPage(Shell* shell) : shell_(shell) {}

    void onShow() override {
        if (built) return;
        built = true;

        auto* bar = new brls::Box(brls::Axis::ROW);
        bar->setWidthPercentage(100);
        bar->setAlignItems(brls::AlignItems::CENTER);
        bar->setMarginBottom(space::md);

        auto* searchBox = new brls::Box(brls::Axis::ROW);
        searchBox->setGrow(1.0f);
        searchBox->setPadding(space::sm, space::md, space::sm, space::md);
        searchBox->setCornerRadius(shape::cornerFull);
        searchBox->setBackgroundColor(nvgColor(currentScheme().surfaceContainerHigh));
        searchBox->setAlignItems(brls::AlignItems::CENTER);
        searchBox->setFocusable(true);

        keywordLabel = new brls::Label();
        keywordLabel->setText("输入关键词搜索");
        keywordLabel->setFontSize(type::bodyLarge);
        keywordLabel->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        keywordLabel->setGrow(1.0f);
        searchBox->addView(keywordLabel);

        searchBox->registerClickAction([this](brls::View*) {
            openKeywordDialog();
            return true;
        });
        bar->addView(searchBox);

        auto* filterPill = new brls::Box(brls::Axis::ROW);
        filterPill->setPadding(space::sm, space::lg, space::sm, space::lg);
        filterPill->setCornerRadius(shape::cornerFull);
        filterPill->setBackgroundColor(nvgColor(currentScheme().primaryContainer));
        filterPill->setMarginLeft(space::md);
        filterPill->setAlignItems(brls::AlignItems::CENTER);
        filterPill->setFocusable(true);

        filterLabel = new brls::Label();
        filterLabel->setText("筛选");
        filterLabel->setFontSize(type::labelLarge);
        filterLabel->setTextColor(nvgColor(currentScheme().onPrimaryContainer));
        filterPill->addView(filterLabel);

        filterPill->registerClickAction([this](brls::View*) {
            openFilterDialog();
            return true;
        });
        bar->addView(filterPill);
        this->addView(bar);

        // The filter summary, so the active filters are always visible.
        summaryLabel = new brls::Label();
        summaryLabel->setFontSize(type::bodySmall);
        summaryLabel->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        summaryLabel->setMarginBottom(space::sm);
        summaryLabel->setVisibility(brls::Visibility::GONE);
        this->addView(summaryLabel);

        notice = new brls::Label();
        notice->setFontSize(type::bodySmall);
        notice->setTextColor(nvgColor(currentScheme().error));
        notice->setMarginBottom(space::xs);
        notice->setVisibility(brls::Visibility::GONE);
        this->addView(notice);

        body = new brls::Box(brls::Axis::COLUMN);
        body->setGrow(1.0f);
        body->setWidthPercentage(100);
        this->addView(body);

        showInitial();
    }

    bool onPageButton(int button) override {
        if (button == brls::BUTTON_Y) {
            openFilterDialog();
            return true;
        }
        if (button == brls::BUTTON_X) {
            filter = SearchFilter();
            keywordLabel->setText("输入关键词搜索");
            keywordLabel->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            summaryLabel->setVisibility(brls::Visibility::GONE);
            items.clear();
            loading = false;
            ++searchGeneration;
            showInitial();
            return true;
        }
        return false;
    }

    std::vector<ButtonHint> hints() const override {
        return {{brls::BUTTON_A, "输入关键词"}, {brls::BUTTON_Y, "筛选"},
                {brls::BUTTON_X, "清空"}};
    }

    std::string title() const override { return "搜索"; }

private:
    Shell* shell_ = nullptr;
    brls::Label* keywordLabel = nullptr;
    brls::Label* filterLabel = nullptr;
    brls::Label* summaryLabel = nullptr;
    brls::Label* notice = nullptr;
    brls::Box* body = nullptr;
    FetchReport lastReport;
    SearchFilter filter;
    std::vector<BangumiItem> items;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    bool loading = false;
    unsigned long long searchGeneration = 0;

    void showInitial() {
        body->clearViews();
        auto* empty = new EmptyState();
        empty->setTitle("搜索番剧");
        empty->setMessage("按 × 键输入关键词，按 △ 键打开筛选。");
        body->addView(empty);
    }

    void openKeywordDialog() {
        promptText("搜索", filter.keyword, [this](const std::string& text) {
            filter.keyword = trim(text);
            keywordLabel->setText(filter.keyword.empty() ? "输入关键词搜索" : filter.keyword);
            keywordLabel->setTextColor(
                nvg(filter.keyword.empty() ? currentScheme().onSurfaceVariant
                                           : currentScheme().onSurface));
            runSearch();
        }, "番剧名称");
    }

    void openFilterDialog() {
        // The filter sheet is a full overlay, because a console has no room
        // for a side panel next to the results.
        openSearchFilter(shell_, filter, [this](const SearchFilter& updated) {
            filter = updated;
            summaryLabel->setText(filter.summary());
            summaryLabel->setVisibility(filter.hasAdvancedFilters() ? brls::Visibility::VISIBLE
                                                                  : brls::Visibility::GONE);
            if (!filter.keyword.empty() || filter.hasAdvancedFilters()) runSearch();
        });
    }

    void runSearch() {
        loading = true;
        body->clearViews();
        body->addView(makeLoading());
        notice->setVisibility(brls::Visibility::GONE);

        const SearchFilter current = filter;
        const unsigned long long generation = ++searchGeneration;
        auto aliveFlag = alive;
        ThreadPool::instance()
            .postThen<std::pair<BangumiSearchPage, FetchReport>>(
                [current]() {
                    FetchReport report;
                    try {
                        BangumiSearchPage page =
                            BangumiApi::instance().search(current, 20, 0, &report);
                        return std::make_pair(std::move(page), std::move(report));
                    } catch (const std::exception& error) {
                        report = FetchReport{};
                        report.addFailure("搜索", std::string("内部错误：") + error.what());
                        return std::make_pair(BangumiSearchPage{}, std::move(report));
                    } catch (...) {
                        report = FetchReport{};
                        report.addFailure("搜索", "错误代码 -3（内部未知错误）");
                        return std::make_pair(BangumiSearchPage{}, std::move(report));
                    }
                },
                [this, aliveFlag, generation](std::pair<BangumiSearchPage, FetchReport> outcome) {
                    brls::sync([this, aliveFlag, generation, outcome = std::move(outcome)]() {
                        if (!aliveFlag->load()) return;
                        // A cleared or newer search makes this answer stale.
                        if (generation != searchGeneration) return;
                        loading = false;
                        lastReport = outcome.second;
                        items = outcome.first.items;
                        render();
                    });
                });
        auto aliveGuard = alive;
        brls::delay(15000, [this, aliveGuard, generation]() {
            if (!aliveGuard->load() || generation != searchGeneration || !loading) return;
            loading = false;
            lastReport = FetchReport{};
            lastReport.addFailure("搜索", "错误代码 28（请求超时：15 秒内没有完成）");
            Logger::instance().warn("bangumi", "search watchdog timeout");
            render();
        });
    }

    void render() {
        body->clearViews();
        if (lastReport.hasFailures()) {
            notice->setVisibility(brls::Visibility::GONE);
            body->addView(makeErrorBanner(
                shell_, "已使用" + lastReport.source + "：" + lastReport.failureText(),
                lastReport.failureText()));
        } else {
            notice->setVisibility(brls::Visibility::GONE);
        }
        if (items.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("没有找到番剧");
            std::string message = "换个关键词，或者放宽筛选条件。";
            if (lastReport.hasFailures()) {
                message = "错误代码：" + utf8Truncate(lastReport.failureText(), 150) +
                          "（已使用" + lastReport.source + "检索）";
            }
            empty->setMessage(message);
            body->addView(empty);
            return;
        }

        body->addView(makeScroller(buildItemsView(
            items, [this](const BangumiItem& item) { openDetail(shell_, item); })));
    }
};

// ------------------------------------------------------------- timeline ---

/// 时间表：每日放送，可切换季度。
class TimelinePage : public ShellPage {
public:
    ~TimelinePage() override { alive->store(false); }
    explicit TimelinePage(Shell* shell) : shell_(shell) {}

    void onShow() override {
        if (built) return;
        built = true;

        header = new SectionHeader();
        header->setTitle("每日放送");
        header->setAction("切换季度", [this]() { openSeasonPicker(); });
        this->addView(header);

        // The weekday chips: Monday through Sunday.
        weekdayRow = new ChipRow();
        weekdayRow->setChips({"周一", "周二", "周三", "周四", "周五", "周六", "周日"},
                             {true, false, false, false, false, false, false});
        weekdayRow->setSelectCallback([this](int index, bool) { selectWeekday(index); });
        this->addView(weekdayRow);

        notice = new brls::Label();
        notice->setFontSize(type::bodySmall);
        notice->setTextColor(nvgColor(currentScheme().error));
        notice->setMarginBottom(space::xs);
        notice->setVisibility(brls::Visibility::GONE);
        this->addView(notice);

        body = new brls::Box(brls::Axis::COLUMN);
        body->setGrow(1.0f);
        body->setWidthPercentage(100);
        this->addView(body);

        // Start on today's weekday.
        const std::time_t now = std::time(nullptr);
        std::tm parts{};
        ::localtime_r(&now, &parts);
        selectedDay = parts.tm_wday == 0 ? 6 : parts.tm_wday - 1;
        weekdayRow->setSelected(0, false);
        weekdayRow->setSelected(selectedDay, true);

        this->registerAction("上一天", brls::BUTTON_LB, [this](brls::View*) {
            selectWeekday((selectedDay + 6) % 7);
            return true;
        });
        this->registerAction("下一天", brls::BUTTON_RB, [this](brls::View*) {
            selectWeekday((selectedDay + 1) % 7);
            return true;
        });

        load();
    }

    bool onPageButton(int button) override {
        if (button == brls::BUTTON_X) {
            openSeasonPicker();
            return true;
        }
        return false;
    }

    std::vector<ButtonHint> hints() const override {
        return {{brls::BUTTON_A, "打开"}, {brls::BUTTON_X, "切换季度"},
                {brls::BUTTON_LB, "上一天"}, {brls::BUTTON_RB, "下一天"}};
    }

    std::string title() const override { return "时间表"; }

private:
    Shell* shell_ = nullptr;
    SectionHeader* header = nullptr;
    ChipRow* weekdayRow = nullptr;
    brls::Label* notice = nullptr;
    FetchReport report;
    brls::Box* body = nullptr;
    std::vector<std::vector<BangumiItem>> week;
    std::string season;  ///< empty means "this week"
    int selectedDay = 0;
    int generation = 0;
    bool provisional = false;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    bool loading = false;

    void load() {
        loading = true;
        const int gen = ++generation;
        provisional = false;

        bool showingSnapshot = false;
        if (season.empty() && OfflineData::available()) {
            auto local = OfflineData::calendar();
            bool any = false;
            for (const auto& day : local) any = any || !day.empty();
            if (any) {
                week = std::move(local);
                report = FetchReport{};
                report.offline = true;
                report.source = "离线数据 " + OfflineData::generatedAt();
                provisional = true;
                showingSnapshot = true;
                render();
            }
        }
        if (!showingSnapshot) {
            body->clearViews();
            body->addView(makeLoading());
            notice->setVisibility(brls::Visibility::GONE);
        }

        const std::string currentSeason = season;
        auto aliveFlag = alive;
        ThreadPool::instance()
            .postThen<std::pair<std::vector<std::vector<BangumiItem>>, FetchReport>>(
                [currentSeason]() {
                    FetchReport fetched;
                    try {
                        std::vector<std::vector<BangumiItem>> result =
                            currentSeason.empty()
                                ? BangumiApi::instance().calendar(&fetched)
                                : BangumiApi::instance().calendarBySeason(currentSeason, &fetched);
                        return std::make_pair(std::move(result), std::move(fetched));
                    } catch (const std::exception& error) {
                        fetched = FetchReport{};
                        fetched.addFailure("时间表", std::string("内部错误：") + error.what());
                        return std::make_pair(std::vector<std::vector<BangumiItem>>(7),
                                              std::move(fetched));
                    } catch (...) {
                        fetched = FetchReport{};
                        fetched.addFailure("时间表", "错误代码 -3（内部未知错误）");
                        return std::make_pair(std::vector<std::vector<BangumiItem>>(7),
                                              std::move(fetched));
                    }
                },
                [this, aliveFlag, gen](std::pair<std::vector<std::vector<BangumiItem>>, FetchReport> outcome) {
                    brls::sync([this, aliveFlag, gen, outcome = std::move(outcome)]() {
                        if (!aliveFlag->load()) return;
                        if (gen != generation) return;
                        loading = false;
                        provisional = false;
                        week = outcome.first;
                        report = outcome.second;
                        render();
                    });
                });
        auto aliveGuard = alive;
        brls::delay(15000, [this, aliveGuard, gen]() {
            if (!aliveGuard->load() || gen != generation || !loading) return;
            loading = false;
            provisional = false;
            report = FetchReport{};
            report.addFailure("时间表", "错误代码 28（请求超时：15 秒内没有完成）");
            Logger::instance().warn("bangumi", "calendar watchdog timeout");
            render();
        });
    }

    void selectWeekday(int index) {
        if (index < 0 || index > 6) return;
        // The chips behave as a radio row: only one day is active.
        for (int i = 0; i < 7; ++i) weekdayRow->setSelected(i, i == index);
        selectedDay = index;
        render();
    }

    void openSeasonPicker() {
        std::vector<std::string> options = {"本周"};
        const long long now = nowMs();
        // The last two years of seasons, newest first.
        for (int i = 0; i < 8; ++i) {
            const long long shifted = now - static_cast<long long>(i) * 91LL * 24LL * 3600LL * 1000LL;
            const std::string candidate = seasonOf(shifted);
            if (std::find(options.begin(), options.end(), candidate) == options.end()) {
                options.push_back(candidate);
            }
        }

        const std::string current = season.empty() ? "本周" : season;
        pickValue("选择季度", options, options, current, [this](const std::string& option) {
            season = option == "本周" ? "" : option;
            header->setTitle(season.empty() ? "每日放送" : season + " 放送");
            load();
        });
    }

    void render() {
        body->clearViews();
        if (provisional) {
            notice->setText("已显示内置离线时间表（" + OfflineData::generatedAt() + "），正在联网刷新…");
            notice->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            notice->setVisibility(brls::Visibility::VISIBLE);
        } else if (report.hasFailures()) {
            notice->setVisibility(brls::Visibility::GONE);
            const std::string summary =
                report.offline
                    ? ("当前显示内置离线时间表（" + OfflineData::generatedAt() +
                       "）。网络加载失败：" + report.failureText())
                    : ("部分数据源失败：" + report.failureText());
            body->addView(makeErrorBanner(shell_, summary, report.failureText()));
        } else {
            notice->setVisibility(brls::Visibility::GONE);
        }

        const std::vector<BangumiItem>& day =
            selectedDay < static_cast<int>(week.size()) ? week[static_cast<size_t>(selectedDay)]
                                                        : std::vector<BangumiItem>();
        bool anyDay = false;
        for (const auto& entries : week) anyDay = anyDay || !entries.empty();
        if (day.empty()) {
            auto* empty = new EmptyState();
            if (!anyDay) {
                empty->setTitle("无法加载时间表");
                const std::string detail =
                    report.hasFailures() ? report.failureText() : "没有获取到番剧数据";
                empty->setMessage("网络加载失败，错误代码：" + utf8Truncate(detail, 150));
                empty->setRetry([this]() { load(); });
            } else {
                empty->setTitle("这一天没有番剧");
                empty->setMessage("切换到其他星期，或者换一个季度。");
            }
            body->addView(empty);
            return;
        }

        body->addView(makeScroller(buildItemsView(
            day, [this](const BangumiItem& item) { openDetail(shell_, item); })));
    }
};

// -------------------------------------------------------------- collect ---

/// 追番：本地收藏，按状态分组。
class CollectPage : public ShellPage {
public:
    ~CollectPage() override { alive->store(false); }
    explicit CollectPage(Shell* shell) : shell_(shell) {}

    void onShow() override {
        if (!built) {
            built = true;
            header = new SectionHeader();
            header->setTitle("追番");
            header->setAction("同步", [this]() { sync(); });
            this->addView(header);

            typeRow = new ChipRow();
            typeRow->setChips({"全部", "在看", "想看", "看过", "搁置", "抛弃"},
                              {true, false, false, false, false, false});
            typeRow->setSelectCallback([this](int index, bool) { selectType(index); });
            this->addView(typeRow);

            body = new brls::Box(brls::Axis::COLUMN);
            body->setGrow(1.0f);
            body->setWidthPercentage(100);
            this->addView(body);

        }
        render();
    }

    bool onPageButton(int button) override {
        if (button == brls::BUTTON_Y) {
            sync();
            return true;
        }
        return false;
    }

    std::vector<ButtonHint> hints() const override {
        return {{brls::BUTTON_A, "打开"}, {brls::BUTTON_Y, "同步 Bangumi"}};
    }

    std::string title() const override { return "追番"; }

private:
    Shell* shell_ = nullptr;
    SectionHeader* header = nullptr;
    ChipRow* typeRow = nullptr;
    brls::Box* body = nullptr;
    int selectedType = 0;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);

    void selectType(int index) {
        for (int i = 0; i < 6; ++i) typeRow->setSelected(i, i == index);
        selectedType = index;
        render();
    }

    void sync() {
        if (!BangumiApi::instance().hasToken()) {
            showToast(shell_, "请先在「我的 → 同步」中填写 Bangumi 访问令牌");
            return;
        }
        showToast(shell_, "正在同步…");
        auto aliveFlag = alive;
        ThreadPool::instance().post([this, aliveFlag]() {
            const int merged = CollectStore::instance().syncFromBangumi();
            CollectStore::instance().syncToBangumi();
            brls::sync([this, aliveFlag, merged]() {
                if (!aliveFlag->load()) return;
                showToast(shell_, "同步完成，共同步 " + std::to_string(merged) + " 个条目");
                render();
            });
        });
    }

    void render() {
        body->clearViews();
        std::vector<CollectItem> all = CollectStore::instance().all();
        std::vector<CollectItem> filtered;
        for (const auto& item : all) {
            if (selectedType == 0 || item.type == collectTypeFromInt(selectedType)) {
                filtered.push_back(item);
            }
        }

        if (filtered.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("还没有追番");
            empty->setMessage("在番剧详情页按 △ 键即可加入追番。");
            body->addView(empty);
            return;
        }

        std::vector<BangumiItem> items;
        items.reserve(filtered.size());
        for (const auto& entry : filtered) {
            BangumiItem item;
            item.id = entry.bangumiId;
            item.name = entry.name;
            item.nameCn = entry.nameCn;
            item.imageUrl = entry.imageUrl;
            item.airDate = entry.airDate;
            item.score = entry.score;
            items.push_back(item);
        }
        body->addView(makeScroller(buildItemsView(
            items, [this](const BangumiItem& item) { openDetail(shell_, item); })));
    }
};

// ----------------------------------------------------------------- mine ---

/// 我的：历史、下载、规则、设置入口。
class MinePage : public ShellPage {
public:
    explicit MinePage(Shell* shell) : shell_(shell) {}

    void onShow() override {
        if (built) return;
        built = true;

        auto* scroller = new brls::ScrollingFrame();
        scroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
        scroller->setGrow(1.0f);
        scroller->setWidthPercentage(100);

        auto* content = new brls::Box(brls::Axis::COLUMN);
        content->setWidthPercentage(100);

        auto* header = new SectionHeader();
        header->setTitle("我的");
        content->addView(header);

        // The entries, each a row that opens a sub-page.
        struct Entry {
            std::string title;
            std::string subtitle;
            std::function<void()> action;
        };
        const std::vector<Entry> entries = {
            {"观看历史", "继续上次的进度",
             [this]() { openSettingsPage(shell_, "history"); }},
            {"下载", "已下载的剧集", [this]() { openSettingsPage(shell_, "downloads"); }},
            {"规则管理", "导入、更新与编辑视频源",
             [this]() { openRuleManager(shell_); }},
            {"播放设置", "解码、倍速、超分辨率",
             [this]() { openSettingsPage(shell_, "player"); }},
            {"快捷轮盘", "全屏 L2 轮盘动作与跳过时长",
             [this]() { openSettingsPage(shell_, "wheel"); }},
            {"弹幕设置", "弹幕源开关、显示与屏蔽",
             [this]() { openSettingsPage(shell_, "danmaku"); }},
            {"网络与代理", "访问加速、镜像与代理",
             [this]() { openSettingsPage(shell_, "network"); }},
            {"界面", "主题配色与启动页面",
             [this]() { openSettingsPage(shell_, "interface"); }},
            {"同步", "Bangumi 与 WebDAV",
             [this]() { openSettingsPage(shell_, "sync"); }},
            {"存储", "缓存与数据目录",
             [this]() { openSettingsPage(shell_, "storage"); }},
            {"日志", "运行日志与诊断",
             [this]() { openSettingsPage(shell_, "logs"); }},
            {"关于", "版本与项目信息",
             [this]() { openSettingsPage(shell_, "about"); }},
        };

        for (const auto& entry : entries) {
            auto* row = new brls::Box(brls::Axis::ROW);
            row->setWidthPercentage(100);
            row->setAlignItems(brls::AlignItems::CENTER);
            row->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
            row->setPadding(space::xs, space::lg, space::xs, space::lg);
            row->setMarginBottom(space::xxs);
            row->setCornerRadius(shape::cornerLarge);
            row->setBackgroundColor(nvgColor(currentScheme().surfaceContainer));
            row->setFocusable(true);

            auto* left = new brls::Box(brls::Axis::COLUMN);
            left->setGrow(1.0f);
            left->setShrink(1.0f);
            left->setMarginRight(space::sm);
            auto* title = new brls::Label();
            title->setText(entry.title);
            title->setFontSize(type::titleMedium);
            title->setTextColor(nvgColor(currentScheme().onSurface));
            left->addView(title);

            auto* subtitle = new brls::Label();
            subtitle->setText(entry.subtitle);
            subtitle->setFontSize(type::bodySmall);
            subtitle->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            left->addView(subtitle);
            row->addView(left);

            auto* arrow = new brls::Label();
            arrow->setText("›");
            arrow->setFontSize(type::titleLarge);
            arrow->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            row->addView(arrow);

            const std::function<void()> action = entry.action;
            row->registerClickAction([action](brls::View*) {
                action();
                return true;
            });
            content->addView(row);
        }

        scroller->setContentView(content);
        this->addView(scroller);
    }

    std::vector<ButtonHint> hints() const override {
        return {{brls::BUTTON_A, "打开"}, {brls::BUTTON_LB, "上一页"}, {brls::BUTTON_RB, "下一页"}};
    }

    std::string title() const override { return "我的"; }

private:
    Shell* shell_ = nullptr;
};

}  // namespace

brls::View* createSearchPage(Shell* shell) { return new SearchPage(shell); }
brls::View* createRecommendPage(Shell* shell) { return new RecommendPage(shell); }
brls::View* createTimelinePage(Shell* shell) { return new TimelinePage(shell); }
brls::View* createCollectPage(Shell* shell) { return new CollectPage(shell); }
brls::View* createMinePage(Shell* shell) { return new MinePage(shell); }

}  // namespace animes5
