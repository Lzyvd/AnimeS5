// AnimeS5 - shared overlay building blocks implementation.
#include "overlay_base.hpp"

#include <algorithm>
#include <cmath>
#include <memory>

#include <borealis/core/activity.hpp>
#include <borealis/core/application.hpp>
#include <borealis/core/ime.hpp>
#include <borealis/core/input.hpp>
#include <borealis/views/progress_spinner.hpp>
#include <borealis/views/scrolling_frame.hpp>
#include <nanovg.h>

#include "../core/logger.hpp"
#include "../core/util.hpp"
#include "shell.hpp"

namespace animes5 {

NVGcolor nvgColor(const Color& color) { return nvgRGBAf(color.r, color.g, color.b, color.a); }

namespace {

/// The first focusable view that is actually visible in the subtree. A
/// container that holds focusable children (a scrolling frame, for example)
/// yields to its content instead of swallowing the focus itself.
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

bool containsView(brls::View* root, brls::View* target) {
    for (brls::View* view = target; view != nullptr; view = view->getParent()) {
        if (view == root) return true;
    }
    return false;
}

void collectGridFocusables(brls::View* view, std::vector<brls::View*>& out) {
    if (view == nullptr || view->getVisibility() != brls::Visibility::VISIBLE) return;
    if (auto* box = dynamic_cast<brls::Box*>(view)) {
        for (auto* child : box->getChildren()) collectGridFocusables(child, out);
    }
    if (view->isFocusable()) out.push_back(view);
}

}  // namespace

GridBox::GridBox() : brls::Box(brls::Axis::COLUMN) {}

brls::View* GridBox::getNextFocus(brls::FocusDirection direction, brls::View* currentView) {
    if (direction != brls::FocusDirection::UP && direction != brls::FocusDirection::DOWN) {
        return brls::Box::getNextFocus(direction, currentView);
    }
    brls::View* focus = brls::Application::getCurrentFocus();
    if (focus == nullptr || !containsView(this, focus)) focus = currentView;
    if (focus == nullptr || !containsView(this, focus)) {
        return brls::Box::getNextFocus(direction, currentView);
    }

    const auto& children = this->getChildren();
    int rowIndex = -1;
    for (size_t i = 0; i < children.size(); ++i) {
        if (containsView(children[i], focus)) {
            rowIndex = static_cast<int>(i);
            break;
        }
    }
    if (rowIndex < 0) return brls::Box::getNextFocus(direction, currentView);

    const brls::Rect focusFrame = focus->getFrame();
    const float focusX = focusFrame.getMidX();
    const int step = direction == brls::FocusDirection::UP ? -1 : 1;
    for (int i = rowIndex + step; i >= 0 && i < static_cast<int>(children.size()); i += step) {
        brls::View* row = children[static_cast<size_t>(i)];
        if (row == nullptr || row->getVisibility() != brls::Visibility::VISIBLE) continue;
        std::vector<brls::View*> cells;
        collectGridFocusables(row, cells);
        if (cells.empty()) continue;
        brls::View* best = nullptr;
        float bestDistance = 1.0e30f;
        for (auto* cell : cells) {
            const brls::Rect frame = cell->getFrame();
            const float dx = std::fabs(frame.getMidX() - focusX);
            // When no control shares the column exactly, prefer the nearest
            // horizontal neighbour instead of the first one in the row.
            if (dx < bestDistance) {
                bestDistance = dx;
                best = cell;
            }
        }
        if (best != nullptr) return best;
    }
    return brls::Box::getNextFocus(direction, currentView);
}

Overlay::Overlay(const std::string& titleText) : brls::Box(brls::Axis::COLUMN) {
    this->setWidthPercentage(100);
    this->setHeightPercentage(100);
    // No full-screen background fill: the frame clear already painted the
    // theme background and the page layer below is hidden while an overlay is
    // open.

    auto* bar = new brls::Box(brls::Axis::ROW);
    titleBar = bar;
    bar->setWidthPercentage(100);
    bar->setHeight(layout::menuBarHeight);
    bar->setAlignItems(brls::AlignItems::CENTER);
    bar->setPadding(0, layout::sidePadding, 0, layout::sidePadding);

    titleLabel = new brls::Label();
    titleLabel->setText(titleText);
    titleLabel->setFontSize(type::headlineSmall);
    titleLabel->setTextColor(nvgColor(currentScheme().onSurface));
    titleLabel->setGrow(1.0f);
    bar->addView(titleLabel);
    this->addView(bar);

    body = new brls::Box(brls::Axis::COLUMN);
    body->setGrow(1.0f);
    body->setShrink(1.0f);
    body->setMinHeight(0.0f);
    body->setWidthPercentage(100);
    body->setPadding(space::lg, layout::sidePadding, space::md, layout::sidePadding);
    this->addView(body);

    auto* hints = new HintBar();
    hints->setHints({{brls::BUTTON_A, "确认"}, {brls::BUTTON_B, "返回"}});
    hintBar = hints;
    this->addView(hints);

    this->registerAction("返回", brls::BUTTON_B, [this](brls::View*) {
        if (onClose) onClose();
        return true;
    });

    this->setFocusable(true);
    this->setHideHighlight(true);
}

brls::View* Overlay::getDefaultFocus() {
    for (auto* child : body->getChildren()) {
        if (auto* found = firstFocusable(child)) return found;
    }
    // Nothing focusable yet: keep the focus on the overlay so B still closes it
    // instead of leaking input to the page underneath.
    return this;
}

void Overlay::setTitle(const std::string& title) { titleLabel->setText(title); }

void Overlay::setCloseCallback(std::function<void()> callback) { onClose = std::move(callback); }

void Overlay::setHints(const std::vector<std::pair<int, std::string>>& hints) {
    auto* bar = dynamic_cast<HintBar*>(hintBar);
    if (bar == nullptr) return;
    std::vector<ButtonHint> converted;
    converted.reserve(hints.size());
    for (const auto& item : hints) converted.push_back({item.first, item.second});
    bar->setHints(converted);
}

void Overlay::setChromeVisible(bool visible) {
    chromeVisible_ = visible;
    if (titleBar != nullptr) titleBar->setVisibility(visible ? brls::Visibility::VISIBLE
                                                             : brls::Visibility::GONE);
    if (hintBar != nullptr) hintBar->setVisibility(visible ? brls::Visibility::VISIBLE
                                                           : brls::Visibility::GONE);
    if (body != nullptr) {
        if (visible) {
            body->setPadding(space::lg, layout::sidePadding, space::md, layout::sidePadding);
        } else {
            body->setPadding(0, 0, 0, 0);
        }
    }
}

SettingRow::SettingRow(const std::string& title, const std::string& description,
                       std::function<void()> action)
    : brls::Box(brls::Axis::ROW) {
    this->setWidthPercentage(100);
    this->setAlignItems(brls::AlignItems::CENTER);
    this->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    this->setPadding(space::md, space::lg, space::md, space::lg);
    this->setMarginBottom(space::xs);
    this->setCornerRadius(shape::cornerLarge);
    this->setBackgroundColor(nvgColor(currentScheme().surfaceContainer));
    this->setFocusable(true);

    auto* left = new brls::Box(brls::Axis::COLUMN);
    // The text column takes whatever the value does not: without grow the
    // row's intrinsic sizing can squeeze it and wrap titles like "标准（100%）"
    // onto a second line.
    left->setGrow(1.0f);
    left->setShrink(1.0f);
    left->setMarginRight(space::sm);
    auto* titleLabel = new brls::Label();
    titleLabel->setText(title);
    titleLabel->setFontSize(type::titleMedium);
    titleLabel->setTextColor(nvgColor(currentScheme().onSurface));
    titleLabel->setSingleLine(true);
    left->addView(titleLabel);
    if (!description.empty()) {
        auto* descriptionLabel = new brls::Label();
        descriptionLabel->setText(description);
        descriptionLabel->setFontSize(type::bodySmall);
        descriptionLabel->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        descriptionLabel->setWidthPercentage(100);
        left->addView(descriptionLabel);
    }
    this->addView(left);

    valueLabel = new brls::Label();
    valueLabel->setFontSize(type::labelLarge);
    valueLabel->setTextColor(nvgColor(currentScheme().primary));
    valueLabel->setSingleLine(true);
    valueLabel->setMarginLeft(space::xs);
    this->addView(valueLabel);

    this->registerClickAction([action](brls::View*) {
        action();
        return true;
    });
}

void SettingRow::setValue(const std::string& value) { valueLabel->setText(value); }

brls::View* makeLoading(const std::string& text) {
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
    label->setText(text);
    label->setFontSize(type::bodyMedium);
    label->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
    label->setMarginTop(space::md);
    box->addView(label);
    return box;
}

namespace {

/// Removes the last UTF-8 code point of `text`.
void popLastCodePoint(std::string& text) {
    if (text.empty()) return;
    size_t pos = text.size() - 1;
    while (pos > 0 && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) --pos;
    text.erase(pos);
}

/// Keeps the tail of a long input visible in the single-line display.
std::string displayTail(const std::string& text, size_t maxCodePoints = 28) {
    if (utf8Length(text) <= maxCodePoints) return text;
    size_t pos = text.size();
    size_t count = 0;
    while (pos > 0 && count < maxCodePoints) {
        --pos;
        while (pos > 0 && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) --pos;
        ++count;
    }
    return "…" + text.substr(pos);
}

/// Geometry-driven navigation for the keyboard: moves the focus to the key
/// that is actually in the requested direction, so moving down from "r" lands
/// on "f" instead of jumping to the first key of the next row.
class KeyArea;

class KeyRow : public brls::Box {
public:
    explicit KeyRow(KeyArea* area);
    brls::View* getNextFocus(brls::FocusDirection direction, brls::View* currentView) override;

private:
    KeyArea* area_ = nullptr;
};

class KeyArea : public brls::Box {
public:
    KeyArea() : brls::Box(brls::Axis::COLUMN) {
        this->setAlignItems(brls::AlignItems::CENTER);
    }

