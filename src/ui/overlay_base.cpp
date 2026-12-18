// AnimeS5 - shared overlay building blocks implementation.
#include "overlay_base.hpp"

#include <borealis/core/activity.hpp>
#include <borealis/core/application.hpp>
#include <borealis/core/ime.hpp>
#include <borealis/core/input.hpp>
#include <borealis/views/progress_spinner.hpp>
#include <borealis/views/scrolling_frame.hpp>
#include <nanovg.h>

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

}  // namespace

Overlay::Overlay(const std::string& titleText) : brls::Box(brls::Axis::COLUMN) {
    this->setWidthPercentage(100);
    this->setHeightPercentage(100);
    this->setBackgroundColor(nvgColor(currentScheme().background));

    auto* bar = new brls::Box(brls::Axis::ROW);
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
    body->setWidthPercentage(100);
    body->setPadding(space::lg, layout::sidePadding, space::md, layout::sidePadding);
    this->addView(body);

    auto* hints = new HintBar();
    hints->setHints({{brls::BUTTON_A, "确认"}, {brls::BUTTON_B, "返回"}});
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
    auto* titleLabel = new brls::Label();
    titleLabel->setText(title);
    titleLabel->setFontSize(type::titleMedium);
    titleLabel->setTextColor(nvgColor(currentScheme().onSurface));
    left->addView(titleLabel);
    if (!description.empty()) {
        auto* descriptionLabel = new brls::Label();
        descriptionLabel->setText(description);
        descriptionLabel->setFontSize(type::bodySmall);
        descriptionLabel->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        left->addView(descriptionLabel);
    }
    this->addView(left);

    valueLabel = new brls::Label();
    valueLabel->setFontSize(type::labelLarge);
    valueLabel->setTextColor(nvgColor(currentScheme().primary));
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

void promptText(const std::string& title, const std::string& initial,
                const std::function<void(const std::string&)>& onDone, const std::string& hint,
                int maxLength) {
    brls::ImeManager* ime = brls::Application::getImeManager();
    if (ime == nullptr) {
        // No IME on this platform: report the initial value so a caller never
        // waits for a callback that cannot arrive.
        onDone(initial);
        return;
    }
    ime->openForText([onDone](const std::string& text) { onDone(text); }, title, hint, maxLength,
                     initial, brls::KEYBOARD_DISABLE_NONE);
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
