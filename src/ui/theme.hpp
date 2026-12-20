// AnimeS5 - Material Design 3 theme.
//
// Generates a tonal palette from a seed colour and maps it onto the MD3 colour
// roles, so switching the seed in the settings re-themes the whole
// application the way MD3 intends.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace animes5 {

/// A colour in linear sRGB, 0..1 per channel.
struct Color {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;

    Color() = default;
    Color(float red, float green, float blue, float alpha = 1.0f)
        : r(red), g(green), b(blue), a(alpha) {}

    /// Packs to 0xAARRGGBB.
    unsigned int toArgb() const;
    /// "#RRGGBB" or "#AARRGGBB" when `withAlpha`.
    std::string toHex(bool withAlpha = false) const;
    static Color fromArgb(unsigned int argb);
    static Color fromHex(const std::string& hex);

    /// Linear interpolation, used for state layers and transitions.
    Color lerp(const Color& other, float t) const;
    /// Returns this colour with a different alpha.
    Color withAlpha(float alpha) const;
};

/// The MD3 colour roles the UI reads. Every role has a dark and a light value.
struct Md3Scheme {
    Color primary, onPrimary, primaryContainer, onPrimaryContainer;
    Color secondary, onSecondary, secondaryContainer, onSecondaryContainer;
    Color tertiary, onTertiary, tertiaryContainer, onTertiaryContainer;
    Color error, onError, errorContainer, onErrorContainer;
    Color background, onBackground;
    Color surface, onSurface, surfaceVariant, onSurfaceVariant;
    Color surfaceContainerLowest, surfaceContainerLow, surfaceContainer,
        surfaceContainerHigh, surfaceContainerHighest;
    Color outline, outlineVariant, scrim, shadow;
    Color inverseSurface, inverseOnSurface, inversePrimary;
};

/// The seed colours the settings page offers, as (id, label, hex).
std::vector<std::pair<std::string, std::pair<std::string, std::string>>> md3Seeds();

/// Builds a scheme from a seed colour. `dark` selects the tone mapping.
Md3Scheme buildScheme(const Color& seed, bool dark);

/// The scheme the current settings ask for.
Md3Scheme currentScheme();

/// Applies `scheme` to borealis's theme, so every built-in view follows it.
void applySchemeToBorealis(const Md3Scheme& scheme);

/// Re-reads the settings and re-applies the theme.
void refreshTheme();

/// The interface scale choices. borealis lays the UI out on a logical canvas
/// and scales it to the physical window (3840x2160 on the console's 4K
/// output); a smaller canvas therefore makes every text and control larger.
struct UiScaleOption {
    const char* id;
    const char* label;
    uint32_t width;
    uint32_t height;
};

const std::vector<UiScaleOption>& uiScaleOptions();
UiScaleOption currentUiScale();
/// Sets ORIGINAL_WINDOW_WIDTH/HEIGHT from the ui_scale setting. Call before
/// the window is created.
void applyUiScaleSetting();
/// Switches to `id` (saved to the settings) and updates the running window.
void changeUiScale(const std::string& id);

/// Typography, following the MD3 type scale.
namespace type {
constexpr float displayLarge = 57.0f;
constexpr float displayMedium = 45.0f;
constexpr float displaySmall = 36.0f;
constexpr float headlineLarge = 32.0f;
constexpr float headlineMedium = 28.0f;
constexpr float headlineSmall = 24.0f;
constexpr float titleLarge = 22.0f;
constexpr float titleMedium = 16.0f;
constexpr float titleSmall = 14.0f;
constexpr float bodyLarge = 16.0f;
constexpr float bodyMedium = 14.0f;
constexpr float bodySmall = 12.0f;
constexpr float labelLarge = 14.0f;
constexpr float labelMedium = 12.0f;
constexpr float labelSmall = 11.0f;
}  // namespace type

/// Shape and spacing, following the MD3 shape and layout scales.
namespace shape {
constexpr float cornerNone = 0.0f;
constexpr float cornerExtraSmall = 4.0f;
constexpr float cornerSmall = 8.0f;
constexpr float cornerMedium = 12.0f;
constexpr float cornerLarge = 16.0f;
constexpr float cornerExtraLarge = 28.0f;
/// The largest radius a compact control uses. It used to be "9999" (a pill,
/// which nanovg draws as an ellipse); the UI now uses rounded rectangles.
constexpr float cornerFull = 12.0f;
}  // namespace shape

namespace space {
constexpr float xxs = 4.0f;
constexpr float xs = 8.0f;
constexpr float sm = 12.0f;
constexpr float md = 16.0f;
constexpr float lg = 24.0f;
constexpr float xl = 32.0f;
constexpr float xxl = 48.0f;
}  // namespace space

/// Sizes used by the shell, at 1080p. The shell scales them to the output.
namespace layout {
/// Height of the primary menu bar.
constexpr float menuBarHeight = 80.0f;
/// Height of the button hint bar (including the rounded container).
constexpr float hintBarHeight = 92.0f;
/// Horizontal padding of the shell.
constexpr float sidePadding = 48.0f;
/// A cover card in a grid.
constexpr float cardWidth = 232.0f;
constexpr float cardHeight = 328.0f;
constexpr float cardGap = 24.0f;
}  // namespace layout

}  // namespace animes5