    KeyRow* addRow() {
        auto* row = new KeyRow(this);
        this->addView(row);
        return row;
    }

    /// The visible focusable key that is nearest in `direction`, or nullptr.
    brls::View* nearest(brls::FocusDirection direction, brls::View* currentView) {
        if (currentView == nullptr) return nullptr;
        std::vector<brls::View*> keys;
        collect(this, keys);
        const brls::Rect current = currentView->getFrame();
        const float cx = current.getMidX();
        const float cy = current.getMidY();

        float minPrimary = 1e30f;
        struct Candidate {
            brls::View* view;
            float primary;
            float secondary;
        };
        std::vector<Candidate> candidates;
        for (auto* key : keys) {
            if (key == currentView) continue;
            const brls::Rect frame = key->getFrame();
            const float dx = frame.getMidX() - cx;
            const float dy = frame.getMidY() - cy;
            float primary = 0.0f;
            float secondary = 0.0f;
            bool ahead = false;
            switch (direction) {
                case brls::FocusDirection::UP:
                    ahead = dy < -2.0f;
                    primary = -dy;
                    secondary = std::fabs(dx);
                    break;
                case brls::FocusDirection::DOWN:
                    ahead = dy > 2.0f;
                    primary = dy;
                    secondary = std::fabs(dx);
                    break;
                case brls::FocusDirection::LEFT:
                    ahead = dx < -2.0f;
                    primary = -dx;
                    secondary = std::fabs(dy);
                    break;
                case brls::FocusDirection::RIGHT:
                    ahead = dx > 2.0f;
                    primary = dx;
                    secondary = std::fabs(dy);
                    break;
            }
            if (!ahead) continue;
            if (primary < minPrimary) minPrimary = primary;
            candidates.push_back({key, primary, secondary});
        }
        if (candidates.empty()) return nullptr;

        // Stay within the nearest row/column band, then pick the closest in
        // the cross direction so columns line up.
        brls::View* best = nullptr;
        float bestPrimary = 0.0f;
        float bestSecondary = 1e30f;
        for (const auto& candidate : candidates) {
            if (candidate.primary > minPrimary * 1.6f + 8.0f) continue;
            if (candidate.secondary < bestSecondary - 0.5f ||
                (std::fabs(candidate.secondary - bestSecondary) <= 0.5f &&
                 candidate.primary < bestPrimary)) {
                best = candidate.view;
                bestPrimary = candidate.primary;
                bestSecondary = candidate.secondary;
            }
        }
        return best != nullptr ? best : candidates.front().view;
    }

private:
    static void collect(brls::View* view, std::vector<brls::View*>& keys) {
        if (view == nullptr || view->getVisibility() != brls::Visibility::VISIBLE) return;
        if (auto* box = dynamic_cast<brls::Box*>(view)) {
            for (auto* child : box->getChildren()) collect(child, keys);
        }
        if (view->isFocusable()) keys.push_back(view);
    }
};

KeyRow::KeyRow(KeyArea* area) : brls::Box(brls::Axis::ROW), area_(area) {
    this->setAlignItems(brls::AlignItems::CENTER);
    this->setJustifyContent(brls::JustifyContent::CENTER);
    this->setMarginBottom(space::xxs);
}

brls::View* KeyRow::getNextFocus(brls::FocusDirection direction, brls::View* currentView) {
    if (area_ != nullptr) {
        if (auto* target = area_->nearest(direction, currentView)) return target;
    }
    return brls::Box::getNextFocus(direction, currentView);
}

/// An in-application keyboard: letter / symbol grids, quick Chinese words and
/// a text field, all driven by the controller. It replaces the console's
/// system dialog, which a title cannot safely open (its imports are unbound).
class KeyboardActivity : public brls::Activity {
public:
    KeyboardActivity(std::string title, std::string hint, std::string initial, int maxLength,
                     std::function<void(const std::string&)> onDone)
        : title_(std::move(title)), hint_(std::move(hint)), text_(std::move(initial)),
          maxLength_(maxLength > 0 ? maxLength : 256), onDone_(std::move(onDone)) {
        while (utf8Length(text_) > static_cast<size_t>(maxLength_)) popLastCodePoint(text_);
    }

