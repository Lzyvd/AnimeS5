// AnimeS5 - Material Design 3 theme implementation.
#include "theme.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>

#include <borealis/core/application.hpp>
#include <borealis/core/theme.hpp>
#include <nanovg.h>

#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"

namespace animes5 {
namespace {

/// HSL, the space the tonal palette is generated in.
struct Hsl {
    float h = 0.0f;  ///< degrees, 0..360
    float s = 0.0f;  ///< 0..1
    float l = 0.0f;  ///< 0..1
};

Hsl toHsl(const Color& color) {
    const float max = std::max({color.r, color.g, color.b});
    const float min = std::min({color.r, color.g, color.b});
    Hsl out;
    out.l = (max + min) * 0.5f;
    if (max == min) {
        out.h = 0.0f;
        out.s = 0.0f;
        return out;
    }
    const float delta = max - min;
    out.s = out.l > 0.5f ? delta / (2.0f - max - min) : delta / (max + min);
    if (max == color.r) {
        out.h = (color.g - color.b) / delta + (color.g < color.b ? 6.0f : 0.0f);
    } else if (max == color.g) {
        out.h = (color.b - color.r) / delta + 2.0f;
    } else {
        out.h = (color.r - color.g) / delta + 4.0f;
    }
    out.h *= 60.0f;
    return out;
}

float hueToChannel(float p, float q, float t) {
    if (t < 0.0f) t += 1.0f;
    if (t > 1.0f) t -= 1.0f;
    if (t < 1.0f / 6.0f) return p + (q - p) * 6.0f * t;
    if (t < 1.0f / 2.0f) return q;
    if (t < 2.0f / 3.0f) return p + (q - p) * (2.0f / 3.0f - t) * 6.0f;
    return p;
}

Color fromHsl(const Hsl& hsl) {
    if (hsl.s <= 0.0f) return Color(hsl.l, hsl.l, hsl.l);
    const float q = hsl.l < 0.5f ? hsl.l * (1.0f + hsl.s) : hsl.l + hsl.s - hsl.l * hsl.s;
    const float p = 2.0f * hsl.l - q;
    const float h = hsl.h / 360.0f;
    return Color(hueToChannel(p, q, h + 1.0f / 3.0f), hueToChannel(p, q, h),
                 hueToChannel(p, q, h - 1.0f / 3.0f));
}

/// A tonal palette: one hue and chroma, sampled at MD3's tone steps.
///
/// MD3 defines a tone as perceptual lightness, 0 (black) to 100 (white).
/// This uses the sRGB lightness of HSL, which tracks it closely enough for a
/// UI palette while staying cheap to compute on a console.
struct TonalPalette {
    float hue = 0.0f;
    float chroma = 0.0f;

