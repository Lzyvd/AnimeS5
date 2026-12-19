// AnimeS5 - danmaku engine implementation.
#include "danmaku.hpp"

#include <algorithm>
#include <cmath>
#include <map>

#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"

namespace animes5 {
namespace {

/// How many lines may share one track before the next line is pushed down.
/// A line is only placed on a track whose previous line has already left the
/// screen plus a gap, so this is a safety cap rather than a layout rule.
constexpr size_t kMaxTracks = 64;

bool matchesText(const std::string& text, const std::string& pattern, bool caseSensitive) {
    if (caseSensitive) return contains(text, pattern);
    return containsIgnoreCase(text, pattern);
}

}  // namespace

DanmakuSettings DanmakuSettings::fromSettings() {
    Settings& settings = Settings::instance();
    DanmakuSettings out;
    out.enabled = settings.getBool(settings::kDanmakuEnabled, true);
    out.opacity = static_cast<float>(settings.getDouble(settings::kDanmakuOpacity, 1.0));
    out.fontSize = static_cast<float>(settings.getDouble(settings::kDanmakuFontSize, 28.0));
    // The stored speed is a multiplier of the default crossing time.
    const double speed = settings.getDouble(settings::kDanmakuSpeed, 1.0);
    out.duration = static_cast<float>(speed > 0.0 ? 8.0 / speed : 8.0);
    out.area = static_cast<float>(settings.getDouble(settings::kDanmakuArea, 0.75));
    out.timeOffset = settings.getDouble(settings::kDanmakuTimeOffset, 0.0);
    out.blockTop = settings.getBool(settings::kDanmakuBlockTop, false);
    out.blockBottom = settings.getBool(settings::kDanmakuBlockBottom, false);
    out.blockScroll = settings.getBool(settings::kDanmakuBlockScroll, false);
    out.blockColor = settings.getBool(settings::kDanmakuBlockColor, false);
    out.blockSelf = settings.getBool(settings::kDanmakuBlockSelf, false);
    return out;
}

bool ShieldRule::matches(const DanmakuEntry& entry) const {
    if (!enabled || value.empty()) return false;
    switch (kind) {
        case Kind::Text:
            return matchesText(entry.message, value, caseSensitive);
        case Kind::Regex:
            // An invalid pattern must not hide every line.
            return regexMatches(entry.message, value);
        case Kind::Color: {
            const int color = parseInt(value, -1);
            return color >= 0 && entry.color == color;
        }
        case Kind::Source:
            return matchesText(entry.source, value, caseSensitive);
    }
    return false;
}

struct DanmakuEngine::Impl {
    mutable std::mutex mutex;
    std::vector<DanmakuEntry> entries;
    DanmakuSettings settings;
    std::vector<ShieldRule> shieldRules;
};

DanmakuEngine::DanmakuEngine() : impl_(new Impl) {}
DanmakuEngine::~DanmakuEngine() = default;

void DanmakuEngine::setEntries(std::vector<DanmakuEntry> entries) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::sort(entries.begin(), entries.end(),
              [](const DanmakuEntry& a, const DanmakuEntry& b) { return a.time < b.time; });
    impl_->entries = std::move(entries);
}

void DanmakuEngine::clear() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->entries.clear();
}

size_t DanmakuEngine::size() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->entries.size();
}

void DanmakuEngine::setSettings(const DanmakuSettings& settings) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->settings = settings;
}

DanmakuSettings DanmakuEngine::settings() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->settings;
}

void DanmakuEngine::setShieldRules(std::vector<ShieldRule> rules) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->shieldRules = std::move(rules);
}

std::vector<ShieldRule> DanmakuEngine::shieldRules() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->shieldRules;
}

bool DanmakuEngine::isBlocked(const DanmakuEntry& entry) const {
    const DanmakuSettings& settings = impl_->settings;
    if (!settings.enabled) return true;

    switch (entry.type) {
        case 5:
            if (settings.blockTop) return true;
            break;
        case 4:
            if (settings.blockBottom) return true;
            break;
        default:
            if (settings.blockScroll) return true;
            break;
    }

    // A coloured line is anything that is not the default white.
    if (settings.blockColor && entry.color != 0xFFFFFF) return true;
    if (settings.blockSelf && !settings.selfSource.empty() &&
        containsIgnoreCase(entry.source, settings.selfSource)) {
        return true;
    }

    for (const auto& rule : impl_->shieldRules) {
        if (rule.matches(entry)) return true;
    }
    return false;
}

size_t DanmakuEngine::countBlocked() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    size_t count = 0;
    for (const auto& entry : impl_->entries) {
        if (isBlocked(entry)) ++count;
    }
    return count;
}