    brls::View* createContentView() override {
        const Md3Scheme scheme = currentScheme();
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setWidthPercentage(100);
        root->setHeightPercentage(100);
        root->setBackgroundColor(nvgColor(scheme.background));

        // Title bar.
        auto* bar = new brls::Box(brls::Axis::ROW);
        bar->setWidthPercentage(100);
        bar->setHeight(layout::menuBarHeight);
        bar->setAlignItems(brls::AlignItems::CENTER);
        bar->setPadding(0, layout::sidePadding, 0, layout::sidePadding);

        auto* title = new brls::Label();
        title->setText(title_);
        title->setFontSize(type::headlineSmall);
        title->setTextColor(nvgColor(scheme.onSurface));
        bar->addView(title);

        if (!hint_.empty()) {
            auto* hint = new brls::Label();
            hint->setText("· " + hint_);
            hint->setFontSize(type::bodyMedium);
            hint->setTextColor(nvgColor(scheme.onSurfaceVariant));
            hint->setMarginLeft(space::sm);
            bar->addView(hint);
        }
        root->addView(bar);

        // The keyboard scrolls as a whole: at the 150-200% UI scales its
        // rows are taller than the screen.
        auto* keyboardScroller = new brls::ScrollingFrame();
        keyboardScroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
        keyboardScroller->setGrow(1.0f);
        keyboardScroller->setWidthPercentage(100);
        auto* body = new brls::Box(brls::Axis::COLUMN);
        body->setWidthPercentage(100);
        body->setAlignItems(brls::AlignItems::CENTER);
        body->setPadding(space::xs, layout::sidePadding, space::md, layout::sidePadding);
        keyboardScroller->setContentView(body);
        root->addView(keyboardScroller);

        // The text being edited.
        const float logicalW = static_cast<float>(brls::Application::ORIGINAL_WINDOW_WIDTH);
        const float fieldWidth =
            std::max(320.0f, std::min(1100.0f, logicalW - 2.0f * layout::sidePadding));
        auto* field = new brls::Box(brls::Axis::ROW);
        field->setWidth(fieldWidth);
        field->setHeight(64.0f);
        field->setPadding(space::xs, space::lg, space::xs, space::lg);
        field->setAlignItems(brls::AlignItems::CENTER);
        field->setCornerRadius(shape::cornerMedium);
        field->setBackgroundColor(nvgColor(scheme.surfaceContainerHighest));
        field->setMarginBottom(space::sm);

        textLabel_ = new brls::Label();
        textLabel_->setFontSize(type::titleLarge);
        field->addView(textLabel_);
        body->addView(field);

        // Quick Chinese words: a controller has no phonetic keyboard, so the
        // common tags and words are one press away.
        auto* wordsLabel = new brls::Label();
        wordsLabel->setText("快捷词");
        wordsLabel->setFontSize(type::bodySmall);
        wordsLabel->setTextColor(nvgColor(scheme.onSurfaceVariant));
        wordsLabel->setMarginBottom(space::xxs);
        body->addView(wordsLabel);
        wordsArea_ = new KeyArea();
        body->addView(wordsArea_);
        addWordRow(wordsArea_, {"日本", "恋爱", "奇幻", "校园", "日常", "喜剧", "热血", "悬疑", "科幻", "战斗"});
        addWordRow(wordsArea_, {"治愈", "音乐", "运动", "百合", "异世界", "原创", "漫画改", "轻改", "机战", "冒险"});

        // Grids: letters and symbols; only one is visible at a time.
        groupAbc_ = buildLetterGrid();
        groupSym_ = buildSymbolGrid();
        groupSym_->setVisibility(brls::Visibility::GONE);
        body->addView(groupAbc_);
        body->addView(groupSym_);

        // Confirm / cancel.
        auto* actionsArea = new KeyArea();
        actionsArea->setMarginTop(space::sm);
        KeyRow* actions = actionsArea->addRow();

        auto* cancel = makeKey("取消", 180.0f, 56.0f, [this]() { close(false); }, false, true);
        cancel->setMarginRight(space::md);
        actions->addView(cancel);

        auto* confirm = makeKey("确定", 180.0f, 56.0f, [this]() { close(true); }, true, true);
        actions->addView(confirm);
        body->addView(actionsArea);

        // Start on the first character key (not on a quick word).
        if (groupAbc_ != nullptr && !groupAbc_->getChildren().empty()) {
            if (auto* firstRow = dynamic_cast<brls::Box*>(groupAbc_->getChildren().front())) {
                for (auto* child : firstRow->getChildren()) {
                    if (child->isFocusable()) {
                        root->setLastFocusedView(child);
                        break;
                    }
                }
            }
        }

        root->registerAction("删除", brls::BUTTON_Y, [this](brls::View*) {
            backspace();
            return true;
        });
        root->registerAction("清空", brls::BUTTON_X, [this](brls::View*) {
            text_.clear();
            updateText();
            return true;
        });
        root->registerAction("取消", brls::BUTTON_B, [this](brls::View*) {
            close(false);
            return true;
        });

        auto* hints = new HintBar();
        hints->setHints({{brls::BUTTON_A, "选择"}, {brls::BUTTON_B, "取消"},
                         {brls::BUTTON_X, "清空"}, {brls::BUTTON_Y, "删除"}});
        root->addView(hints);

        updateText();
        return root;
    }

private:
    std::string title_;
    std::string hint_;
    std::string text_;
    int maxLength_;
    std::function<void(const std::string&)> onDone_;
    bool closed_ = false;
    bool upper_ = false;

