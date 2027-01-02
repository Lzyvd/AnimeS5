// AnimeS5 - libmpv wrapper implementation.
#include "mpv_player.hpp"

#include <cctype>
#include <chrono>
#include <cstring>
#include <map>

#include <mpv/client.h>
#include <mpv/render_gl.h>

#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"

namespace animes5 {
namespace {

/// The GL entry points mpv asks the host for. `context` carries both the
/// resolver and its own context, so a resolver with a context argument (not
/// just a bare function pointer) can be used.
struct GlResolver {
    void* (*resolve)(void*, const char*) = nullptr;
    void* context = nullptr;
};

void* getProcAddressShim(void* context, const char* name) {
    auto* resolver = static_cast<GlResolver*>(context);
    if (resolver == nullptr || resolver->resolve == nullptr) return nullptr;
    return resolver->resolve(resolver->context, name);
}

}  // namespace

struct MpvPlayer::Impl {
    mpv_handle* handle = nullptr;
    mpv_render_context* render = nullptr;
    std::thread eventThread;
    std::atomic<bool> running{false};

    mutable std::mutex mutex;
    PlaybackState state;
    StateCallback stateCallback;
    ErrorCallback errorCallback;

    /// The GL resolver, kept for the render context's lifetime.
    GlResolver glResolver;

    void setString(const char* name, const std::string& value) {
        if (handle == nullptr) return;
        mpv_set_property_string(handle, name, value.c_str());
    }

    std::string getString(const char* name) const {
        if (handle == nullptr) return "";
        char* value = mpv_get_property_string(handle, name);
        if (value == nullptr) return "";
        std::string out = value;
        mpv_free(value);
        return out;
    }

    double getDouble(const char* name) const {
        if (handle == nullptr) return 0.0;
        double value = 0.0;
        mpv_get_property(handle, name, MPV_FORMAT_DOUBLE, &value);
        return value;
    }

    int64_t getInt(const char* name) const {
        if (handle == nullptr) return 0;
        int64_t value = 0;
        mpv_get_property(handle, name, MPV_FORMAT_INT64, &value);
        return value;
    }

    bool getFlag(const char* name) const {
        if (handle == nullptr) return false;
        int value = 0;
        mpv_get_property(handle, name, MPV_FORMAT_FLAG, &value);
        return value != 0;
    }

    void command(std::initializer_list<const char*> arguments) {
        if (handle == nullptr) return;
        std::vector<const char*> args(arguments);
        args.push_back(nullptr);
        mpv_command(handle, args.data());
    }

    /// Reads a property into the cached state and notifies the listener.
    void refreshState() {
        PlaybackState next;
        {
            std::lock_guard<std::mutex> lock(mutex);
            next = state;
        }
        next.loaded = !getString("path").empty() || getInt("playlist-count") > 0;
        next.paused = getFlag("pause");
        next.buffering = getFlag("paused-for-cache");
        next.time = getDouble("time-pos");
        next.duration = getDouble("duration");
        next.cacheSpeed = getDouble("cache-speed");
        if (next.cacheSpeed < 0.0) next.cacheSpeed = 0.0;
        next.speed = getDouble("speed");
        next.volume = getInt("volume");
        next.width = static_cast<int>(getInt("width"));
        next.height = static_cast<int>(getInt("height"));
        next.videoCodec = getString("video-format");
        next.audioCodec = getString("audio-format");
        next.eof = getFlag("eof-reached");

        if (next.height >= 2160) {
            next.qualityLabel = "4K";
        } else if (next.height >= 1440) {
            next.qualityLabel = "1440p";
        } else if (next.height >= 1080) {
            next.qualityLabel = "1080p";
        } else if (next.height >= 720) {
            next.qualityLabel = "720p";
        } else if (next.height > 0) {
            next.qualityLabel = std::to_string(next.height) + "p";
        } else {
            next.qualityLabel.clear();
        }

        StateCallback callback;
        {
            std::lock_guard<std::mutex> lock(mutex);
            state = next;
            callback = stateCallback;
        }
        if (callback) {
            // A throwing UI bridge must never escape the event thread:
            // an exception there would call std::terminate / SIGABRT.
            try {
                callback(next);
            } catch (const std::exception& error) {
                Logger::instance().error("player", std::string("state callback failed: ") + error.what());
            } catch (...) {
                Logger::instance().error("player", "state callback failed");
            }
        }
    }

