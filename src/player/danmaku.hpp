// AnimeS5 - danmaku engine.
//
// Loads danmaku for an episode, lays it out on tracks and exposes the list of
// lines that should be on screen at a given playback time. Rendering is left
// to the UI layer, which owns the font and the canvas.
#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../api/api.hpp"

namespace animes5 {

/// One line currently on screen, with its computed position.
struct DanmakuSprite {
    const DanmakuEntry* entry = nullptr;
    float x = 0.0f;      ///< left edge in pixels
    float y = 0.0f;      ///< top edge in pixels
    float width = 0.0f;  ///< measured text width
    float alpha = 1.0f;
    bool visible = true;
};

/// Display settings, mirrored from the settings page.
struct DanmakuSettings {
    bool enabled = true;
    float opacity = 1.0f;
    float fontSize = 28.0f;
    /// Seconds a scrolling line needs to cross the screen.
    float duration = 8.0f;
    /// Fraction of the screen height danmaku may use, 0..1.
    float area = 0.75f;
    /// Seconds added to every line's time; corrects a misaligned match.
    double timeOffset = 0.0;
    bool blockTop = false;
    bool blockBottom = false;
    bool blockScroll = false;
    bool blockColor = false;
    /// Hide the viewer's own lines, which carry this source tag.
    bool blockSelf = false;
    std::string selfSource;

    static DanmakuSettings fromSettings();
};

/// A shield rule, as the shield editor stores it.
struct ShieldRule {
    enum class Kind { Text, Regex, Color, Source };
    Kind kind = Kind::Text;
    std::string value;
    bool enabled = true;
    bool caseSensitive = false;

    bool matches(const DanmakuEntry& entry) const;
};

/// Owns the danmaku for one episode and computes what is on screen.
class DanmakuEngine {
public:
    DanmakuEngine();
    ~DanmakuEngine();

    /// Replaces the loaded danmaku. Entries are sorted by time.
    void setEntries(std::vector<DanmakuEntry> entries);
    void clear();
    size_t size() const;
    bool empty() const { return size() == 0; }

    void setSettings(const DanmakuSettings& settings);
    DanmakuSettings settings() const;

    void setShieldRules(std::vector<ShieldRule> rules);
    std::vector<ShieldRule> shieldRules() const;

    /// The lines that should be visible at `time`, laid out for a viewport of
    /// `width` x `height`. `measureText` returns the pixel width of a string,
    /// so the engine does not need to know about fonts.
    std::vector<DanmakuSprite> layout(double time, float width, float height,
                                      const std::function<float(const std::string&, float)>& measureText);

    /// How many loaded lines a shield rule currently hides, for the editor.
    size_t countBlocked() const;

    /// True when `entry` is hidden by the current settings and shield rules.
    bool isBlocked(const DanmakuEntry& entry) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// True when the user has enabled at least one danmaku source in settings.
bool anyDanmakuSourceEnabled();

/// Loads and caches danmaku per episode from the enabled providers.
class DanmakuRepository {
public:
    static DanmakuRepository& instance();

    /// Fetches danmaku for a Bangumi subject and episode number. The title is
    /// used to match a public provider (Tencent Video, then Bilibili); when
    /// both fail the old DanDanPlay lookup is tried as a last resort. Returns
    /// an empty list on failure.
    std::vector<DanmakuEntry> forBangumiEpisode(int bangumiId, int episode,
                                                const std::string& titleCn = "",
                                                const std::string& titleOriginal = "",
                                                std::string* sourceOut = nullptr);

    /// Fetches danmaku for an explicit DanDanPlay episode id.
    std::vector<DanmakuEntry> forEpisodeId(int episodeId);

    /// Searches DanDanPlay for a title, so the user can pick a match by hand.
    DanmakuSearchResult search(const std::string& title);

    /// Forgets the cached match for a subject, so the next request re-matches.
    void clearMatch(int bangumiId);

    void clearCache();

    ~DanmakuRepository();

private:
    DanmakuRepository();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace animes5