    brls::Label* textLabel_ = nullptr;
    KeyArea* groupAbc_ = nullptr;
    KeyArea* groupSym_ = nullptr;
    KeyArea* wordsArea_ = nullptr;
    std::vector<std::pair<std::string, brls::Label*>> letterLabels_;
    brls::Label* caseLabel_ = nullptr;

    void updateText() {
        if (textLabel_ == nullptr) return;
        const Md3Scheme scheme = currentScheme();
        if (text_.empty()) {
            textLabel_->setText("请输入内容...");
            textLabel_->setTextColor(nvgColor(scheme.onSurfaceVariant));
        } else {
            textLabel_->setText(displayTail(text_) + "|");
            textLabel_->setTextColor(nvgColor(scheme.onSurface));
        }
    }

    void append(const std::string& value) {
        if (closed_ || value.empty()) return;
        if (utf8Length(text_) + utf8Length(value) > static_cast<size_t>(maxLength_)) return;
        text_ += value;
        updateText();
    }

    void backspace() {
        if (closed_ || text_.empty()) return;
        popLastCodePoint(text_);
        updateText();
    }

    void close(bool submit) {
        if (closed_) return;
        closed_ = true;
        auto callback = onDone_;
        const std::string result = text_;
        brls::Application::popActivity(brls::TransitionAnimation::NONE,
                                       [callback, result, submit]() {
                                           if (submit && callback) callback(result);
                                       });
    }