    long long lastTimeRefreshMs = 0;

    void eventLoop() {
        while (running.load()) {
          try {
            mpv_event* event = mpv_wait_event(handle, 0.1);
            if (event == nullptr) continue;

            switch (event->event_id) {
                case MPV_EVENT_NONE:
                    break;
                case MPV_EVENT_SHUTDOWN:
                    running.store(false);
                    return;
                case MPV_EVENT_FILE_LOADED:
                case MPV_EVENT_SEEK:
                case MPV_EVENT_PLAYBACK_RESTART:
                case MPV_EVENT_VIDEO_RECONFIG:
                case MPV_EVENT_AUDIO_RECONFIG:
                    refreshState();
                    break;
                case MPV_EVENT_PROPERTY_CHANGE: {
                    auto* property = static_cast<mpv_event_property*>(event->data);
                    if (property != nullptr && property->name != nullptr) {
                        const std::string name = property->name;
                        if (name == "time-pos" || name == "cache-speed") {
                            // time-pos changes continuously; refreshing the
                            // whole state at 10 Hz is plenty for the clock and
                            // keeps the event thread off the main thread.
                            const long long now = nowMs();
                            if (now - lastTimeRefreshMs >= 90) {
                                lastTimeRefreshMs = now;
                                refreshState();
                            }
                        } else if (name == "duration" || name == "pause" || name == "speed" ||
                                   name == "volume" || name == "paused-for-cache" ||
                                   name == "width" || name == "height" || name == "eof-reached" ||
                                   name == "video-format" || name == "audio-format") {
                            refreshState();
                        }
                    }
                    break;
                }
                case MPV_EVENT_END_FILE: {
                    auto* endFile = static_cast<mpv_event_end_file*>(event->data);
                    if (endFile != nullptr && endFile->reason == MPV_END_FILE_REASON_ERROR) {
                        const std::string message =
                            mpv_error_string(endFile->error);
                        ErrorCallback callback;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            callback = errorCallback;
                        }
                        Logger::instance().error("player", "playback failed: " + message);
                        if (callback) {
                            try {
                                callback(message);
                            } catch (const std::exception& error) {
                                Logger::instance().error(
                                    "player", std::string("error callback failed: ") + error.what());
                            } catch (...) {
                            }
                        }
                    }
                    refreshState();
                    break;
                }
                case MPV_EVENT_LOG_MESSAGE: {
                    auto* message = static_cast<mpv_event_log_message*>(event->data);
                    if (message != nullptr && message->level != nullptr &&
                        std::strcmp(message->level, "error") == 0) {
                        Logger::instance().error("mpv", message->text);
                    }
                    break;
                }
                default:
                    break;
            }
          } catch (const std::exception& error) {
              Logger::instance().error("player", std::string("event loop error: ") + error.what());
          } catch (...) {
              Logger::instance().error("player", "event loop error");
          }
        }
    }
};

MpvPlayer::MpvPlayer() : impl_(new Impl) {}

MpvPlayer::~MpvPlayer() {
    impl_->running.store(false);
    if (impl_->eventThread.joinable()) impl_->eventThread.join();
    if (impl_->render != nullptr) {
        mpv_render_context_free(impl_->render);
        impl_->render = nullptr;
    }
    if (impl_->handle != nullptr) {
        mpv_destroy(impl_->handle);
        impl_->handle = nullptr;
    }
}

bool MpvPlayer::ready() const { return impl_->handle != nullptr; }