std::vector<DanmakuSprite> DanmakuEngine::layout(
    double time, float width, float height,
    const std::function<float(const std::string&, float)>& measureText) {
    std::vector<DanmakuSprite> sprites;
    std::lock_guard<std::mutex> lock(impl_->mutex);

    if (!impl_->settings.enabled || impl_->entries.empty() || width <= 0.0f || height <= 0.0f) {
        return sprites;
    }

    const DanmakuSettings& settings = impl_->settings;
    const float fontSize = settings.fontSize > 0.0f ? settings.fontSize : 28.0f;
    const float lineHeight = fontSize * 1.25f;
    const float usableHeight = height * std::min(1.0f, std::max(0.1f, settings.area));
    const size_t trackCount =
        std::min(kMaxTracks, static_cast<size_t>(std::max(1.0f, usableHeight / lineHeight)));
    const double adjusted = time - settings.timeOffset;
    const double duration = settings.duration > 0.5f ? settings.duration : 8.0;

    // For each track, the moment its previous line has fully left the screen.
    std::vector<double> trackFreeAt(trackCount, -1.0);
    // Fixed lines (top and bottom) hold their track for their whole lifetime.
    std::vector<double> fixedTrackBusyUntil(trackCount, -1.0);

    for (const auto& entry : impl_->entries) {
        if (isBlocked(entry)) continue;

        const double start = entry.time;
        const double elapsed = adjusted - start;
        // A line lives for `duration` seconds; anything outside that window is
        // not on screen. The window is checked first so the loop can stop
        // early once the entries are past the playhead.
        if (elapsed < 0.0) break;  // entries are sorted by time
        if (elapsed > duration) continue;

        const float textWidth = measureText ? measureText(entry.message, fontSize) : 0.0f;
        DanmakuSprite sprite;
        sprite.entry = &entry;
        sprite.width = textWidth;

        if (entry.type == 4 || entry.type == 5) {
            // A fixed line sits in the middle of the screen and stays put.
            const size_t startTrack = entry.type == 5 ? 0 : trackCount / 2;
            size_t track = startTrack;
            for (size_t i = 0; i < trackCount; ++i) {
                const size_t candidate = (startTrack + i) % trackCount;
                if (fixedTrackBusyUntil[candidate] <= start) {
                    track = candidate;
                    break;
                }
            }
            fixedTrackBusyUntil[track] = start + duration;
            sprite.x = (width - textWidth) * 0.5f;
            sprite.y = static_cast<float>(track) * lineHeight;
            sprite.alpha = settings.opacity;
            sprites.push_back(sprite);
            continue;
        }

        // A scrolling line moves right to left. Its speed depends on its own
        // width, so every line crosses the screen in the same `duration`.
        const float travel = width + textWidth;
        const double progress = elapsed / duration;
        sprite.x = width - static_cast<float>(progress) * travel;
        sprite.y = 0.0f;

        // Pick the first track whose previous line has already cleared the
        // space this line needs, so lines never overlap.
        size_t chosen = trackCount;
        for (size_t track = 0; track < trackCount; ++track) {
            if (trackFreeAt[track] <= start) {
                chosen = track;
                break;
            }
        }
        if (chosen == trackCount) {
            // Every track is busy: drop the line rather than overlap. A busy
            // screen is better than an unreadable one.
            continue;
        }

        // The line occupies its track until it has fully left the screen.
        const double speed = travel / duration;
        const double timeToClear = (textWidth + 24.0f) / speed;
        trackFreeAt[chosen] = start + timeToClear;

        sprite.y = static_cast<float>(chosen) * lineHeight;
        sprite.alpha = settings.opacity;
        sprites.push_back(sprite);
    }

    return sprites;
}

// ------------------------------------------------------ DanmakuRepository ---

struct DanmakuRepository::Impl {
    mutable std::mutex mutex;
    /// Bangumi subject id -> DanDanPlay bangumi id.
    std::map<int, int> bangumiMatches;
    /// DanDanPlay episode id -> cached danmaku.
    std::map<int, std::vector<DanmakuEntry>> cache;
};

DanmakuRepository::DanmakuRepository() : impl_(new Impl) {}
DanmakuRepository::~DanmakuRepository() = default;

DanmakuRepository& DanmakuRepository::instance() {
    static DanmakuRepository repository;
    return repository;
}

std::vector<DanmakuEntry> DanmakuRepository::forBangumiEpisode(int bangumiId, int episode) {
    if (bangumiId <= 0) return {};

    int danDanId = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->bangumiMatches.find(bangumiId);
        if (it != impl_->bangumiMatches.end()) danDanId = it->second;
    }

    if (danDanId == 0) {
        danDanId = DanmakuApi::instance().bangumiIdForBgm(bangumiId);
        if (danDanId == 0) {
            Logger::instance().warn("danmaku", "no DanDanPlay match for subject " +
                                                   std::to_string(bangumiId));
            return {};
        }
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->bangumiMatches[bangumiId] = danDanId;
    }

    // The episode list tells us the real episode id, which is more reliable
    // than the automatic id convention.
    const DanmakuBangumi bangumi = DanmakuApi::instance().bangumi(danDanId);
    for (const auto& candidate : bangumi.episodes) {
        if (candidate.episodeNumber == episode) {
            return forEpisodeId(candidate.episodeId);
        }
    }

    // Fall back to the automatic match when the list has no such number.
    return DanmakuApi::instance().byAutoMatch(danDanId, episode);
}

std::vector<DanmakuEntry> DanmakuRepository::forEpisodeId(int episodeId) {
    if (episodeId <= 0) return {};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->cache.find(episodeId);
        if (it != impl_->cache.end()) return it->second;
    }

    std::vector<DanmakuEntry> entries = DanmakuApi::instance().byEpisodeId(episodeId);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->cache[episodeId] = entries;
    return entries;
}

DanmakuSearchResult DanmakuRepository::search(const std::string& title) {
    return DanmakuApi::instance().search(title);
}

void DanmakuRepository::clearMatch(int bangumiId) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->bangumiMatches.erase(bangumiId);
}

void DanmakuRepository::clearCache() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->cache.clear();
    impl_->bangumiMatches.clear();
}

}  // namespace animes5