    brls::Box* makeKeyWithLabel(const std::string& label, float width, float height,
                                std::function<void()> action, bool primary, bool filled,
                                brls::Label** labelOut = nullptr) {
        const Md3Scheme scheme = currentScheme();
        auto* key = new brls::Box(brls::Axis::ROW);
        if (width > 0.0f) {
            key->setWidth(width);
        } else {
            key->setPadding(0, space::md, 0, space::md);
        }
        key->setHeight(height);
        key->setMarginRight(6.0f);
        key->setMarginBottom(6.0f);
        key->setAlignItems(brls::AlignItems::CENTER);
        key->setJustifyContent(brls::JustifyContent::CENTER);
        key->setCornerRadius(shape::cornerMedium);
        if (primary) {
            key->setBackgroundColor(nvgColor(scheme.primary));
        } else if (filled) {
            key->setBackgroundColor(nvgColor(scheme.surfaceContainerHigh));
        } else {
            key->setBackgroundColor(nvgColor(scheme.secondaryContainer));
        }
        key->setFocusable(true);

        auto* text = new brls::Label();
        text->setText(label);
        text->setFontSize(type::titleLarge);
        text->setTextColor(nvgColor(primary ? scheme.onPrimary
                                            : (filled ? scheme.onSurface : scheme.onSecondaryContainer)));
        key->addView(text);
        if (labelOut != nullptr) *labelOut = text;
        key->registerClickAction([action](brls::View*) {
            action();
            return true;
        });
        return key;
    }