bool MpvPlayer::initialize() {
    if (impl_->handle != nullptr) return true;

    mpv_handle* handle = mpv_create();
    if (handle == nullptr) {
        Logger::instance().error("player", "mpv_create failed");
        return false;
    }

    // Configuration that has to be set before mpv_initialize.
    mpv_set_option_string(handle, "config", "no");
    mpv_set_option_string(handle, "terminal", "no");
    mpv_set_option_string(handle, "msg-level", "all=error");
    mpv_set_option_string(handle, "audio-display", "no");
    // The application draws the video itself, so mpv must not open a window.
    mpv_set_option_string(handle, "vid", "yes");
    mpv_set_option_string(handle, "vo", "libmpv");
#ifdef PS5
    // The console's decoder is a pair of mpv video decoders implemented on top
    // of SceVideodec2, selected through `vd` rather than hwdec. Without this
    // the hardware path is never used (and software 1080p is far too slow).
    const bool hardware = Settings::instance().getBool(settings::kPlayerHardwareDecode, true);
    if (hardware) {
        mpv_set_option_string(handle, "vd", "h264_ps5,hevc_ps5,h264,hevc,libdav1d");
    } else {
        mpv_set_option_string(handle, "vd", "h264,hevc,libdav1d");
    }
    mpv_set_option_string(handle, "ao", "sdl");
    mpv_set_option_string(handle, "audio-channels", "stereo");
    // Anime is authored at 23.976 fps; on a 60 Hz output a plain clock ticks
    // 2-3-2-3 frames and looks uneven. Resampling the audio to the display
    // clock (with frame interpolation) gives every frame an even cadence.
    mpv_set_option_string(handle, "video-sync", "display-resample");
    mpv_set_option_string(handle, "interpolation", "yes");
    mpv_set_option_string(handle, "tscale", "oversample");
    mpv_set_option_string(handle, "hr-seek", "yes");
    mpv_set_option_string(handle, "reset-on-next-file", "speed,pause");
    mpv_set_option_string(handle, "vd-lavc-threads", "4");
    mpv_set_option_string(handle, "vd-lavc-fast", "yes");
    mpv_set_option_string(handle, "demuxer-max-bytes", "32M");
    mpv_set_option_string(handle, "demuxer-readahead-secs", "10");
    mpv_set_option_string(handle, "cache-secs", "30");
    mpv_set_option_string(handle, "vd-queue-enable", "no");
    mpv_set_option_string(handle, "audio-threads", "1");
    mpv_set_option_string(handle, "demuxer-threads", "0");
    mpv_set_option_string(handle, "vd-spawn", "no");
    mpv_set_option_string(handle, "sws-scaler", "fast-bilinear");
    mpv_set_option_string(handle, "sws-fast", "yes");
#else
    const bool hardware = Settings::instance().getBool(settings::kPlayerHardwareDecode, true);
    mpv_set_option_string(handle, "hwdec", hardware ? "auto-safe" : "no");
#endif
    mpv_set_option_string(handle, "keep-open", "yes");
    mpv_set_option_string(handle, "idle", "yes");
    mpv_set_option_string(handle, "ytdl", "no");
    // A console has no keyboard, so mpv's own bindings stay off.
    mpv_set_option_string(handle, "input-default-bindings", "no");
    mpv_set_option_string(handle, "input-vo-keyboard", "no");
    mpv_set_option_string(handle, "osc", "no");
    mpv_set_option_string(handle, "osd-level", "0");
    // A larger cache keeps a slow source from stalling the picture.
    mpv_set_option_string(handle, "cache", "yes");
#ifndef PS5
    mpv_set_option_string(handle, "demuxer-max-bytes", "64MiB");
    mpv_set_option_string(handle, "demuxer-readahead-secs", "20");
#endif

    if (mpv_initialize(handle) < 0) {
        Logger::instance().error("player", "mpv_initialize failed");
        mpv_destroy(handle);
        return false;
    }

    impl_->handle = handle;

    // Observe the properties the UI shows.
    const char* observed[] = {"time-pos", "duration", "pause",  "speed",
                              "volume",   "width",    "height", "paused-for-cache",
                              "eof-reached", "video-format", "audio-format", "cache-speed"};
    for (const char* name : observed) {
        mpv_observe_property(handle, 0, name, MPV_FORMAT_NONE);
    }

    impl_->running.store(true);
    impl_->eventThread = std::thread([this]() { impl_->eventLoop(); });
    Logger::instance().info("player", "mpv initialised");
    return true;
}

