// AnimeS5 - reusable MD3 views and the application shell.
//
// The shell is the big-screen layout the brief asks for:
//   top    - the primary menu bar (搜索 / 推荐 / 时间表 / 追番 / 我的)
//   middle - the content of the selected page
//   bottom right - the button hints for the focused view
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <borealis.hpp>

#include "../api/api.hpp"
#include "theme.hpp"

namespace animes5 {

/// The five primary destinations, in the order the brief lists them.
enum class Page {
    Search = 0,
    Recommend = 1,
    Timeline = 2,
    Collect = 3,
    Mine = 4,
};

constexpr int kPageCount = 5;
const char* pageTitle(Page page);
/// The setting value that selects `page` as the start page.
const char* pageSettingValue(Page page);
Page pageFromSettingValue(const std::string& value);

/// One button hint shown at the bottom right.
struct ButtonHint {
    /// The controller button, using borealis's naming.
    int button = 0;
    std::string text;
};

/// The hint bar. It renders its hints right-aligned, which is where the brief
/// asks for them.
class HintBar : public brls::Box {
public:
    HintBar();
    void setHints(const std::vector<ButtonHint>& hints);
    void clearHints();

    static brls::View* create();

private:
    brls::Box* container = nullptr;
};

/// One item of the primary menu bar.
class MenuTab : public brls::Box {
public:
    MenuTab();
    void setTitle(const std::string& title);
    void setSelected(bool selected);
    bool selected() const { return isSelected; }
    /// Called when the tab is activated with the confirm button.
    void setActivateCallback(std::function<void()> callback);

    static brls::View* create();

private:
    brls::Label* label = nullptr;
    brls::Rectangle* indicator = nullptr;
    bool isSelected = false;
    std::function<void()> onActivate;

    void applyStyle();
};

/// The primary menu bar.
class MenuBar : public brls::Box {
public:
    MenuBar();
    void setTabs(const std::vector<std::string>& titles, int selectedIndex);
    void setSelected(int index);
    int selected() const { return selectedIndex; }
    void setActivateCallback(std::function<void(int)> callback);

    static brls::View* create();
    MenuTab* selectedTab() const;

private:
    std::vector<MenuTab*> tabs;
    int selectedIndex = 0;
    std::function<void(int)> onActivate;
};

/// A cover card for a grid: image, title, subtitle.
class BangumiCard : public brls::Box {
public:
    BangumiCard();
    void setItem(const BangumiItem& item);
    /// Shows a placeholder when there is no cover.
    void setPlaceholder(const std::string& title);
    /// Resizes the card so a row of them fills the available width exactly.
    void setCardMetrics(float width, float height);

    static brls::View* create();

protected:
    brls::Image* cover = nullptr;
    brls::Rectangle* coverBackground = nullptr;
    brls::Label* title = nullptr;
    brls::Label* subtitle = nullptr;
    BangumiItem current;
};

/// A card that loads its cover asynchronously through the image cache.
class AsyncBangumiCard : public BangumiCard {
public:
    AsyncBangumiCard();
    ~AsyncBangumiCard() override { alive->store(false); }
    void setItemWithCover(const BangumiItem& item);

    static brls::View* create();

private:
    void loadCover(const std::string& url);
    BangumiItem pending;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
};

/// A dense horizontal row for the "detail" / "double" / "triple" list styles:
/// a cover thumbnail, the title, and one line with score, air date and tags.
class BangumiDetailRow : public brls::Box {
public:
    explicit BangumiDetailRow(bool compact = false);
    ~BangumiDetailRow() override { alive->store(false); }
    void setItem(const BangumiItem& item);

    static brls::View* create();

private:
    brls::Image* cover = nullptr;
    brls::Label* title = nullptr;
    brls::Label* subtitle = nullptr;
    brls::Label* extra = nullptr;
    bool compact_ = false;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
};

/// A section title with an optional trailing action.
class SectionHeader : public brls::Box {
public:
    SectionHeader();
    void setTitle(const std::string& title);
    void setSubtitle(const std::string& subtitle);
    void setAction(const std::string& label, std::function<void()> callback);