    brls::Box* makeKey(const std::string& label, float width, float height,
                       std::function<void()> action, bool primary = false, bool filled = true) {
        return makeKeyWithLabel(label, width, height, std::move(action), primary, filled, nullptr);
    }

    void addWordRow(KeyArea* parent, const std::vector<std::string>& words) {
        KeyRow* row = parent->addRow();
        for (const auto& word : words) {
            const std::string value = word;
            brls::Label* label = nullptr;
            auto* key = makeKeyWithLabel(word, 0.0f, 44.0f, [this, value]() { append(value); },
                                         false, false, &label);
            // Word keys use the body size so the 20 chips fit one screen.
            if (label != nullptr) label->setFontSize(type::bodyLarge);
            row->addView(key);
        }
    }

    KeyRow* addCharRow(KeyArea* grid, const std::string& chars) {
        KeyRow* row = grid->addRow();
        for (char c : chars) {
            const std::string base(1, c);
            const bool letter = (c >= 'a' && c <= 'z');
            brls::Label* label = nullptr;
            auto* key = makeKeyWithLabel(base, 64.0f, 52.0f,
                                         [this, base, letter]() {
                                             if (!letter) {
                                                 append(base);
                                                 return;
                                             }
                                             std::string value = base;
                                             if (upper_) value[0] = static_cast<char>(value[0] - 'a' + 'A');
                                             append(value);
                                         },
                                         false, true, &label);
            if (letter && label != nullptr) letterLabels_.emplace_back(base, label);
            row->addView(key);
        }
        return row;
    }