    Color tone(float t) const {
        const float lightness = std::clamp(t / 100.0f, 0.0f, 1.0f);
        // Chroma peaks in the mid tones and falls off towards black and white,
        // which is what keeps the extremes from looking oversaturated.
        float saturation = chroma;
        if (t < 20.0f || t > 90.0f) saturation *= 0.6f;
        if (t <= 5.0f || t >= 97.0f) saturation *= 0.3f;
        Hsl hsl;
        hsl.h = hue;
        hsl.s = std::clamp(saturation, 0.0f, 1.0f);
        hsl.l = lightness;
        return fromHsl(hsl);
    }
};

TonalPalette paletteFromSeed(const Color& seed, float chroma) {
    TonalPalette palette;
    const Hsl hsl = toHsl(seed);
    palette.hue = hsl.h;
    // A near-grey seed keeps its own chroma so a neutral theme stays neutral.
    palette.chroma = hsl.s < 0.05f ? hsl.s : std::max(hsl.s, 0.35f) * chroma;
    return palette;
}

NVGcolor toNvg(const Color& color) {
    return nvgRGBAf(color.r, color.g, color.b, color.a);
}

}  // namespace

// ------------------------------------------------------------------ Color ---

unsigned int Color::toArgb() const {
    auto channel = [](float value) {
        return static_cast<unsigned int>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
    };
    return (channel(a) << 24) | (channel(r) << 16) | (channel(g) << 8) | channel(b);
}

std::string Color::toHex(bool withAlpha) const {
    char buffer[16];
    if (withAlpha) {
        std::snprintf(buffer, sizeof(buffer), "#%08X", toArgb());
    } else {
        std::snprintf(buffer, sizeof(buffer), "#%06X", toArgb() & 0x00FFFFFF);
    }
    return buffer;
}

Color Color::fromArgb(unsigned int argb) {
    return Color(((argb >> 16) & 0xFF) / 255.0f, ((argb >> 8) & 0xFF) / 255.0f,
                 (argb & 0xFF) / 255.0f, ((argb >> 24) & 0xFF) / 255.0f);
}

Color Color::fromHex(const std::string& hex) {
    std::string value = hex;
    if (!value.empty() && value[0] == '#') value = value.substr(1);
    if (value.size() == 6) value = "FF" + value;
    if (value.size() != 8) return Color(0, 0, 0, 1);
    try {
        return fromArgb(static_cast<unsigned int>(std::stoul(value, nullptr, 16)));
    } catch (const std::exception&) {
        return Color(0, 0, 0, 1);
    }
}

Color Color::lerp(const Color& other, float t) const {
    const float k = std::clamp(t, 0.0f, 1.0f);
    return Color(r + (other.r - r) * k, g + (other.g - g) * k, b + (other.b - b) * k,
                 a + (other.a - a) * k);
}

Color Color::withAlpha(float alpha) const { return Color(r, g, b, alpha); }

// ----------------------------------------------------------------- scheme ---

std::vector<std::pair<std::string, std::pair<std::string, std::string>>> md3Seeds() {
    return {
        {"violet", {"堇紫", "#6750A4"}},
        {"blue", {"晴蓝", "#1B6EF3"}},
        {"teal", {"青碧", "#006874"}},
        {"green", {"竹青", "#2E6B3E"}},
        {"amber", {"琥珀", "#8B5000"}},
        {"rose", {"绯红", "#B3305A"}},
        {"slate", {"石板", "#5B6270"}},
    };
}

Md3Scheme buildScheme(const Color& seed, bool dark) {
    const TonalPalette primary = paletteFromSeed(seed, 1.0f);
    const TonalPalette secondary = paletteFromSeed(seed, 0.45f);
    // The tertiary palette sits 60 degrees round the hue wheel, which is what
    // gives MD3 its accent contrast.
    Hsl tertiaryHsl = toHsl(seed);
    tertiaryHsl.h = std::fmod(tertiaryHsl.h + 60.0f, 360.0f);
    const TonalPalette tertiary = paletteFromSeed(fromHsl(tertiaryHsl), 0.7f);
    const TonalPalette error = paletteFromSeed(Color::fromHex("#B3261E"), 1.0f);
    const TonalPalette neutral = paletteFromSeed(seed, 0.06f);
    const TonalPalette neutralVariant = paletteFromSeed(seed, 0.16f);

    Md3Scheme scheme;
    if (dark) {
        // The dark mapping: accents are light, containers are dark and saturated.
        scheme.primary = primary.tone(80);
        scheme.onPrimary = primary.tone(20);
        scheme.primaryContainer = primary.tone(30);
        scheme.onPrimaryContainer = primary.tone(90);

        scheme.secondary = secondary.tone(80);
        scheme.onSecondary = secondary.tone(20);
        scheme.secondaryContainer = secondary.tone(30);
        scheme.onSecondaryContainer = secondary.tone(90);

        scheme.tertiary = tertiary.tone(80);
        scheme.onTertiary = tertiary.tone(20);
        scheme.tertiaryContainer = tertiary.tone(30);
        scheme.onTertiaryContainer = tertiary.tone(90);

        scheme.error = error.tone(80);
        scheme.onError = error.tone(20);
        scheme.errorContainer = error.tone(30);
        scheme.onErrorContainer = error.tone(90);

        scheme.background = neutral.tone(6);
        scheme.onBackground = neutral.tone(90);
        scheme.surface = neutral.tone(6);
        scheme.onSurface = neutral.tone(90);
        scheme.surfaceVariant = neutralVariant.tone(30);
        scheme.onSurfaceVariant = neutralVariant.tone(80);

        scheme.surfaceContainerLowest = neutral.tone(4);
        scheme.surfaceContainerLow = neutral.tone(10);
        scheme.surfaceContainer = neutral.tone(12);
        scheme.surfaceContainerHigh = neutral.tone(17);
        scheme.surfaceContainerHighest = neutral.tone(22);

        scheme.outline = neutralVariant.tone(60);
        scheme.outlineVariant = neutralVariant.tone(30);
        scheme.scrim = Color(0, 0, 0, 0.6f);
        scheme.shadow = Color(0, 0, 0, 0.5f);

        scheme.inverseSurface = neutral.tone(90);
        scheme.inverseOnSurface = neutral.tone(20);
        scheme.inversePrimary = primary.tone(40);
    } else {
        scheme.primary = primary.tone(40);
        scheme.onPrimary = primary.tone(100);
        scheme.primaryContainer = primary.tone(90);
        scheme.onPrimaryContainer = primary.tone(10);

        scheme.secondary = secondary.tone(40);
        scheme.onSecondary = secondary.tone(100);
        scheme.secondaryContainer = secondary.tone(90);
        scheme.onSecondaryContainer = secondary.tone(10);

        scheme.tertiary = tertiary.tone(40);
        scheme.onTertiary = tertiary.tone(100);
        scheme.tertiaryContainer = tertiary.tone(90);
        scheme.onTertiaryContainer = tertiary.tone(10);

        scheme.error = error.tone(40);
        scheme.onError = error.tone(100);
        scheme.errorContainer = error.tone(90);
        scheme.onErrorContainer = error.tone(10);

        scheme.background = neutral.tone(98);
        scheme.onBackground = neutral.tone(10);
        scheme.surface = neutral.tone(98);
        scheme.onSurface = neutral.tone(10);
        scheme.surfaceVariant = neutralVariant.tone(90);
        scheme.onSurfaceVariant = neutralVariant.tone(30);

        scheme.surfaceContainerLowest = neutral.tone(100);
        scheme.surfaceContainerLow = neutral.tone(96);
        scheme.surfaceContainer = neutral.tone(94);
        scheme.surfaceContainerHigh = neutral.tone(92);
        scheme.surfaceContainerHighest = neutral.tone(90);

        scheme.outline = neutralVariant.tone(50);
        scheme.outlineVariant = neutralVariant.tone(80);
        scheme.scrim = Color(0, 0, 0, 0.32f);
        scheme.shadow = Color(0, 0, 0, 0.15f);

        scheme.inverseSurface = neutral.tone(20);
        scheme.inverseOnSurface = neutral.tone(95);
        scheme.inversePrimary = primary.tone(80);
    }
    return scheme;
}

namespace {

/// The scheme currently in use, cached so every view reads the same object.
Md3Scheme& cachedScheme() {
    static Md3Scheme scheme = buildScheme(Color::fromHex("#6750A4"), true);
    return scheme;
}

}  // namespace

Md3Scheme currentScheme() { return cachedScheme(); }

void applySchemeToBorealis(const Md3Scheme& scheme) {
    // Theme wraps a pointer to the live value table, so a copy still writes
    // through to the theme borealis's built-in views read every frame.
    brls::Theme theme = brls::Application::getTheme();

    // Keys borealis itself reads (views, XML styles, the frame clear colour).
    theme.addColor("brls/clear", toNvg(scheme.background));
    theme.addColor("brls/background", toNvg(scheme.background));
    theme.addColor("brls/text", toNvg(scheme.onSurface));
    theme.addColor("brls/text_disabled", toNvg(scheme.onSurfaceVariant.withAlpha(0.38f)));
    theme.addColor("brls/backdrop", toNvg(scheme.scrim));
    theme.addColor("brls/accent", toNvg(scheme.primary));
    theme.addColor("brls/click_pulse", toNvg(scheme.primary.withAlpha(0.15f)));
    theme.addColor("brls/highlight/background", toNvg(scheme.primaryContainer));
    theme.addColor("brls/highlight/color1", toNvg(scheme.primary));
    theme.addColor("brls/highlight/color2", toNvg(scheme.tertiary));
    theme.addColor("brls/list/listItem_value_color", toNvg(scheme.primary));
    theme.addColor("brls/sidebar/background", toNvg(scheme.surfaceContainer));
    theme.addColor("brls/sidebar/active_item", toNvg(scheme.primary));
    theme.addColor("brls/sidebar/separator", toNvg(scheme.outlineVariant));
    theme.addColor("brls/slider/line_filled", toNvg(scheme.primary));
    theme.addColor("brls/slider/line_empty", toNvg(scheme.surfaceContainerHighest));
    theme.addColor("brls/slider/pointer_color", toNvg(scheme.onPrimary));
    theme.addColor("brls/slider/pointer_border_color", toNvg(scheme.primary));
    theme.addColor("brls/spinner/bar_color", toNvg(scheme.primary.withAlpha(0.5f)));
    theme.addColor("brls/applet_frame/separator", toNvg(scheme.outlineVariant));
    theme.addColor("brls/header/border", toNvg(scheme.outlineVariant));
    theme.addColor("brls/header/rectangle", toNvg(scheme.outline));
    theme.addColor("brls/header/subtitle", toNvg(scheme.onSurfaceVariant));

    // The role names the custom views use, kept for completeness.
    theme.addColor("brls/text/secondary", toNvg(scheme.onSurfaceVariant));
    theme.addColor("brls/text/disabled", toNvg(scheme.onSurfaceVariant.withAlpha(0.38f)));
    theme.addColor("brls/primary", toNvg(scheme.primary));
    theme.addColor("brls/onPrimary", toNvg(scheme.onPrimary));
    theme.addColor("brls/primaryContainer", toNvg(scheme.primaryContainer));
    theme.addColor("brls/onPrimaryContainer", toNvg(scheme.onPrimaryContainer));
    theme.addColor("brls/secondary", toNvg(scheme.secondary));
    theme.addColor("brls/secondaryContainer", toNvg(scheme.secondaryContainer));
    theme.addColor("brls/tertiary", toNvg(scheme.tertiary));
    theme.addColor("brls/error", toNvg(scheme.error));
    theme.addColor("brls/errorContainer", toNvg(scheme.errorContainer));
    theme.addColor("brls/surface", toNvg(scheme.surface));
    theme.addColor("brls/surfaceVariant", toNvg(scheme.surfaceVariant));
    theme.addColor("brls/outline", toNvg(scheme.outline));
    theme.addColor("brls/outlineVariant", toNvg(scheme.outlineVariant));
    theme.addColor("brls/separator", toNvg(scheme.outlineVariant));
    theme.addColor("brls/scrim", toNvg(scheme.scrim));
    theme.addColor("brls/shadow", toNvg(scheme.shadow));
    theme.addColor("brls/highlight/color", toNvg(scheme.onPrimaryContainer));
    theme.addColor("brls/sidebar/active", toNvg(scheme.secondaryContainer));
    theme.addColor("brls/button/primary/background", toNvg(scheme.primary));
    theme.addColor("brls/button/primary/text", toNvg(scheme.onPrimary));
    theme.addColor("brls/button/borderless/text", toNvg(scheme.primary));
    theme.addColor("brls/button/disabled/background", toNvg(scheme.surfaceContainerHighest));
    theme.addColor("brls/button/disabled/text", toNvg(scheme.onSurfaceVariant.withAlpha(0.38f)));
    theme.addColor("brls/label/color", toNvg(scheme.onSurface));
    theme.addColor("brls/input/color", toNvg(scheme.onSurface));
    theme.addColor("brls/input/background", toNvg(scheme.surfaceContainerHigh));
    theme.addColor("brls/input/border", toNvg(scheme.outline));
    theme.addColor("brls/dialog/background", toNvg(scheme.surfaceContainerHigh));
    theme.addColor("brls/dialog/shadow", toNvg(scheme.shadow));
    theme.addColor("brls/hints/background", toNvg(scheme.surfaceContainerLow));
    theme.addColor("brls/hints/color", toNvg(scheme.onSurfaceVariant));
    theme.addColor("brls/tab/background", toNvg(scheme.surfaceContainer));
    theme.addColor("brls/tab/active", toNvg(scheme.primary));
    theme.addColor("brls/tab/inactive", toNvg(scheme.onSurfaceVariant));
    theme.addColor("brls/slider/track", toNvg(scheme.surfaceContainerHighest));
    theme.addColor("brls/slider/fill", toNvg(scheme.primary));
    theme.addColor("brls/slider/knob", toNvg(scheme.primary));
    theme.addColor("brls/progress_spinner", toNvg(scheme.primary));
    theme.addColor("brls/scrollbar", toNvg(scheme.outlineVariant));
    theme.addColor("brls/scrollbar/active", toNvg(scheme.outline));
}

void refreshTheme() {
    Settings& settings = Settings::instance();
    const std::string seedName = settings.getString(settings::kThemeColor, "violet");
    const std::string mode = settings.getString(settings::kThemeMode, "dark");

    Color seed = Color::fromHex("#6750A4");
    for (const auto& entry : md3Seeds()) {
        if (entry.first == seedName) {
            seed = Color::fromHex(entry.second.second);
            break;
        }
    }

    // A console is watched in a dim room, so the default is dark; "follow"
    // resolves to dark for the same reason.
    const bool dark = mode != "light";
    cachedScheme() = buildScheme(seed, dark);
    // Switch the base theme borealis picks so the frame clear colour and any
    // built-in widget follow the chosen mode as well.
    if (brls::Platform* platform = brls::Application::getPlatform()) {
        platform->setThemeVariant(dark ? brls::ThemeVariant::DARK : brls::ThemeVariant::LIGHT);
    }
    applySchemeToBorealis(cachedScheme());
    // Round-rectangle highlight that matches the views' own 12px corners.
    brls::Application::getStyle().addMetric("brls/highlight/corner_radius", 12.0f);
    brls::Application::getStyle().addMetric("brls/button/corner_radius", 10.0f);
    Logger::instance().info("theme", "applied " + seedName + (dark ? " dark" : " light"));
}

const std::vector<UiScaleOption>& uiScaleOptions() {
    // Five even steps: 100% is the 1080p design canvas, 200% halves it.
    static const std::vector<UiScaleOption> options = {
        {"standard", "100%", 1920, 1080},
        {"xlarge", "125%", 1536, 864},
        {"xxlarge", "150%", 1280, 720},
        {"huge", "175%", 1097, 617},
        {"ultra", "200%", 960, 540},
    };
    return options;
}

UiScaleOption currentUiScale() {
    std::string wanted =
        Settings::instance().getString(settings::kUiScale, settings::kDefaultUiScale);
    // Migrate the removed 114% option to the 125% step.
    if (wanted == "large") wanted = "xlarge";
    for (const auto& option : uiScaleOptions()) {
        if (wanted == option.id) return option;
    }
    return uiScaleOptions()[1];  // 125%
}

void applyUiScaleSetting() {
    const UiScaleOption option = currentUiScale();
    brls::Application::ORIGINAL_WINDOW_WIDTH = option.width;
    brls::Application::ORIGINAL_WINDOW_HEIGHT = option.height;
    Logger::instance().info("ui", std::string("scale ") + option.id + " (" +
                                      std::to_string(option.width) + "x" +
                                      std::to_string(option.height) + " logical)");
}

void changeUiScale(const std::string& id) {
    Settings& settings = Settings::instance();
    settings.setString(settings::kUiScale, id);
    settings.save();
    applyUiScaleSetting();
    if (brls::Application::windowWidth > 0 && brls::Application::windowHeight > 0) {
        brls::Application::setWindowSize(brls::Application::windowWidth,
                                         brls::Application::windowHeight);
    }
}

}  // namespace animes5
