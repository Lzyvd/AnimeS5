// AnimeS5 - shared overlay building blocks implementation.
#include "overlay_base.hpp"

#include <borealis/core/application.hpp>
#include <borealis/core/ime.hpp>
#include <borealis/core/input.hpp>
#include <borealis/views/dialog.hpp>
#include <borealis/views/progress_spinner.hpp>
#include <nanovg.h>

#include "shell.hpp"

namespace animes5 {

NVGcolor nvgColor(const Color& color) { return nvgRGBAf(color.r, color.g, color.b, color.a); }

namespace {

/// The first focusable view that is actually visible in the subtree.
brls::View* firstFocusable(brls::View* view) {
    if (view == nullptr) return nullptr;
    if (view->getVisibility() != brls::Visibility::VISIBLE) return nullptr;
    if (view->isFocusable()) return view;
    if (auto* box = dynamic_cast<brls::Box*>(view)) {
        for (auto* child : box->getChildren()) {
            if (auto* found = firstFocusable(child)) return found;
        }
    }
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

void pickValue(const std::string& title, const std::vector<std::string>& labels,
               const std::vector<std::string>& values, const std::string& currentValue,
               const std::function<void(const std::string&)>& onPick) {
    auto* dialog = new brls::Dialog(title);
    for (size_t i = 0; i < labels.size(); ++i) {
        const std::string value = i < values.size() ? values[i] : labels[i];
        dialog->addButton(labels[i] + (value == currentValue ? "  ✓" : ""),
                          [onPick, value]() { onPick(value); });
    }
    dialog->addButton("取消", []() {});
    dialog->open();
}

}  // namespace animes5
