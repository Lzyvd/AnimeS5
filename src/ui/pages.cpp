// AnimeS5 - the five primary pages.
#include "pages.hpp"

#include <algorithm>
#include <atomic>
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
#include "../core/store.hpp"
#include "../core/util.hpp"
#include "../rule/rule_engine.hpp"
#include "overlay_base.hpp"
#include "overlays.hpp"

namespace animes5 {
namespace {

NVGcolor nvg(const Color& color) { return nvgRGBAf(color.r, color.g, color.b, color.a); }

/// A grid that lays cards out in rows, which is what a console page needs.
class CardGrid : public brls::Box {
public:
    CardGrid() : brls::Box(brls::Axis::COLUMN) {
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

/// Wraps a grid in a scrolling frame, which is what the pages need.
brls::ScrollingFrame* makeScroller(brls::View* content) {
    auto* scroller = new brls::ScrollingFrame();
    scroller->setGrow(1.0f);
    scroller->setWidthPercentage(100);
    scroller->setContentView(content);
    return scroller;
}

/// Builds a grid from a list of items, wrapping rows at `perRow`.
void fillGrid(CardGrid* grid, const std::vector<BangumiItem>& items, int perRow,
              const std::function<void(const BangumiItem&)>& onOpen) {
    grid->clear();
    for (size_t i = 0; i < items.size(); ++i) {
        if (i % static_cast<size_t>(perRow) == 0) grid->beginRow();
        auto* card = new AsyncBangumiCard();
        card->setItemWithCover(items[i]);
        const BangumiItem item = items[i];
        card->registerClickAction([onOpen, item](brls::View*) {
            onOpen(item);
            return true;
        });
        grid->add(card);
    }
    grid->endRow();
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
    label->setText("加载中…");
    label->setFontSize(type::bodyMedium);
    label->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
    label->setMarginTop(space::md);
    box->addView(label);
    return box;
}

// ------------------------------------------------------------ recommend ---

/// 推荐：Bangumi 热度榜，默认启动页。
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
        header->setTitle("热度榜");
        header->setSubtitle("Bangumi 番剧趋势");
        this->addView(header);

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
            load();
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
    brls::Box* body = nullptr;
    std::vector<BangumiItem> items;
    int offset = 0;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    bool loading = false;

    void load(bool append = false) {
        if (loading) return;
        loading = true;
        if (!append) {
            body->clearViews();
            body->addView(makeLoading());
        }

        const int currentOffset = append ? offset : 0;
        auto aliveFlag = alive;
        ThreadPool::instance().postThen<std::vector<BangumiItem>>([currentOffset]() {
            Settings& settings = Settings::instance();
            const std::string mode =
                settings.getString(settings::kBangumiAcceleration, BangumiAcceleration::kDirect);
            // The mirror caches the popularity list; the official API serves
            // the trending list. Both are the same ranking.
            if (mode == BangumiAcceleration::kMirror) {
                return BangumiApi::instance().mirrorPopular("", 24, currentOffset);
            }
            return BangumiApi::instance().trends(24, currentOffset);
        },
            [this, aliveFlag, append](std::vector<BangumiItem> result) {
            brls::sync([this, aliveFlag, append, result = std::move(result)]() {
                if (!aliveFlag->load()) return;
                loading = false;
                if (!append) items.clear();
                // The mirror can repeat an entry across pages; keep the list unique.
                for (const auto& item : result) {
                    const bool known = std::any_of(items.begin(), items.end(),
                                                   [&item](const BangumiItem& existing) {
                                                       return existing.id == item.id;
                                                   });
                    if (!known) items.push_back(item);
                }
                offset = static_cast<int>(items.size());
                render();
            });
        });
    }

    void render() {
        body->clearViews();
        if (items.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("无法加载热度榜");
            empty->setMessage("请检查网络连接，或在设置中切换番剧条目加速方式。");
            empty->setRetry([this]() { load(); });
            body->addView(empty);
            return;
        }

        auto* grid = new CardGrid();
        fillGrid(grid, items, 6, [this](const BangumiItem& item) { openDetail(shell_, item); });
        body->addView(makeScroller(grid));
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
    brls::Box* body = nullptr;
    SearchFilter filter;
    std::vector<BangumiItem> items;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    bool loading = false;
    unsigned long long searchGeneration = 0;

    void showInitial() {
        body->clearViews();
        auto* empty = new EmptyState();
        empty->setTitle("搜索番剧");
        empty->setMessage("按 A 输入关键词，按 Y 打开筛选。");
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
        if (loading) return;
        loading = true;
        body->clearViews();
        body->addView(makeLoading());

        const SearchFilter current = filter;
        const unsigned long long generation = ++searchGeneration;
        auto aliveFlag = alive;
        ThreadPool::instance().postThen<BangumiSearchPage>(
            [current]() { return BangumiApi::instance().search(current, 20, 0); },
            [this, aliveFlag, generation](BangumiSearchPage page) {
                brls::sync([this, aliveFlag, generation, page = std::move(page)]() {
                    if (!aliveFlag->load()) return;
                    // A cleared or newer search makes this answer stale.
                    if (generation != searchGeneration) return;
                    loading = false;
                    items = page.items;
                    render();
                });
            });
    }

    void render() {
        body->clearViews();
        if (items.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("没有找到番剧");
            empty->setMessage("换个关键词，或者放宽筛选条件。");
            body->addView(empty);
            return;
        }

        auto* grid = new CardGrid();
        fillGrid(grid, items, 6, [this](const BangumiItem& item) { openDetail(shell_, item); });
        body->addView(makeScroller(grid));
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
    brls::Box* body = nullptr;
    std::vector<std::vector<BangumiItem>> week;
    std::string season;  ///< empty means "this week"
    int selectedDay = 0;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    bool loading = false;

    void load() {
        if (loading) return;
        loading = true;
        body->clearViews();
        body->addView(makeLoading());

        const std::string currentSeason = season;
        auto aliveFlag = alive;
        ThreadPool::instance()
            .postThen<std::vector<std::vector<BangumiItem>>>([currentSeason]() {
                if (currentSeason.empty()) return BangumiApi::instance().calendar();
                return BangumiApi::instance().calendarBySeason(currentSeason);
            },
            [this, aliveFlag](std::vector<std::vector<BangumiItem>> result) {
                brls::sync([this, aliveFlag, result = std::move(result)]() {
                    if (!aliveFlag->load()) return;
                    loading = false;
                    week = result;
                    render();
                });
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

        auto* dialog = new brls::Dialog("选择季度");
        for (const auto& option : options) {
            dialog->addButton(option, [this, option]() {
                season = option == "本周" ? "" : option;
                header->setTitle(season.empty() ? "每日放送" : season + " 放送");
                load();
            });
        }
        dialog->open();
    }

    void render() {
        body->clearViews();
        const std::vector<BangumiItem>& day =
            selectedDay < static_cast<int>(week.size()) ? week[static_cast<size_t>(selectedDay)]
                                                        : std::vector<BangumiItem>();
        if (day.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("这一天没有番剧");
            empty->setMessage("切换到其他星期，或者换一个季度。");
            body->addView(empty);
            return;
        }

        auto* grid = new CardGrid();
        fillGrid(grid, day, 6, [this](const BangumiItem& item) { openDetail(shell_, item); });
        body->addView(makeScroller(grid));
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
            empty->setMessage("在番剧详情页按 Y 即可加入追番。");
            body->addView(empty);
            return;
        }

        auto* grid = new CardGrid();
        grid->clear();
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
        fillGrid(grid, items, 6, [this](const BangumiItem& item) {
            // A collected title may not be in the current list; fetch it so the
            // detail page has the full record.
            BangumiItem full = item;
            if (!BangumiApi::instance().subject(item.id, full)) full = item;
            openDetail(shell_, full);
        });
        body->addView(makeScroller(grid));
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
            {"弹幕设置", "显示、屏蔽与转换",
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
            row->setPadding(space::md, space::lg, space::md, space::lg);
            row->setMarginBottom(space::xs);
            row->setCornerRadius(shape::cornerLarge);
            row->setBackgroundColor(nvgColor(currentScheme().surfaceContainer));
            row->setFocusable(true);

            auto* left = new brls::Box(brls::Axis::COLUMN);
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