    void refreshCase() {
        for (auto& entry : letterLabels_) {
            std::string label = entry.first;
            if (upper_) label[0] = static_cast<char>(label[0] - 'a' + 'A');
            entry.second->setText(label);
        }
        if (caseLabel_ != nullptr) caseLabel_->setText(upper_ ? "小写" : "大写");
    }

    KeyArea* buildLetterGrid() {
        auto* grid = new KeyArea();
        addCharRow(grid, "1234567890");
        addCharRow(grid, "qwertyuiop");
        addCharRow(grid, "asdfghjkl");
        addCharRow(grid, "zxcvbnm");

        KeyRow* row = grid->addRow();
        auto* caseKey = makeKeyWithLabel("大写", 112.0f, 52.0f,
                                         [this]() {
                                             upper_ = !upper_;
                                             refreshCase();
                                         },
                                         false, true, &caseLabel_);
        row->addView(caseKey);
        row->addView(makeKey("空格", 260.0f, 52.0f, [this]() { append(" "); }));
        row->addView(makeKey("删除", 160.0f, 52.0f, [this]() { backspace(); }));
        row->addView(makeKey("清空", 160.0f, 52.0f, [this]() {
            text_.clear();
            updateText();
        }));
        row->addView(makeKey("#+=", 160.0f, 52.0f, [this]() { showSymbols(true); }, false, false));
        return grid;
    }

    KeyArea* buildSymbolGrid() {
        auto* grid = new KeyArea();
        addCharRow(grid, "!@#$%^&*()");
        addCharRow(grid, "-_=+[]{};:");
        addCharRow(grid, "'\",./\\|<>");

        KeyRow* row = grid->addRow();
        row->addView(makeKey("ABC", 160.0f, 52.0f, [this]() { showSymbols(false); }, false, false));
        row->addView(makeKey("空格", 260.0f, 52.0f, [this]() { append(" "); }));
        row->addView(makeKey("删除", 160.0f, 52.0f, [this]() { backspace(); }));
        row->addView(makeKey("清空", 160.0f, 52.0f, [this]() {
            text_.clear();
            updateText();
        }));
        return grid;
    }

    void showSymbols(bool symbols) {
        if (groupAbc_ == nullptr || groupSym_ == nullptr) return;
        groupAbc_->setVisibility(symbols ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
        groupSym_->setVisibility(symbols ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
        // The focused key just disappeared: move the focus to the first key
        // of the grid that is now showing.
        brls::View* target = nullptr;
        KeyArea* shown = symbols ? groupSym_ : groupAbc_;
        for (auto* row : shown->getChildren()) {
            auto* rowBox = dynamic_cast<brls::Box*>(row);
            if (rowBox == nullptr || rowBox->getChildren().empty()) continue;
            for (auto* child : rowBox->getChildren()) {
                if (child->isFocusable()) {
                    target = child;
                    break;
                }
            }
            if (target != nullptr) break;
        }
        if (target != nullptr) brls::Application::giveFocus(target);
    }
};

}  // namespace

void promptText(const std::string& title, const std::string& initial,
                const std::function<void(const std::string&)>& onDone, const std::string& hint,
                int maxLength) {
    // Prefer the console's own keyboard: it offers Chinese input and system
    // dictation. The on-screen keyboard stays as the fallback for platforms
    // where the system dialog cannot open.
    Logger::instance().info("keyboard", "open text prompt: " + title);
    if (brls::ImeManager* ime = brls::Application::getImeManager()) {
        const bool opened = ime->openForText(
            [onDone](const std::string& text) {
                Logger::instance().info("keyboard", "text prompt submitted");
                if (onDone) onDone(text);
            },
            title, hint, maxLength, initial, brls::KEYBOARD_DISABLE_NONE);
        if (opened) return;
        Logger::instance().warn("keyboard", "system input unavailable; using on-screen keyboard");
    }
    brls::Application::pushActivity(new KeyboardActivity(title, hint, initial, maxLength, onDone));
}

namespace {

/// A full-screen single-choice list. It lives in its own activity, so it can
/// hold any number of options (borealis dialogs stop at three buttons) and
/// input can never wander into the screen underneath.
class PickerActivity : public brls::Activity {
public:
    PickerActivity(std::string title, std::vector<std::string> labels,
                   std::vector<std::string> values, std::string currentValue,
                   std::function<void(const std::string&)> onPick)
        : title_(std::move(title)), labels_(std::move(labels)), values_(std::move(values)),
          current_(std::move(currentValue)), onPick_(std::move(onPick)) {}

