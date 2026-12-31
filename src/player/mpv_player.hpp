// AnimeS5 - libmpv wrapper.
//
// Owns one mpv instance, its event thread and its OpenGL render context. The
// console's hardware decoder is used when available, which is what makes 4K
// and HDR playback possible on the PS5.
#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct mpv_handle;
struct mpv_render_context;

namespace animes5 {

/// Playback state, mirrored from mpv's events.
struct PlaybackState {
    bool loaded = false;
    bool paused = false;
    bool buffering = false;
    bool eof = false;
    double time = 0.0;       ///< seconds
    double duration = 0.0;   ///< seconds
    double cacheSpeed = 0.0; ///< bytes per second while buffering
    double speed = 1.0;
    int64_t volume = 100;
    int width = 0;
    int height = 0;
    std::string videoCodec;
    std::string audioCodec;
    std::string qualityLabel;  ///< the resolution mpv reports, e.g. "1080p"
};

/// One selectable track.
struct MediaTrack {
    int64_t id = 0;
    std::string type;   ///< "video" | "audio" | "sub"
    std::string title;
    std::string lang;
    bool selected = false;
};

/// Called on the event thread whenever the state changed.
using StateCallback = std::function<void(const PlaybackState&)>;
/// Called with a message when playback fails.
using ErrorCallback = std::function<void(const std::string&)>;

class MpvPlayer {
public:
    MpvPlayer();
    ~MpvPlayer();

    MpvPlayer(const MpvPlayer&) = delete;
    MpvPlayer& operator=(const MpvPlayer&) = delete;

    /// Creates the mpv instance and starts the event thread. Returns false
    /// when mpv could not be initialised.
    bool initialize();

    /// Creates the OpenGL render context. `getProcAddress` resolves GL
    /// functions, which is what the platform layer provides. Must be called on
    /// the thread that owns the GL context.
    bool createRenderContext(void* (*getProcAddress)(void*, const char*), void* glContext);

    /// Draws the current frame into the bound framebuffer.
    void render(int width, int height);
    /// Draws the current frame into an offscreen framebuffer object.
    void renderToFbo(unsigned int fbo, int width, int height);

    /// Reports a finished frame, which mpv uses for its timing.
    void reportSwap();

    /// True when mpv has a new frame to draw.
    bool hasNewFrame();

    // ---- playback -------------------------------------------------------

    /// Loads `url` and starts playing. `headers` are sent with the request,
    /// which is what a rule's User-Agent and Referer are for.
    void open(const std::string& url,
              const std::map<std::string, std::string>& headers = {});
    void stop();
    void togglePause();
    void setPaused(bool paused);
    /// Seeks to an absolute position in seconds.
    void seek(double seconds);
    /// Seeks relative to the current position, in seconds.
    void seekRelative(double seconds);
    /// Seeks to a fraction of the duration, 0..1.
    void seekPercent(double fraction);
    void setSpeed(double speed);
    void setVolume(int64_t volume);
    void setMuted(bool muted);

    // ---- tracks and options ---------------------------------------------

    std::vector<MediaTrack> tracks() const;
    void selectTrack(const std::string& type, int64_t id);
    /// Adds an external subtitle file.
    void addSubtitle(const std::string& url, const std::string& title = "");

    void setHardwareDecode(bool enabled);
    void setShader(const std::string& shaderPath);
    void clearShader();
    void setOption(const std::string& name, const std::string& value);
    std::string option(const std::string& name) const;

    /// The mpv property as a string, empty when it is not set.
    std::string property(const std::string& name) const;

    /// Current playback position, queried cheaply once per rendered frame.
    double timePosition() const;
    double durationSeconds() const;

    // ---- state ----------------------------------------------------------

    PlaybackState state() const;
    void setStateCallback(StateCallback callback);
    void setErrorCallback(ErrorCallback callback);

    /// True once `initialize()` succeeded.
    bool ready() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace animes5
