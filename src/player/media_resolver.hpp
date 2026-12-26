// AnimeS5 - turns an episode page URL into a URL mpv can play.
//
// Kazumi rules point at the site's player page, not at a media file: the real
// stream is produced by MacCMS's player_aaaa, a third-party iframe parser or
// a small signed API. The console has no browser engine, so the common shapes
// are resolved here with plain HTTP and JSON instead of handing the HTML page
// to mpv (which reports "unrecognized file format" and shows 00:00 / 00:00).
#pragma once

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace animes5 {

struct MediaResolveResult {
    bool ok = false;
    std::string url;      ///< the direct media URL (m3u8 / mp4 / ...)
    std::string referer;  ///< the page the media belongs to
    std::string error;    ///< user-facing failure reason
    std::vector<std::string> log;

    bool okResult() const { return ok && !url.empty(); }
};

/// Progress lines are emitted on the calling worker thread; the UI queues them
/// onto the main thread. Each call also keeps the same line in `log`.
using MediaResolveProgress = std::function<void(const std::string&)>;

class MediaResolver {
public:
    /// True when `url` is already something mpv can open directly.
    static bool isDirectMediaUrl(const std::string& url);

    /// Resolves `pageUrl`, following playable iframes and player configs. Never
    /// throws; a failure carries a human-readable reason in `error`.
    static MediaResolveResult resolve(const std::string& pageUrl,
                                      const std::map<std::string, std::string>& headers = {},
                                      const MediaResolveProgress& progress = {});
};

}  // namespace animes5