    static brls::View* create();

private:
    brls::Label* titleLabel = nullptr;
    brls::Label* subtitleLabel = nullptr;
    brls::Label* actionLabel = nullptr;
    std::function<void()> onAction;
};

/// A centred message for an empty list or a failure.
class EmptyState : public brls::Box {
public:
    EmptyState();
    void setTitle(const std::string& title);
    void setMessage(const std::string& message);
    /// Shows a retry button that runs `callback`.
    void setRetry(std::function<void()> callback);

    static brls::View* create();

private:
    brls::Label* titleLabel = nullptr;
    brls::Label* messageLabel = nullptr;
    brls::Box* retryBox = nullptr;
    brls::Label* retryLabel = nullptr;
    std::function<void()> onRetry;
};

/// A horizontal row of chips, used for tags and weekday selection.
class ChipRow : public brls::Box {
public:
    ChipRow();
    /// Replaces the chips. `selected` marks which ones start active.
    void setChips(const std::vector<std::string>& labels,
                  const std::vector<bool>& selected = {});
    /// Called with the index of the chip that was activated.
    void setSelectCallback(std::function<void(int, bool)> callback);
    std::vector<bool> selection() const;
    void setSelected(int index, bool selected);
    int focusedIndex() const { return focusIndex; }

    static brls::View* create();

private:
    std::vector<brls::Box*> chips;
    std::vector<brls::Label*> chipLabels;
    std::vector<bool> chipSelected;
    std::function<void(int, bool)> onSelect;
    int focusIndex = 0;
    void applyChipStyle(size_t index);
};

/// The application shell: menu bar, content, hint bar.
class Shell : public brls::Box {
public:
    Shell();

    /// Builds the five pages and shows the configured start page.
    void initialize();
    void showPage(Page page);
    Page currentPage() const { return current; }

    /// Replaces the hint bar's contents.
    void setHints(const std::vector<ButtonHint>& hints);

    /// Shows or hides the page layer under an overlay, so an opaque overlay
    /// does not cause the whole page to be drawn and then covered.
    void setUnderlyingVisible(bool visible);

    /// Pushes a full-screen view over the shell, such as a detail page.
    void pushOverlay(brls::View* view);
    void popOverlay();

    /// Rebuilds the menu, pages, hints and overlays with the current theme.
    /// `reopenSettings` names a settings page to reopen afterwards.
    void reloadTheme(const std::string& reopenSettings = "");

    /// Changes the cover used by the gradient backdrop (called when a detail
    /// page opens, so the backdrop follows the anime being viewed).
    void setBackdropCover(const std::string& url);

    /// Gives focus to the topmost overlay, the current page or the current
    /// menu tab, in that order. Called when the focused view disappeared.
    void focusDefault();
    brls::View* getDefaultFocus() override;

    static brls::View* create();

private:
    brls::View* backdrop = nullptr;
    std::string backdropUrl;
    MenuBar* menuBar = nullptr;
    brls::Box* contentArea = nullptr;
    HintBar* hintBar = nullptr;
    std::vector<brls::View*> pages;
    std::vector<brls::View*> overlays;
    /// Views under the overlay stack made unfocusable, to restore on close.
    /// One entry per open overlay: the focusables of the layer beneath it,
    /// which were switched off while that overlay was on top.
    std::vector<std::vector<brls::View*>> disabledUnderlying;
    /// The focus that was active when each overlay was pushed, restored when
    /// it closes if the view is still part of the layer underneath.
    std::vector<brls::View*> focusBeforeOverlay;
    Page current = Page::Recommend;

    void buildPages();
    void updateMenuSelection();
};

/// A page inside the shell. Each page owns its content and its hints.
class ShellPage : public brls::Box {
public:
    ShellPage();
    virtual ~ShellPage() = default;

    /// The hints this page shows while it has focus.
    virtual std::vector<ButtonHint> hints() const { return {}; }
    /// Called when the page becomes visible.
    virtual void onShow() {}
    /// Called when the page is hidden.
    virtual void onHide() {}
    /// Handles the page-level Y/X actions when the focus is not inside a
    /// control that uses them. Returns true when the button was consumed.
    virtual bool onPageButton(int button) { (void)button; return false; }
    /// The title shown in the menu bar when this page is active.
    virtual std::string title() const { return ""; }
    /// True once `build()` has run.
    bool isBuilt() const { return built; }
    void markBuilt() { built = true; }

protected:
    bool built = false;
};

}  // namespace animes5
