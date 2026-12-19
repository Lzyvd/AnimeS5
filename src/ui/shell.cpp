// AnimeS5 - shell and reusable views implementation.
#include "shell.hpp"

#include <algorithm>
#include <atomic>

#include <borealis.hpp>
#include <borealis/core/thread.hpp>
#include <borealis/core/input.hpp>
#include <borealis/views/button.hpp>
#include <nanovg.h>

#include "../core/image_cache.hpp"
#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"
#include "overlays.hpp"
#include "pages.hpp"

namespace animes5 {
namespace {

NVGcolor nvg(const Color& color) { return nvgRGBAf(color.r, color.g, color.b, color.a); }

/// The button glyph borealis draws for a controller button.
std::string buttonGlyph(int button) {
    return brls::Hint::getKeyIcon(static_cast<brls::ControllerButton>(button));
}

/// The first focusable view that is actually visible in the subtree. A
/// container with focusable children (a scrolling frame, for example) yields
/// to its content instead of swallowing the focus itself.
brls::View* firstFocusable(brls::View* view) {
    if (view == nullptr) return nullptr;
    if (view->getVisibility() != brls::Visibility::VISIBLE) return nullptr;
    if (auto* box = dynamic_cast<brls::Box*>(view)) {
        for (auto* child : box->getChildren()) {
            if (auto* found = firstFocusable(child)) return found;
        }
    }
    if (view->isFocusable()) return view;
    return nullptr;
}

/// Collects every focusable view in the subtree, so an overlay can disable
/// the page underneath and restore exactly the same set when it closes.
void collectFocusable(brls::View* view, std::vector<brls::View*>& out) {
    if (view == nullptr) return;
    if (view->isFocusable()) out.push_back(view);
    if (auto* box = dynamic_cast<brls::Box*>(view)) {
        for (auto* child : box->getChildren()) collectFocusable(child, out);
    }
}

/// True when neither the view nor any of its parents is hidden.
bool isEffectivelyVisible(brls::View* view) {
    for (brls::View* current = view; current != nullptr; current = current->getParent()) {
        if (current->getVisibility() != brls::Visibility::VISIBLE) return false;
    }
    return true;
}

}  // namespace

// ------------------------------------------------------------------ pages ---

const char* pageTitle(Page page) {
    switch (page) {
        case Page::Search: return "搜索";
        case Page::Recommend: return "推荐";
        case Page::Timeline: return "时间表";
        case Page::Collect: return "追番";
        case Page::Mine: return "我的";
    }
    return "";
}

const char* pageSettingValue(Page page) {
    switch (page) {
        case Page::Search: return "search";
        case Page::Recommend: return "recommend";
        case Page::Timeline: return "timeline";
        case Page::Collect: return "collect";
        case Page::Mine: return "mine";
    }
    return "recommend";
}

Page pageFromSettingValue(const std::string& value) {
    if (value == "search") return Page::Search;
    if (value == "timeline") return Page::Timeline;
    if (value == "collect") return Page::Collect;
    if (value == "mine") return Page::Mine;
    // The brief asks for the recommend page by default.
    return Page::Recommend;
}

// ---------------------------------------------------------------- HintBar ---

HintBar::HintBar() : brls::Box(brls::Axis::ROW) {
    this->setHeight(layout::hintBarHeight);
    this->setWidthPercentage(100);
    this->setJustifyContent(brls::JustifyContent::FLEX_END);
    this->setAlignItems(brls::AlignItems::CENTER);
    this->setPadding(space::xs, layout::sidePadding, space::xs, layout::sidePadding);

    // One rounded rectangle holds every hint, bottom-right of the screen.
    container = new brls::Box(brls::Axis::ROW);
    container->setAlignItems(brls::AlignItems::CENTER);
    container->setJustifyContent(brls::JustifyContent::FLEX_END);
    container->setPadding(space::sm, space::lg, space::sm, space::lg);
    container->setCornerRadius(shape::cornerLarge);
    container->setBackgroundColor(nvg(currentScheme().surfaceContainerHigh));
    container->setVisibility(brls::Visibility::GONE);
    this->addView(container);
}

brls::View* HintBar::create() { return new HintBar(); }

void HintBar::clearHints() {
    container->clearViews();
    container->setVisibility(brls::Visibility::GONE);
}

void HintBar::setHints(const std::vector<ButtonHint>& hints) {
    container->clearViews();
    container->setVisibility(hints.empty() ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
    const Md3Scheme scheme = currentScheme();

    for (size_t hintIndex = 0; hintIndex < hints.size(); ++hintIndex) {
        const auto& hint = hints[hintIndex];
        auto* item = new brls::Box(brls::Axis::ROW);
        item->setAlignItems(brls::AlignItems::CENTER);
        item->setMarginLeft(hintIndex == 0 ? 0.0f : space::md);

        // The controller glyph inside its own small rounded key cap.
        auto* pill = new brls::Box(brls::Axis::ROW);
        pill->setPadding(space::xxs, space::sm, space::xxs, space::sm);
        pill->setCornerRadius(shape::cornerMedium);
        pill->setBackgroundColor(nvg(scheme.primaryContainer));
        pill->setAlignItems(brls::AlignItems::CENTER);
        pill->setJustifyContent(brls::JustifyContent::CENTER);

        auto* glyph = new brls::Label();
        glyph->setText(buttonGlyph(hint.button));
        glyph->setFontSize(30.0f);
        glyph->setTextColor(nvg(scheme.onPrimaryContainer));
        pill->addView(glyph);
        item->addView(pill);

        auto* text = new brls::Label();
        text->setText(hint.text);
        text->setFontSize(24.0f);
        text->setTextColor(nvg(scheme.onSurface));
        text->setMarginLeft(space::xs);
        item->addView(text);

        container->addView(item);
    }
}

// --------------------------------------------------------------- MenuTab ---

MenuTab::MenuTab() : brls::Box(brls::Axis::COLUMN) {
    this->setHeight(layout::menuBarHeight);
    this->setAlignItems(brls::AlignItems::CENTER);
    this->setJustifyContent(brls::JustifyContent::CENTER);
    this->setPadding(0, space::lg, 0, space::lg);
    this->setFocusable(true);

    label = new brls::Label();
    label->setFontSize(type::headlineSmall);
    this->addView(label);

    // MD3's tab indicator: a pill under the active tab.
    indicator = new brls::Rectangle();
    indicator->setWidth(40.0f);
    indicator->setHeight(4.0f);
    indicator->setCornerRadius(shape::cornerFull);
    indicator->setMarginTop(space::xs);
    this->addView(indicator);

    this->registerClickAction([this](brls::View*) {
        if (onActivate) onActivate();
        return true;
    });

    applyStyle();
}

brls::View* MenuTab::create() { return new MenuTab(); }

void MenuTab::setTitle(const std::string& title) { label->setText(title); }

void MenuTab::setSelected(bool selected) {
    isSelected = selected;
    applyStyle();
}

void MenuTab::setActivateCallback(std::function<void()> callback) { onActivate = std::move(callback); }

void MenuTab::applyStyle() {
    const Md3Scheme scheme = currentScheme();
    label->setTextColor(nvg(isSelected ? scheme.primary : scheme.onSurfaceVariant));
    indicator->setColor(nvg(isSelected ? scheme.primary : Color(0, 0, 0, 0)));
}

// --------------------------------------------------------------- MenuBar ---

MenuBar::MenuBar() : brls::Box(brls::Axis::ROW) {
    this->setHeight(layout::menuBarHeight);
    this->setWidthPercentage(100);
    this->setAlignItems(brls::AlignItems::CENTER);
    this->setPadding(0, layout::sidePadding, 0, layout::sidePadding);
}

brls::View* MenuBar::create() { return new MenuBar(); }

void MenuBar::setTabs(const std::vector<std::string>& titles, int selected) {
    for (auto* tab : tabs) {
        // Deferred: a tab could still be the focused view while the bar is rebuilt.
        this->removeView(tab);
    }
    tabs.clear();

    for (size_t i = 0; i < titles.size(); ++i) {
        auto* tab = new MenuTab();
        tab->setTitle(titles[i]);
        tab->setSelected(static_cast<int>(i) == selected);
        const int index = static_cast<int>(i);
        tab->setActivateCallback([this, index]() {
            setSelected(index);
            if (onActivate) onActivate(index);
        });
        tabs.push_back(tab);
        this->addView(tab);
    }
    selectedIndex = selected;
}

void MenuBar::setSelected(int index) {
    if (index < 0 || index >= static_cast<int>(tabs.size())) return;
    selectedIndex = index;
    for (size_t i = 0; i < tabs.size(); ++i) tabs[i]->setSelected(static_cast<int>(i) == index);
}

MenuTab* MenuBar::selectedTab() const {
    if (selectedIndex < 0 || selectedIndex >= static_cast<int>(tabs.size())) return nullptr;
    return tabs[static_cast<size_t>(selectedIndex)];
}

void MenuBar::setActivateCallback(std::function<void(int)> callback) { onActivate = std::move(callback); }

// ----------------------------------------------------------- BangumiCard ---

BangumiCard::BangumiCard() : brls::Box(brls::Axis::COLUMN) {
    this->setWidth(layout::cardWidth);
    this->setMarginRight(layout::cardGap);
    this->setMarginBottom(layout::cardGap);
    this->setFocusable(true);
    this->setCornerRadius(shape::cornerLarge);

    const Md3Scheme scheme = currentScheme();

    // The cover keeps a 2:3 ratio; the background shows through while loading.
    coverBackground = new brls::Rectangle();
    coverBackground->setWidth(layout::cardWidth);
    coverBackground->setHeight(layout::cardHeight);
    coverBackground->setColor(nvg(scheme.surfaceContainerHigh));
    coverBackground->setCornerRadius(shape::cornerLarge);
    this->addView(coverBackground);

    cover = new brls::Image();
    cover->setWidth(layout::cardWidth);
    cover->setHeight(layout::cardHeight);
    cover->setScalingType(brls::ImageScalingType::FILL);
    cover->setCornerRadius(shape::cornerLarge);
    cover->setPositionType(brls::PositionType::ABSOLUTE);
    this->addView(cover);

    title = new brls::Label();
    title->setFontSize(type::bodyMedium);
    title->setTextColor(nvg(scheme.onSurface));
    title->setMarginTop(space::xs);
    title->setWidth(layout::cardWidth);
    this->addView(title);

    subtitle = new brls::Label();
    subtitle->setFontSize(type::bodySmall);
    subtitle->setTextColor(nvg(scheme.onSurfaceVariant));
    subtitle->setWidth(layout::cardWidth);
    this->addView(subtitle);
}

brls::View* BangumiCard::create() { return new BangumiCard(); }

void BangumiCard::setItem(const BangumiItem& item) {
    current = item;
    title->setText(utf8Truncate(item.displayName(), 16));
    // The subtitle shows whatever the item actually carries: a score, or the
    // air date when there is no score yet.
    if (item.score > 0.0) {
        subtitle->setText("★ " + formatDouble(item.score, 1));
    } else if (!item.airDate.empty()) {
        subtitle->setText(item.airDate);
    } else {
        subtitle->setText("");
    }
}

void BangumiCard::setPlaceholder(const std::string& text) {
    title->setText(utf8Truncate(text, 16));
    subtitle->setText("");
    cover->setImageFromMem(nullptr, 0);
}

// ------------------------------------------------------ AsyncBangumiCard ---

AsyncBangumiCard::AsyncBangumiCard() : BangumiCard() {}

brls::View* AsyncBangumiCard::create() { return new AsyncBangumiCard(); }

void AsyncBangumiCard::setItemWithCover(const BangumiItem& item) {
    setItem(item);
    // A recycled card must not keep showing the previous cover when the new
    // item has none.
    if (item.imageUrl.empty()) cover->setImageFromMem(nullptr, 0);
    loadCover(item.imageUrl);
}

void AsyncBangumiCard::loadCover(const std::string& url) {
    if (url.empty()) return;
    const std::string accelerated = BangumiApi::accelerateImage(url);
    auto aliveFlag = alive;

    ImageCache::instance().load(accelerated, [this, aliveFlag](const std::string& bytes) {
        // The cache reports from a worker thread; the view is updated on the
        // main thread and only while the card is still alive.
        brls::sync([this, aliveFlag, bytes]() {
            if (!aliveFlag->load() || bytes.empty()) return;
            cover->setImageFromMem(reinterpret_cast<const unsigned char*>(bytes.data()),
                                   static_cast<int>(bytes.size()));
        });
    });
}

// ---------------------------------------------------------- SectionHeader ---

SectionHeader::SectionHeader() : brls::Box(brls::Axis::ROW) {
    this->setWidthPercentage(100);
    this->setAlignItems(brls::AlignItems::CENTER);
    this->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    this->setMarginBottom(space::md);

    auto* left = new brls::Box(brls::Axis::COLUMN);
    titleLabel = new brls::Label();
    titleLabel->setFontSize(type::titleLarge);
    titleLabel->setTextColor(nvg(currentScheme().onSurface));
    left->addView(titleLabel);

    subtitleLabel = new brls::Label();
    subtitleLabel->setFontSize(type::bodySmall);
    subtitleLabel->setTextColor(nvg(currentScheme().onSurfaceVariant));
    subtitleLabel->setVisibility(brls::Visibility::GONE);
    left->addView(subtitleLabel);
    this->addView(left);

    auto* actionPill = new brls::Box(brls::Axis::ROW);
    actionPill->setPadding(space::xs, space::sm, space::xs, space::sm);
    actionPill->setCornerRadius(shape::cornerFull);
    actionPill->setVisibility(brls::Visibility::GONE);
    actionPill->setFocusable(true);
    actionPill->registerClickAction([this](brls::View*) {
        if (onAction) onAction();
        return true;
    });

    actionLabel = new brls::Label();
    actionLabel->setFontSize(type::labelLarge);
    actionLabel->setTextColor(nvg(currentScheme().primary));
    actionPill->addView(actionLabel);
    this->addView(actionPill);
}

brls::View* SectionHeader::create() { return new SectionHeader(); }

void SectionHeader::setTitle(const std::string& text) { titleLabel->setText(text); }

void SectionHeader::setSubtitle(const std::string& text) {
    subtitleLabel->setText(text);
    subtitleLabel->setVisibility(text.empty() ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
}

void SectionHeader::setAction(const std::string& label, std::function<void()> callback) {
    actionLabel->setText(label);
    brls::View* pill = actionLabel->getParent();
    if (pill != nullptr) {
        pill->setVisibility(label.empty() ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
    }
    onAction = std::move(callback);
}

// -------------------------------------------------------------- EmptyState ---

EmptyState::EmptyState() : brls::Box(brls::Axis::COLUMN) {
    this->setWidthPercentage(100);
    this->setGrow(1.0f);
    this->setAlignItems(brls::AlignItems::CENTER);
    this->setJustifyContent(brls::JustifyContent::CENTER);
    this->setPadding(space::xl);

    const Md3Scheme scheme = currentScheme();

    titleLabel = new brls::Label();
    titleLabel->setFontSize(type::titleLarge);
    titleLabel->setTextColor(nvg(scheme.onSurface));
    this->addView(titleLabel);

    messageLabel = new brls::Label();
    messageLabel->setFontSize(type::bodyMedium);
    messageLabel->setTextColor(nvg(scheme.onSurfaceVariant));
    messageLabel->setMarginTop(space::xs);
    this->addView(messageLabel);

    retryBox = new brls::Box(brls::Axis::ROW);
    retryBox->setMarginTop(space::lg);
    retryBox->setPadding(space::xs, space::lg, space::xs, space::lg);
    retryBox->setCornerRadius(shape::cornerFull);
    retryBox->setBackgroundColor(nvg(scheme.primaryContainer));
    retryBox->setFocusable(true);
    retryBox->setVisibility(brls::Visibility::GONE);

    retryLabel = new brls::Label();
    retryLabel->setText("重试");
    retryLabel->setFontSize(type::labelLarge);
    retryLabel->setTextColor(nvg(scheme.onPrimaryContainer));
    retryBox->addView(retryLabel);

    retryBox->registerClickAction([this](brls::View*) {
        if (onRetry) onRetry();
        return true;
    });
    this->addView(retryBox);
}

brls::View* EmptyState::create() { return new EmptyState(); }

void EmptyState::setTitle(const std::string& text) { titleLabel->setText(text); }

void EmptyState::setMessage(const std::string& message) { messageLabel->setText(message); }

void EmptyState::setRetry(std::function<void()> callback) {
    onRetry = std::move(callback);
    retryBox->setVisibility(onRetry ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
}

// ----------------------------------------------------------------- ChipRow ---

ChipRow::ChipRow() : brls::Box(brls::Axis::ROW) {
    this->setWidthPercentage(100);
    this->setAlignItems(brls::AlignItems::CENTER);
    this->setMarginBottom(space::xs);
}

brls::View* ChipRow::create() { return new ChipRow(); }

void ChipRow::setChips(const std::vector<std::string>& labels,
                       const std::vector<bool>& selected) {
    for (auto* chip : chips) {
        this->removeView(chip);
    }
    chips.clear();
    chipLabels.clear();
    chipSelected.clear();

    for (size_t i = 0; i < labels.size(); ++i) {
        auto* chip = new brls::Box(brls::Axis::ROW);
        chip->setPadding(space::xs, space::md, space::xs, space::md);
        chip->setCornerRadius(shape::cornerSmall);
        chip->setMarginRight(space::xs);
        chip->setFocusable(true);

        auto* label = new brls::Label();
        label->setText(labels[i]);
        label->setFontSize(type::labelLarge);
        chip->addView(label);

        const int index = static_cast<int>(i);
        chip->registerClickAction([this, index](brls::View*) {
            focusIndex = index;
            if (index >= 0 && index < static_cast<int>(chipSelected.size())) {
                chipSelected[static_cast<size_t>(index)] = !chipSelected[static_cast<size_t>(index)];
                applyChipStyle(static_cast<size_t>(index));
                if (onSelect) onSelect(index, chipSelected[static_cast<size_t>(index)]);
            }
            return true;
        });

        chips.push_back(chip);
        chipLabels.push_back(label);
        chipSelected.push_back(i < selected.size() ? selected[i] : false);
        this->addView(chip);
        applyChipStyle(i);
    }
    focusIndex = 0;
}

void ChipRow::applyChipStyle(size_t index) {
    if (index >= chips.size()) return;
    const Md3Scheme scheme = currentScheme();
    const bool selected = chipSelected[index];
    // MD3 filter chips: a selected chip takes the secondary container.
    chips[index]->setBackgroundColor(
        nvg(selected ? scheme.secondaryContainer : scheme.surfaceContainerHigh));
    chipLabels[index]->setTextColor(
        nvg(selected ? scheme.onSecondaryContainer : scheme.onSurfaceVariant));
}

void ChipRow::setSelectCallback(std::function<void(int, bool)> callback) {
    onSelect = std::move(callback);
}

std::vector<bool> ChipRow::selection() const { return chipSelected; }

void ChipRow::setSelected(int index, bool selected) {
    if (index < 0 || index >= static_cast<int>(chipSelected.size())) return;
    chipSelected[static_cast<size_t>(index)] = selected;
    applyChipStyle(static_cast<size_t>(index));
}

// --------------------------------------------------------------- ShellPage ---

ShellPage::ShellPage() : brls::Box(brls::Axis::COLUMN) {
    this->setWidthPercentage(100);
    this->setHeightPercentage(100);
    this->setPadding(space::lg, layout::sidePadding, space::md, layout::sidePadding);
}

// ------------------------------------------------------------------ Shell ---

Shell::Shell() : brls::Box(brls::Axis::COLUMN) {
    this->setWidthPercentage(100);
    this->setHeightPercentage(100);
    this->setBackgroundColor(nvg(currentScheme().background));

    // Top: the primary menu bar.
    menuBar = new MenuBar();
    this->addView(menuBar);

    // Middle: the content area grows to fill what is left.
    contentArea = new brls::Box(brls::Axis::COLUMN);
    contentArea->setGrow(1.0f);
    contentArea->setWidthPercentage(100);
    this->addView(contentArea);

    // Bottom right: the button hints.
    hintBar = new HintBar();
    this->addView(hintBar);
}

brls::View* Shell::create() { return new Shell(); }

void Shell::initialize() {
    std::vector<std::string> titles;
    for (int i = 0; i < kPageCount; ++i) {
        titles.emplace_back(pageTitle(static_cast<Page>(i)));
    }

    const std::string startValue =
        Settings::instance().getString(settings::kStartPage, settings::kDefaultStartPage);
    current = pageFromSettingValue(startValue);

    menuBar->setTabs(titles, static_cast<int>(current));
    menuBar->setActivateCallback([this](int index) { showPage(static_cast<Page>(index)); });

    buildPages();
    showPage(current);

    // L1 / R1 switch pages, which is what a console player expects.
    this->registerAction("上一页", brls::BUTTON_LB, [this](brls::View*) {
        const int index = (static_cast<int>(current) + kPageCount - 1) % kPageCount;
        showPage(static_cast<Page>(index));
        return true;
    });
    this->registerAction("下一页", brls::BUTTON_RB, [this](brls::View*) {
        const int index = (static_cast<int>(current) + 1) % kPageCount;
        showPage(static_cast<Page>(index));
        return true;
    });

    // Y and X belong to the page; dispatching here keeps the hints working
    // even while the focus sits on the top menu bar.
    auto dispatch = [this](int button) {
        if (!overlays.empty()) return false;
        const int index = static_cast<int>(current);
        if (index < 0 || index >= static_cast<int>(pages.size())) return false;
        auto* page = dynamic_cast<ShellPage*>(pages[static_cast<size_t>(index)]);
        return page != nullptr && page->onPageButton(button);
    };
    this->registerAction("页面操作", brls::BUTTON_Y, [dispatch](brls::View*) {
        return dispatch(brls::BUTTON_Y);
    });
    this->registerAction("页面操作", brls::BUTTON_X, [dispatch](brls::View*) {
        return dispatch(brls::BUTTON_X);
    });
}

void Shell::buildPages() {
    pages.clear();
    pages.push_back(createSearchPage(this));
    pages.push_back(createRecommendPage(this));
    pages.push_back(createTimelinePage(this));
    pages.push_back(createCollectPage(this));
    pages.push_back(createMinePage(this));
    for (auto* page : pages) contentArea->addView(page);
}

void Shell::showPage(Page page) {
    const int index = static_cast<int>(page);
    if (index < 0 || index >= static_cast<int>(pages.size())) return;
    markStage((std::string("animes5: page-") + pageSettingValue(page)).c_str());

    // Hide the page that was showing, then show the new one.
    for (size_t i = 0; i < pages.size(); ++i) {
        auto* shellPage = dynamic_cast<ShellPage*>(pages[i]);
        const bool active = static_cast<int>(i) == index;
        pages[i]->setVisibility(active ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        if (shellPage == nullptr) continue;
        if (active) {
            shellPage->onShow();
        } else if (static_cast<int>(i) == static_cast<int>(current)) {
            shellPage->onHide();
        }
    }

    current = page;
    updateMenuSelection();

    // The hints belong to whichever page has focus.
    if (auto* shellPage = dynamic_cast<ShellPage*>(pages[static_cast<size_t>(index)])) {
        setHints(shellPage->hints());
    }

    // If the focused view belonged to the page that just became hidden, move
    // the focus into the new page instead of leaving it on an invisible card.
    brls::View* focus = brls::Application::getCurrentFocus();
    if (focus != nullptr && !isEffectivelyVisible(focus)) focusDefault();

    Logger::instance().info("shell", std::string("page: ") + pageTitle(page));
}

void Shell::updateMenuSelection() { menuBar->setSelected(static_cast<int>(current)); }

void Shell::setHints(const std::vector<ButtonHint>& hints) { hintBar->setHints(hints); }

void Shell::pushOverlay(brls::View* view) {
    if (view == nullptr) return;
    // Absolutely positioned so it covers the whole shell instead of becoming
    // a fourth column child laid out below the hint bar.
    view->setPositionType(brls::PositionType::ABSOLUTE);
    view->setPositionTop(0);
    view->setPositionLeft(0);
    view->setWidthPercentage(100);
    view->setHeightPercentage(100);

    // Directional navigation walks the whole tree, including siblings that
    // are drawn underneath an opaque overlay. Switch off the focusables of the
    // layer directly below this one (the page/menu for the first overlay, the
    // previous overlay for a stacked one) and remember them for restoring.
    std::vector<brls::View*> disabled;
    if (overlays.empty()) {
        collectFocusable(menuBar, disabled);
        collectFocusable(contentArea, disabled);
        collectFocusable(hintBar, disabled);
    } else {
        collectFocusable(overlays.back(), disabled);
    }
    for (auto* target : disabled) target->setFocusable(false);
    disabledUnderlying.push_back(std::move(disabled));

    Logger::instance().info("overlay", "push depth=" + std::to_string(overlays.size() + 1));
    markStage("animes5: overlay-push");
    this->addView(view);
    overlays.push_back(view);
    // The overlay takes the input; otherwise buttons would still reach the
    // page behind it.
    brls::Application::giveFocus(view);
}

void Shell::popOverlay() {
    if (overlays.empty()) return;
    brls::View* top = overlays.back();
    overlays.pop_back();

    bool focusInside = false;
    for (brls::View* view = brls::Application::getCurrentFocus(); view != nullptr;
         view = view->getParent()) {
        if (view == top) {
            focusInside = true;
            break;
        }
    }

    if (!disabledUnderlying.empty()) {
        for (auto* target : disabledUnderlying.back()) target->setFocusable(true);
        disabledUnderlying.pop_back();
    }

    Logger::instance().info("overlay", "pop depth=" + std::to_string(overlays.size()));
    // removeView queues the deletion for the end of the frame: the view may
    // still be the one running the action that asked for the close.
    this->removeView(top);
    if (focusInside || brls::Application::getCurrentFocus() == nullptr) focusDefault();
    markStage("animes5: loop");
}

void Shell::reloadTheme(const std::string& reopenSettings) {
    // Deferred: the caller is usually a row inside the view tree being
    // replaced, so the click has to finish before the rebuild.
    brls::sync([this, reopenSettings]() {
        for (auto* overlay : overlays) this->removeView(overlay);
        overlays.clear();
        // The old page/menu trees are being discarded: their focus state is
        // irrelevant now and must not be touched after they are freed.
        disabledUnderlying.clear();

        for (auto* page : pages) contentArea->removeView(page);
        pages.clear();
        this->removeView(menuBar);
        this->removeView(contentArea);
        this->removeView(hintBar);

        this->setBackgroundColor(nvg(currentScheme().background));

        menuBar = new MenuBar();
        this->addView(menuBar);

        contentArea = new brls::Box(brls::Axis::COLUMN);
        contentArea->setGrow(1.0f);
        contentArea->setWidthPercentage(100);
        this->addView(contentArea);

        hintBar = new HintBar();
        this->addView(hintBar);

        std::vector<std::string> titles;
        for (int i = 0; i < kPageCount; ++i) {
            titles.emplace_back(pageTitle(static_cast<Page>(i)));
        }
        menuBar->setTabs(titles, static_cast<int>(current));
        menuBar->setActivateCallback([this](int index) { showPage(static_cast<Page>(index)); });

        buildPages();
        showPage(current);
        focusDefault();

        if (!reopenSettings.empty()) openSettingsOverlay(this, reopenSettings);
    });
}

brls::View* Shell::getDefaultFocus() {
    const int index = static_cast<int>(current);
    if (index >= 0 && index < static_cast<int>(pages.size())) {
        if (auto* target = firstFocusable(pages[static_cast<size_t>(index)])) return target;
    }
    if (menuBar != nullptr) {
        if (auto* tab = menuBar->selectedTab()) return tab;
    }
    return brls::Box::getDefaultFocus();
}

void Shell::focusDefault() {
    if (!overlays.empty()) {
        // Never fall through to the page while an overlay is up: that is what
        // put the focus on a control hidden behind it.
        if (auto* target = overlays.back()->getDefaultFocus()) {
            brls::Application::giveFocus(target);
        } else {
            brls::Application::giveFocus(overlays.back());
        }
        return;
    }

    const int index = static_cast<int>(current);
    if (index >= 0 && index < static_cast<int>(pages.size())) {
        if (auto* target = firstFocusable(pages[static_cast<size_t>(index)])) {
            brls::Application::giveFocus(target);
            return;
        }
    }

    if (menuBar != nullptr) {
        if (auto* tab = menuBar->selectedTab()) {
            brls::Application::giveFocus(tab);
            return;
        }
        if (auto* target = firstFocusable(menuBar)) brls::Application::giveFocus(target);
    }
}

}  // namespace animes5