bool MpvPlayer::createRenderContext(void* (*getProcAddress)(void*, const char*), void* glContext) {
    if (impl_->handle == nullptr || impl_->render != nullptr) return impl_->render != nullptr;
    if (getProcAddress == nullptr) return false;

    // The resolver is called as resolve(glContext, name).
    impl_->glResolver.resolve = getProcAddress;
    impl_->glResolver.context = glContext;

    mpv_opengl_init_params glParams{};
    glParams.get_proc_address = getProcAddressShim;
    glParams.get_proc_address_ctx = &impl_->glResolver;

    const char* apiType = MPV_RENDER_API_TYPE_OPENGL;
    // Advanced control matches wiliwili's proven PS5 setup and makes the
    // render context safe to drive from the application's event loop.
    int advancedControl = 1;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(apiType)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glParams},
        {MPV_RENDER_PARAM_ADVANCED_CONTROL, &advancedControl},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };

    if (mpv_render_context_create(&impl_->render, impl_->handle, params) < 0) {
        Logger::instance().error("player", "mpv_render_context_create failed");
        impl_->render = nullptr;
        return false;
    }
    Logger::instance().info("player", "render context created");
    return true;
}

bool MpvPlayer::hasNewFrame() {
    if (impl_->render == nullptr) return false;
    return mpv_render_context_update(impl_->render) & MPV_RENDER_UPDATE_FRAME;
}

void MpvPlayer::render(int width, int height) { renderToFbo(0, width, height); }

void MpvPlayer::renderToFbo(unsigned int fboId, int width, int height) {
    if (impl_->render == nullptr) return;

    // flip_y=1 is for drawing into the OpenGL default framebuffer. This path
    // renders into an offscreen texture that nanovg samples afterwards; with
    // flip_y=1 the picture came out upside down.
    int flip = 0;
    mpv_opengl_fbo fbo{};
    fbo.fbo = static_cast<int>(fboId);
    fbo.w = width;
    fbo.h = height;
    // GL_RGBA8: the texture the caller attached to the framebuffer.
    fbo.internal_format = 0x8058;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
        {MPV_RENDER_PARAM_FLIP_Y, &flip},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    mpv_render_context_render(impl_->render, params);
}

void MpvPlayer::reportSwap() {
    if (impl_->render != nullptr) mpv_render_context_report_swap(impl_->render);
}

void MpvPlayer::open(const std::string& url, const std::map<std::string, std::string>& headers) {
    if (impl_->handle == nullptr) return;

    // mpv takes extra HTTP headers as a comma-separated "Key: value" list.
    std::string joined;
    for (const auto& entry : headers) {
        std::string key = entry.first;
        for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        // UA and Referer have dedicated mpv properties. Putting a browser UA
        // into the comma-separated header list would split on "(KHTML, like
        // Gecko)".
        if (key == "user-agent" || key == "referer" || key == "referrer") continue;
        if (!joined.empty()) joined += ",";
        joined += entry.first + ": " + entry.second;
    }
    impl_->setString("http-header-fields", joined);
    impl_->setString("referrer", headers.count("referer") ? headers.at("referer") : "");
    if (headers.count("user-agent")) impl_->setString("user-agent", headers.at("user-agent"));

    const char* command[] = {"loadfile", url.c_str(), "replace", nullptr};
    mpv_command(impl_->handle, command);
    Logger::instance().info("player", "loading " + utf8Truncate(url, 120));
}

void MpvPlayer::stop() {
    if (impl_->handle == nullptr) return;
    impl_->command({"stop"});
}

void MpvPlayer::togglePause() {
    if (impl_->handle == nullptr) return;
    impl_->command({"cycle", "pause"});
}

void MpvPlayer::setPaused(bool paused) {
    if (impl_->handle == nullptr) return;
    int flag = paused ? 1 : 0;
    mpv_set_property(impl_->handle, "pause", MPV_FORMAT_FLAG, &flag);
}

void MpvPlayer::seek(double seconds) {
    if (impl_->handle == nullptr) return;
    const std::string value = formatDouble(seconds, 3);
    impl_->command({"seek", value.c_str(), "absolute", "exact"});
}

