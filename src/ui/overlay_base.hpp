// AnimeS5 - shared building blocks for the overlays.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include <borealis/core/box.hpp>
#include <borealis/views/label.hpp>

#include "theme.hpp"

namespace animes5 {

/// Converts an MD3 colour to the nanovg colour borealis draws with.
NVGcolor nvgColor(const Color& color);

/// A full-screen overlay with a title bar, a content area and a back hint.
class Overlay : public brls::Box {
public:
    explicit Overlay(const std::string& title);

    brls::Box* content() { return body; }
    void setTitle(const std::string& title);
    void setCloseCallback(std::function<void()> callback);

    /// Replaces the hint bar contents. `button` is a borealis controller button.
    void setHints(const std::vector<std::pair<int, std::string>>& hints);

    /// Immersive mode: hide the title bar and hint bar and remove the body
    /// padding, so content (the video of the player) fills the whole screen.
    void setChromeVisible(bool visible);
    bool chromeVisible() const { return chromeVisible_; }

    /// Focus lands on the first visible control of the body, or on the overlay
    /// itself while its content is still loading, so the back action always
    /// responds even before anything focusable exists.
    brls::View* getDefaultFocus() override;

private:
    brls::Label* titleLabel = nullptr;
    brls::Box* titleBar = nullptr;
    brls::Box* body = nullptr;
    brls::View* hintBar = nullptr;
    bool chromeVisible_ = true;
    std::function<void()> onClose;
};

/// A column of rows whose vertical navigation keeps the current column by
/// geometry. Up/Down from a card or an episode moves to the control closest to
/// the same horizontal position in the neighbouring row instead of snapping
/// to the first item.
class GridBox : public brls::Box {
public:
    GridBox();
    brls::View* getNextFocus(brls::FocusDirection direction, brls::View* currentView) override;
};

/// A labelled settings row with a value on the right.
class SettingRow : public brls::Box {
public:
    SettingRow(const std::string& title, const std::string& description,
               std::function<void()> action);

    void setValue(const std::string& value);

private:
    brls::Label* valueLabel = nullptr;
};

/// A centred spinner with a caption.
brls::View* makeLoading(const std::string& text = "加载中…");

/// Shows a single-choice dialog and reports the picked value.
void pickValue(const std::string& title, const std::vector<std::string>& labels,
               const std::vector<std::string>& values, const std::string& currentValue,
               const std::function<void(const std::string&)>& onPick);

/// Opens the on-screen keyboard and reports what was entered. `initial` is
/// pre-filled; `onDone` is not called when the user cancels.
void promptText(const std::string& title, const std::string& initial,
                const std::function<void(const std::string&)>& onDone,
                const std::string& hint = "", int maxLength = 256);

}  // namespace animes5