    brls::View* createContentView() override {
        auto* root = new brls::Box(brls::Axis::COLUMN);
        root->setWidthPercentage(100);
        root->setHeightPercentage(100);
        root->setBackgroundColor(nvgColor(currentScheme().background));

        auto* bar = new brls::Box(brls::Axis::ROW);
        bar->setWidthPercentage(100);
        bar->setHeight(layout::menuBarHeight);
        bar->setAlignItems(brls::AlignItems::CENTER);
        bar->setPadding(0, layout::sidePadding, 0, layout::sidePadding);

        auto* title = new brls::Label();
        title->setText(title_);
        title->setFontSize(type::headlineSmall);
        title->setTextColor(nvgColor(currentScheme().onSurface));
        bar->addView(title);
        root->addView(bar);

        auto* body = new brls::Box(brls::Axis::COLUMN);
        body->setGrow(1.0f);
        body->setWidthPercentage(100);
        body->setPadding(space::lg, layout::sidePadding, space::md, layout::sidePadding);
        root->addView(body);

        auto* scroller = new brls::ScrollingFrame();
        scroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
        scroller->setGrow(1.0f);
        scroller->setWidthPercentage(100);
        auto* list = new brls::Box(brls::Axis::COLUMN);
        list->setWidthPercentage(100);

        brls::View* selectedRow = nullptr;
        for (size_t i = 0; i < labels_.size(); ++i) {
            const std::string value = i < values_.size() ? values_[i] : labels_[i];
            const bool selected = value == current_;
            auto* row = new SettingRow(labels_[i], selected ? "当前选项" : "", []() {});
            row->setValue(selected ? "✓" : "");
            const std::string picked = value;
            row->registerClickAction([this, picked](brls::View*) {
                auto callback = onPick_;
                const std::string chosen = picked;
                brls::Application::popActivity(brls::TransitionAnimation::NONE,
                                               [callback, chosen]() {
                                                   if (callback) callback(chosen);
                                               });
                return true;
            });
            if (selected && selectedRow == nullptr) selectedRow = row;
            list->addView(row);
        }
        if (selectedRow != nullptr) list->setLastFocusedView(selectedRow);

        scroller->setContentView(list);
        body->addView(scroller);

        root->registerAction("返回", brls::BUTTON_B, [](brls::View*) {
            brls::Application::popActivity(brls::TransitionAnimation::NONE);
            return true;
        });

        auto* hints = new HintBar();
        hints->setHints({{brls::BUTTON_A, "选择"}, {brls::BUTTON_B, "返回"}});
        root->addView(hints);
        return root;
    }

private:
    std::string title_;
    std::vector<std::string> labels_;
    std::vector<std::string> values_;
    std::string current_;
    std::function<void(const std::string&)> onPick_;
};

}  // namespace

void pickValue(const std::string& title, const std::vector<std::string>& labels,
               const std::vector<std::string>& values, const std::string& currentValue,
               const std::function<void(const std::string&)>& onPick) {
    if (labels.empty()) return;
    brls::Application::pushActivity(
        new PickerActivity(title, labels, values, currentValue, onPick));
}

}  // namespace animes5