void MpvPlayer::seekRelative(double seconds) {
    if (impl_->handle == nullptr) return;
    const std::string value = formatDouble(seconds, 3);
    impl_->command({"seek", value.c_str(), "relative"});
}

void MpvPlayer::seekPercent(double fraction) {
    if (impl_->handle == nullptr) return;
    const std::string value = formatDouble(fraction * 100.0, 3);
    impl_->command({"seek", value.c_str(), "absolute-percent"});
}

void MpvPlayer::setSpeed(double speed) {
    if (impl_->handle == nullptr) return;
    mpv_set_property(impl_->handle, "speed", MPV_FORMAT_DOUBLE, &speed);
}

void MpvPlayer::setVolume(int64_t volume) {
    if (impl_->handle == nullptr) return;
    mpv_set_property(impl_->handle, "volume", MPV_FORMAT_INT64, &volume);
}

void MpvPlayer::setMuted(bool muted) {
    if (impl_->handle == nullptr) return;
    int flag = muted ? 1 : 0;
    mpv_set_property(impl_->handle, "mute", MPV_FORMAT_FLAG, &flag);
}

std::vector<MediaTrack> MpvPlayer::tracks() const {
    std::vector<MediaTrack> result;
    if (impl_->handle == nullptr) return result;

    const int64_t count = impl_->getInt("track-list/count");
    for (int64_t i = 0; i < count; ++i) {
        const std::string prefix = "track-list/" + std::to_string(i) + "/";
        MediaTrack track;
        track.id = impl_->getInt((prefix + "id").c_str());
        track.type = impl_->getString((prefix + "type").c_str());
        track.title = impl_->getString((prefix + "title").c_str());
        track.lang = impl_->getString((prefix + "lang").c_str());
        track.selected = impl_->getFlag((prefix + "selected").c_str());
        if (!track.type.empty()) result.push_back(track);
    }
    return result;
}

void MpvPlayer::selectTrack(const std::string& type, int64_t id) {
    if (impl_->handle == nullptr) return;
    // mpv names the properties "vid", "aid" and "sid".
    const char* property = type == "video" ? "vid" : (type == "audio" ? "aid" : "sid");
    if (id <= 0) {
        impl_->setString(property, "no");
    } else {
        mpv_set_property(impl_->handle, property, MPV_FORMAT_INT64, &id);
    }
}

void MpvPlayer::addSubtitle(const std::string& url, const std::string& title) {
    if (impl_->handle == nullptr || url.empty()) return;
    const char* command[] = {"sub-add", url.c_str(), "select", title.c_str(), nullptr};
    mpv_command(impl_->handle, command);
}

void MpvPlayer::setHardwareDecode(bool enabled) {
#ifdef PS5
    // Decoder selection on the console goes through `vd`, not hwdec.
    impl_->setString("vd", enabled ? "h264_ps5,hevc_ps5,h264,hevc,libdav1d" : "h264,hevc,libdav1d");
#else
    impl_->setString("hwdec", enabled ? "auto-safe" : "no");
#endif
}

void MpvPlayer::setShader(const std::string& shaderPath) {
    if (shaderPath.empty()) {
        clearShader();
        return;
    }
    // A chain of shaders is a comma-separated list; mpv's `glsl-shaders` takes
    // the same shape, which is what Anime4K's mode A/B/C profiles use.
    impl_->setString("glsl-shaders", shaderPath);
}

void MpvPlayer::clearShader() { impl_->setString("glsl-shaders", ""); }

void MpvPlayer::setOption(const std::string& name, const std::string& value) {
    impl_->setString(name.c_str(), value);
}

std::string MpvPlayer::option(const std::string& name) const {
    return impl_->getString(name.c_str());
}

std::string MpvPlayer::property(const std::string& name) const {
    return impl_->getString(name.c_str());
}

double MpvPlayer::timePosition() const { return impl_->getDouble("time-pos"); }

double MpvPlayer::durationSeconds() const { return impl_->getDouble("duration"); }

PlaybackState MpvPlayer::state() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state;
}

void MpvPlayer::setStateCallback(StateCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stateCallback = std::move(callback);
}

void MpvPlayer::setErrorCallback(ErrorCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->errorCallback = std::move(callback);
}

}  // namespace animes5
