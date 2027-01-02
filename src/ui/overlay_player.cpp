// AnimeS5 - the player overlay.
//
// Opens an episode, matches its danmaku and renders both. The fullscreen mode
// adds console-style controls: cross pauses, circle leaves, triangle toggles
// the progress bar and holding L2 opens a configurable quick wheel that is
// steered with the right stick.
#include "overlays.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <glad/glad.h>
#include <nanovg.h>
#include <borealis/core/application.hpp>
#include <borealis/core/input.hpp>
#include <borealis/core/thread.hpp>
#include <borealis/views/button.hpp>
#include <borealis/views/dialog.hpp>
#include <borealis/views/progress_spinner.hpp>

#include "../core/collect.hpp"
#include "../core/http.hpp"
#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"
#include "../player/danmaku.hpp"
#include "../player/local_http_server.hpp"
#include "../player/media_resolver.hpp"
#include "../player/mpv_player.hpp"
#include "../player/super_res.hpp"
#include "overlay_base.hpp"
#include "quick_wheel.hpp"

// SDL2 and nanovg symbols the player needs; declared here so this file does not
// have to pull in the SDL headers (which clash with glad's OpenGL types).
extern "C" void* SDL_GL_GetProcAddress(const char* name);
extern "C" int nvglCreateImageFromHandleGL3(NVGcontext* ctx, unsigned int textureId, int w, int h,
                                            int flags);

namespace animes5 {
namespace {

/// Formats a byte rate as KB/s, which is what the buffering badge shows.
std::string formatSpeed(double bytesPerSecond) {
    if (bytesPerSecond <= 0.0) return "";
    const long long kb = static_cast<long long>(std::llround(bytesPerSecond / 1024.0));
    if (kb <= 0) return "<1 KB/s";
    return std::to_string(kb) + " KB/s";
}

/// Draws the mpv picture (an offscreen GL texture), the danmaku on top, and a
/// focus ring around the whole panel when it is the selected control.
class VideoView : public brls::Box {
public:
    VideoView() : brls::Box(brls::Axis::COLUMN) {
        this->setGrow(1.0f);
        this->setShrink(1.0f);
        this->setMinHeight(0.0f);
        this->setWidthPercentage(100);
        this->setCornerRadius(shape::cornerLarge);
        this->setHideHighlight(true);
        this->setFocusable(true);
    }

    ~VideoView() override { release(); }

    void attach(MpvPlayer* player, DanmakuEngine* danmaku) {
        player_ = player;
        danmaku_ = danmaku;
    }

    void setFullscreen(bool fullscreen) { fullscreen_ = fullscreen; }

    void setStats(bool visible, const std::vector<std::string>& lines) {
        statsVisible_ = visible;
        statsLines_ = lines;
    }

    /// Called at the start of every frame, before the UI is drawn, so the
    /// frame rendered here is sampled by nanovg in the very same frame.
    void update() {
        renderedThisFrame_ = false;
        if (player_ == nullptr || drawWidth_ <= 0.0f || drawHeight_ <= 0.0f) return;

        const PlaybackState state = player_->state();
        // mpv has nothing to render until a file has been loaded.
        if (!state.loaded) return;
        // One fixed 1080p (16:9) target for every layout: it is composited to
        // the 4K output by the GPU anyway, and a constant size means entering
        // or leaving fullscreen never reallocates the texture (which would
        // drop the last picture while paused or at end of file). Other source
        // aspects are letterboxed by mpv inside this 16:9 texture; drawing and
        // the danmaku area follow the texture aspect so they stay in sync.
        int wantWidth = 1920;
        int wantHeight = 1080;

        // Consume mpv's update flag first: calling render without a new frame
        // is undefined in libmpv and crashed the title right after the player
        // overlay was pushed. Recreating the target texture also must not
        // render an old/nonexistent frame by itself.
        const bool hasFrame = player_->hasNewFrame();
        const bool needsRecreate = wantWidth != textureWidth_ || wantHeight != textureHeight_ ||
                                   image_ == 0 || framebuffer_ == 0 || texture_ == 0;
        if (needsRecreate && nowMs() - recreateFailedAt_ > 1000) {
            recreate(wantWidth, wantHeight);
            if (image_ == 0) recreateFailedAt_ = nowMs();
        }
        if (textureWidth_ <= 0 || framebuffer_ == 0 || texture_ == 0) return;
        if (!hasFrame) return;

        // mpv draws into the texture; save the state the caller relies on.
        GLint previousFbo = 0;
        GLint previousViewport[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFbo);
        glGetIntegerv(GL_VIEWPORT, previousViewport);

        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
        glViewport(0, 0, textureWidth_, textureHeight_);
        player_->renderToFbo(framebuffer_, textureWidth_, textureHeight_);
        renderedThisFrame_ = true;

        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFbo));
        glViewport(previousViewport[0], previousViewport[1], previousViewport[2],
                   previousViewport[3]);
    }

    /// Reports the presented frame to mpv after the window swap, matching the
    /// moment the picture actually appears on screen.
    void reportSwapIfRendered() {
        if (!renderedThisFrame_ || player_ == nullptr) return;
        renderedThisFrame_ = false;
        player_->reportSwap();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override {
        (void)style;
        (void)ctx;
        drawWidth_ = width;
        drawHeight_ = height;
        const float radius = fullscreen_ ? 0.0f : shape::cornerLarge;
        const Md3Scheme scheme = currentScheme();

        // The black backdrop, visible while the first frame is on its way.
        nvgBeginPath(vg);
        if (radius > 0.0f) {
            nvgRoundedRect(vg, x, y, width, height, radius);
        } else {
            nvgRect(vg, x, y, width, height);
        }
        nvgFillColor(vg, nvgRGBA(0, 0, 0, 255));
        nvgFill(vg);

        if (image_ != 0 && textureWidth_ > 0 && textureHeight_ > 0) {
            const float aspect =
                static_cast<float>(textureWidth_) / static_cast<float>(textureHeight_);
            float drawW = width;
            float drawH = width / aspect;
            if (drawH > height) {
                drawH = height;
                drawW = height * aspect;
            }
            const float drawX = x + (width - drawW) * 0.5f;
            const float drawY = y + (height - drawH) * 0.5f;
            const NVGpaint paint =
                nvgImagePattern(vg, drawX, drawY, drawW, drawH, 0.0f, image_, 1.0f);
            nvgBeginPath(vg);
            nvgRect(vg, drawX, drawY, drawW, drawH);
            nvgFillPaint(vg, paint);
            nvgFill(vg);
        }

        drawDanmaku(vg, x, y, width, height);
        if (statsVisible_ && !statsLines_.empty()) drawStats(vg, x, y, width, height);

        if (!fullscreen_) {
            const bool focused = brls::Application::getCurrentFocus() == this;
            nvgBeginPath(vg);
            nvgRoundedRect(vg, x + 1.5f, y + 1.5f, width - 3.0f, height - 3.0f, radius);
            if (focused) {
                nvgStrokeColor(vg, nvgColor(scheme.primary));
                nvgStrokeWidth(vg, 4.0f);
            } else {
                nvgStrokeColor(vg, nvgColor(scheme.outlineVariant.withAlpha(0.7f)));
                nvgStrokeWidth(vg, 1.5f);
            }
            nvgStroke(vg);
        }
    }

private:
    MpvPlayer* player_ = nullptr;
    DanmakuEngine* danmaku_ = nullptr;
    unsigned int texture_ = 0;
    unsigned int framebuffer_ = 0;
    int textureWidth_ = 0;
    int textureHeight_ = 0;
    int image_ = 0;
    float drawWidth_ = 0.0f;
    float drawHeight_ = 0.0f;
    bool fullscreen_ = false;
    bool statsVisible_ = false;
    std::vector<std::string> statsLines_;
    bool renderedThisFrame_ = false;
    double smoothRawTime_ = -1.0;
    double smoothBaseTime_ = 0.0;
    long long smoothAtMs_ = 0;
    long long recreateFailedAt_ = 0;

    void drawStats(NVGcontext* vg, float x, float y, float width, float height) {
        const float fontSize = std::max(13.0f, std::min(18.0f, height * 0.032f));
        const float lineH = fontSize * 1.48f;
        const float pad = fontSize * 0.85f;
        const int fontId = brls::Application::getFont(brls::FONT_REGULAR);
        nvgFontFaceId(vg, fontId);
        nvgFontSize(vg, fontSize);
        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
        float maxW = 0.0f;
        for (const auto& line : statsLines_) {
            float bounds[4] = {0, 0, 0, 0};
            nvgTextBounds(vg, 0.0f, 0.0f, line.c_str(), nullptr, bounds);
            maxW = std::max(maxW, bounds[2] - bounds[0]);
        }
        const float panelW = std::min(maxW + pad * 2.0f, std::max(160.0f, width - 28.0f));
        const float panelH = static_cast<float>(statsLines_.size()) * lineH + pad * 1.7f;
        const float px = x + 14.0f;
        const float py = y + 14.0f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, px, py, panelW, panelH, 10.0f);
        nvgFillColor(vg, nvgRGBA(0, 0, 0, 188));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgRGBA(255, 255, 255, 38));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
        nvgFontSize(vg, fontSize);
        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
        for (size_t i = 0; i < statsLines_.size(); ++i) {
            nvgFillColor(vg, i == 0 ? nvgRGBA(145, 212, 255, 255)
                                    : nvgRGBA(255, 255, 255, 238));
            nvgText(vg, px + pad, py + pad * 0.85f + static_cast<float>(i) * lineH,
                    statsLines_[i].c_str(), nullptr);
        }
    }

    void release() {
        NVGcontext* vg = brls::Application::getNVGContext();
        if (vg != nullptr && image_ != 0) nvgDeleteImage(vg, image_);
        image_ = 0;
        if (texture_ != 0) glDeleteTextures(1, &texture_);
        if (framebuffer_ != 0) glDeleteFramebuffers(1, &framebuffer_);
        texture_ = 0;
        framebuffer_ = 0;
        textureWidth_ = 0;
        textureHeight_ = 0;
        player_ = nullptr;
        danmaku_ = nullptr;
    }

    void recreate(int width, int height) {
        NVGcontext* vg = brls::Application::getNVGContext();
        if (vg == nullptr) return;

        if (image_ != 0) nvgDeleteImage(vg, image_);
        image_ = 0;
        if (texture_ != 0) glDeleteTextures(1, &texture_);
        texture_ = 0;
        if (framebuffer_ != 0) glDeleteFramebuffers(1, &framebuffer_);
        framebuffer_ = 0;
        textureWidth_ = 0;
        textureHeight_ = 0;

        glGenTextures(1, &texture_);
        if (texture_ == 0) return;
        glBindTexture(GL_TEXTURE_2D, texture_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);

        glGenFramebuffers(1, &framebuffer_);
        if (framebuffer_ == 0) return;
        GLint previousFbo = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture_, 0);
        const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFbo));
        if (!complete) {
            Logger::instance().error("player", "video framebuffer incomplete");
            glDeleteFramebuffers(1, &framebuffer_);
            framebuffer_ = 0;
            glDeleteTextures(1, &texture_);
            texture_ = 0;
            return;
        }

        // 1 << 16 is NVG_IMAGE_NODELETE: nanovg must not delete a texture it
        // does not own.
        image_ = nvglCreateImageFromHandleGL3(vg, texture_, width, height, 1 << 16);
        if (image_ == 0) {
            Logger::instance().error("player", "nanovg image from texture failed");
            glDeleteFramebuffers(1, &framebuffer_);
            framebuffer_ = 0;
            glDeleteTextures(1, &texture_);
            texture_ = 0;
            return;
        }
        textureWidth_ = width;
        textureHeight_ = height;
        Logger::instance().info("player", "video target " + std::to_string(width) + "x" +
                                             std::to_string(height));
    }

    void drawDanmaku(NVGcontext* vg, float x, float y, float width, float height) {
        if (danmaku_ == nullptr || player_ == nullptr || danmaku_->empty()) return;
        const DanmakuSettings danmakuSettings = danmaku_->settings();
        if (!danmakuSettings.enabled) return;

        const int fontId = brls::Application::getFont(brls::FONT_REGULAR);
        auto measure = [vg, fontId](const std::string& text, float fontSize) -> float {
            float bounds[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            nvgFontFaceId(vg, fontId);
            nvgFontSize(vg, fontSize);
            nvgTextBounds(vg, 0.0f, 0.0f, text.c_str(), nullptr, bounds);
            return bounds[2] - bounds[0];
        };

        // Clamp danmaku to the actual picture inside the box (letterboxing in
        // windowed mode); in fullscreen the box is the whole screen. The
        // layout itself must use this smaller area so lines enter from the
        // picture's right edge instead of being clipped at the left one.
        float areaX = x;
        float areaY = y;
        float areaW = width;
        float areaH = height;
        if (image_ != 0 && textureWidth_ > 0 && textureHeight_ > 0) {
            const float aspect =
                static_cast<float>(textureWidth_) / static_cast<float>(textureHeight_);
            float drawW = width;
            float drawH = width / aspect;
            if (drawH > height) {
                drawH = height;
                drawW = height * aspect;
            }
            areaX = x + (width - drawW) * 0.5f;
            areaY = y + (height - drawH) * 0.5f;
            areaW = drawW;
            areaH = drawH;
        }

        // mpv's state events arrive at ~10 Hz; extrapolate between them so the
        // scrolling text moves at the display rate instead of stepping.
        const PlaybackState state = player_->state();
        double time = state.time;
        if (state.loaded && !state.paused && !state.buffering) {
            const long long now = nowMs();
            if (state.time != smoothRawTime_) {
                smoothRawTime_ = state.time;
                smoothBaseTime_ = state.time;
                smoothAtMs_ = now;
            } else if (now > smoothAtMs_) {
                const double speed = state.speed > 0.05 ? state.speed : 1.0;
                time = smoothBaseTime_ + static_cast<double>(now - smoothAtMs_) / 1000.0 * speed;
                if (state.duration > 0.0) time = std::min(time, state.duration);
            }
        }
        const std::vector<DanmakuSprite> sprites = danmaku_->layout(time, areaW, areaH, measure);
        if (sprites.empty()) return;

        nvgSave(vg);
        nvgScissor(vg, areaX, areaY, areaW, areaH);
        nvgFontFaceId(vg, fontId);
        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
        for (const DanmakuSprite& sprite : sprites) {
            if (sprite.entry == nullptr || !sprite.visible) continue;
            const float alpha = std::min(1.0f, std::max(0.0f, sprite.alpha));
            if (alpha <= 0.0f) continue;
            const int rgb = sprite.entry->color;
            const NVGcolor fill = nvgRGBA(static_cast<unsigned char>((rgb >> 16) & 0xFF),
                                          static_cast<unsigned char>((rgb >> 8) & 0xFF),
                                          static_cast<unsigned char>(rgb & 0xFF),
                                          static_cast<unsigned char>(255.0f * alpha));
            const float textX = areaX + sprite.x;
            const float textY = areaY + sprite.y;
            nvgFontSize(vg, danmakuSettings.fontSize);
            // A thin shadow keeps light text readable over bright scenes.
            nvgFillColor(vg, nvgRGBA(0, 0, 0, static_cast<unsigned char>(170.0f * alpha)));
            nvgText(vg, textX + 1.5f, textY + 1.5f, sprite.entry->message.c_str(), nullptr);
            nvgFillColor(vg, fill);
            nvgText(vg, textX, textY, sprite.entry->message.c_str(), nullptr);
        }
        nvgRestore(vg);
    }
};

/// A slim playback progress bar (track + filled part + knob).
class ProgressBarView : public brls::View {
public:
    void setProgress(double time, double duration) {
        progress_ = (duration > 0.0) ? static_cast<float>(time / duration) : 0.0f;
        progress_ = std::min(1.0f, std::max(0.0f, progress_));
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override {
        (void)style;
        (void)ctx;
        (void)height;
        if (width <= 4.0f) return;
        const Md3Scheme scheme = currentScheme();
        const float cy = y + height * 0.5f;
        const float trackH = 6.0f;
        const float radius = trackH * 0.5f;

        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, cy - trackH * 0.5f, width, trackH, radius);
        nvgFillColor(vg, nvgColor(scheme.surfaceContainerHighest));
        nvgFill(vg);

        const float filled = std::max(trackH, width * progress_);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, cy - trackH * 0.5f, filled, trackH, radius);
        nvgFillColor(vg, nvgColor(scheme.primary));
        nvgFill(vg);

        const float knobX = x + width * progress_;
        nvgBeginPath(vg);
        nvgCircle(vg, knobX, cy, 7.0f);
        nvgFillColor(vg, nvgColor(scheme.primary));
        nvgFill(vg);
        nvgBeginPath(vg);
        nvgCircle(vg, knobX, cy, 3.0f);
        nvgFillColor(vg, nvgColor(scheme.onPrimary));
        nvgFill(vg);
    }

private:
    float progress_ = 0.0f;
};

/// The fullscreen quick wheel: four directions around the centre, the active
/// one driven by the right stick while L2 is held.
class RadialMenuView : public brls::View {
public:
    RadialMenuView() {
        this->setPositionType(brls::PositionType::ABSOLUTE);
        this->setPositionTop(0);
        this->setPositionLeft(0);
        this->setWidthPercentage(100);
        this->setHeightPercentage(100);
        this->setFocusable(false);
        this->setHideHighlight(true);
    }

    bool active = false;
    int activeDir = -1;  ///< 0 up, 1 right, 2 down, 3 left
    std::array<std::string, 4> labels;

    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override {
        (void)style;
        (void)ctx;
        if (!active) return;
        const Md3Scheme scheme = currentScheme();
        const float cx = x + width * 0.5f;
        const float cy = y + height * 0.5f;
        const float minDim = std::min(width, height);
        const float nodeR = std::max(46.0f, minDim * 0.078f);
        const float ringR = std::max(nodeR * 2.35f, 160.0f);

        // Dim the video behind the wheel.
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillColor(vg, nvgRGBA(0, 0, 0, 150));
        nvgFill(vg);

        // Central plate.
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, ringR + nodeR * 0.45f);
        nvgFillColor(vg, nvgRGBA(20, 20, 24, 185));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgColor(scheme.outlineVariant.withAlpha(0.5f)));
        nvgStrokeWidth(vg, 2.0f);
        nvgStroke(vg);

        const float dx[4] = {0.0f, 1.0f, 0.0f, -1.0f};
        const float dy[4] = {-1.0f, 0.0f, 1.0f, 0.0f};
        const int fontId = brls::Application::getFont(brls::FONT_REGULAR);
        nvgFontFaceId(vg, fontId);
        for (int dir = 0; dir < 4; ++dir) {
            const float nx = cx + dx[dir] * ringR;
            const float ny = cy + dy[dir] * ringR;
            const bool selected = dir == activeDir;
            nvgBeginPath(vg);
            nvgCircle(vg, nx, ny, nodeR);
            nvgFillColor(vg, selected ? nvgColor(scheme.primary)
                                      : nvgColor(scheme.surfaceContainerHigh.withAlpha(0.95f)));
            nvgFill(vg);
            if (selected) {
                nvgBeginPath(vg);
                nvgCircle(vg, nx, ny, nodeR + 5.0f);
                nvgStrokeColor(vg, nvgColor(scheme.primary.withAlpha(0.55f)));
                nvgStrokeWidth(vg, 4.0f);
                nvgStroke(vg);
            }

            const std::string& label = labels[static_cast<size_t>(dir)];
            const std::string shown = label.empty() ? "无操作" : label;
            // Fit up to four CJK characters in the node.
            float fontSize = nodeR * 0.34f;
            const size_t codePoints = utf8Length(shown);
            if (codePoints > 4) fontSize = nodeR * 0.30f;
            if (codePoints > 6) fontSize = nodeR * 0.24f;
            nvgFontSize(vg, fontSize);
            nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgFillColor(vg,
                         nvgColor(selected ? scheme.onPrimary : scheme.onSurface));
            nvgText(vg, nx, ny + 1.0f, shown.c_str(), nullptr);
        }

        nvgFontSize(vg, 18.0f);
        nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 220));
        nvgText(vg, cx, cy - 12.0f, "快捷轮盘", nullptr);
        nvgFontSize(vg, 14.0f);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 150));
        nvgText(vg, cx, cy + 14.0f, "右摇杆选择 · 松开 L2 执行", nullptr);
    }
};

/// Center toast (seek amount, skip), pause badge and buffering indicator with
/// the measured network speed.
class PlayerOsdView : public brls::View {
public:
    PlayerOsdView() {
        this->setPositionType(brls::PositionType::ABSOLUTE);
        this->setPositionTop(0);
        this->setPositionLeft(0);
        this->setWidthPercentage(100);
        this->setHeightPercentage(100);
        this->setFocusable(false);
        this->setHideHighlight(true);
    }

    void showToast(const std::string& text, int durationMs = 900) {
        toast_ = text;
        toastUntil_ = nowMs() + durationMs;
    }

    std::string toast_;
    long long toastUntil_ = 0;
    bool buffering_ = false;
    std::string bufferText_;
    bool pausedBadge_ = false;

    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override {
        (void)style;
        (void)ctx;
        const int fontId = brls::Application::getFont(brls::FONT_REGULAR);

        if (!toast_.empty() && nowMs() < toastUntil_) {
            drawPill(vg, fontId, x + width * 0.5f, y + height * 0.5f, toast_, 30.0f,
                     nvgRGBA(0, 0, 0, 195), nvgRGBA(255, 255, 255, 255));
        }
        if (buffering_ && !bufferText_.empty()) {
            drawPill(vg, fontId, x + width * 0.5f, y + height * 0.075f, bufferText_, 22.0f,
                     nvgRGBA(0, 0, 0, 185), nvgRGBA(255, 255, 255, 240));
        }
        if (pausedBadge_) {
            // Two pause bars, centered.
            const float cx = x + width * 0.5f;
            const float cy = y + height * 0.5f;
            const float barW = 16.0f;
            const float barH = 54.0f;
            nvgBeginPath(vg);
            nvgCircle(vg, cx, cy, 58.0f);
            nvgFillColor(vg, nvgRGBA(0, 0, 0, 165));
            nvgFill(vg);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, cx - barW - 4.0f, cy - barH * 0.5f, barW, barH, 4.0f);
            nvgRoundedRect(vg, cx + 4.0f, cy - barH * 0.5f, barW, barH, 4.0f);
            nvgFillColor(vg, nvgRGBA(255, 255, 255, 240));
            nvgFill(vg);
        }
    }

private:
    void drawPill(NVGcontext* vg, int fontId, float cx, float cy, const std::string& text,
                  float fontSize, NVGcolor bg, NVGcolor fg) {
        nvgFontFaceId(vg, fontId);
        nvgFontSize(vg, fontSize);
        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        float bounds[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        nvgTextBounds(vg, 0.0f, 0.0f, text.c_str(), nullptr, bounds);
        const float textW = bounds[2] - bounds[0];
        const float padX = fontSize * 0.9f;
        const float pillH = fontSize * 2.0f;
        const float pillW = textW + padX * 2.0f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx - pillW * 0.5f, cy - pillH * 0.5f, pillW, pillH, pillH * 0.5f);
        nvgFillColor(vg, bg);
        nvgFill(vg);
        nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFillColor(vg, fg);
        nvgText(vg, cx, cy + 1.0f, text.c_str(), nullptr);
    }
};

/// The player screen: video, danmaku, progress bar, controls, fullscreen
/// controls and the quick wheel.
class PlayerOverlay : public Overlay {
public:
    PlayerOverlay(Shell* shell, const BangumiItem& item, const std::string& pluginName,
                  const std::string& episodeUrl, const std::string& episodeName, int episodeIndex,
                  const std::vector<std::string>& roadEpisodes,
                  const std::vector<std::string>& roadNames, const std::string& roadName,
                  const std::string& sourceUrl = "", double initialPosition = 0.0)
        : Overlay(item.displayName()),
          shell_(shell),
          item_(item),
          pluginName_(pluginName),
          episodeUrl_(episodeUrl),
          episodeName_(episodeName),
          episodeIndex_(episodeIndex),
          roadEpisodes_(roadEpisodes),
          roadNames_(roadNames),
          roadName_(roadName),
          sourceUrl_(sourceUrl),
          pendingSeekSeconds_(initialPosition),
          pendingSeekDone_(initialPosition <= 1.0) {
        playUrl_ = episodeUrl;
        auto* content = this->content();
        useLogStyle_ = Settings::instance().getString(settings::kPlayerLoadingStyle, "log") != "animation";

        refreshTitle();

        // The video surface: mpv's frames and the danmaku are drawn into it,
        // with a loading layer on top until the first picture arrives.
        videoArea = new brls::Box(brls::Axis::COLUMN);
        videoArea->setGrow(1.0f);
        videoArea->setShrink(1.0f);
        videoArea->setMinHeight(0.0f);
        videoArea->setWidthPercentage(100);
        videoArea->setCornerRadius(shape::cornerLarge);
        videoArea->setBackgroundColor(nvgRGBA(0, 0, 0, 255));

        videoView = new VideoView();
        videoArea->addView(videoView);

        loadingPanel = new brls::Box(brls::Axis::COLUMN);
        loadingPanel->setPositionType(brls::PositionType::ABSOLUTE);
        loadingPanel->setPositionTop(0);
        loadingPanel->setPositionLeft(0);
        loadingPanel->setWidthPercentage(100);
        loadingPanel->setHeightPercentage(100);
        loadingPanel->setCornerRadius(shape::cornerLarge);
        loadingPanel->setBackgroundColor(nvgRGBA(10, 10, 12, 238));
        loadingPanel->setAlignItems(brls::AlignItems::CENTER);
        loadingPanel->setJustifyContent(brls::JustifyContent::CENTER);
        loadingPanel->setPadding(space::lg, space::xl, space::lg, space::xl);

        auto* loadingInner = new brls::Box(brls::Axis::COLUMN);
        loadingInner->setWidthPercentage(100);
        loadingInner->setAlignItems(brls::AlignItems::CENTER);
        loadingInner->setJustifyContent(brls::JustifyContent::CENTER);

        loadingSpinner = new brls::ProgressSpinner();
        loadingSpinner->setWidth(54.0f);
        loadingSpinner->setHeight(54.0f);
        loadingInner->addView(loadingSpinner);

        loadingTitle = new brls::Label();
        loadingTitle->setText("正在准备播放器…");
        loadingTitle->setFontSize(type::titleLarge);
        loadingTitle->setTextColor(nvgRGBA(255, 255, 255, 255));
        loadingTitle->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        loadingTitle->setMarginTop(space::md);
        loadingTitle->setWidthPercentage(100);
        loadingInner->addView(loadingTitle);

        loadingLogLabel = new brls::Label();
        loadingLogLabel->setFontSize(type::bodySmall);
        loadingLogLabel->setTextColor(nvgRGBA(235, 235, 240, 235));
        loadingLogLabel->setHorizontalAlign(brls::HorizontalAlign::LEFT);
        loadingLogLabel->setMarginTop(space::md);
        loadingLogLabel->setWidthPercentage(100);
        loadingInner->addView(loadingLogLabel);

        loadingPanel->addView(loadingInner);
        videoArea->addView(loadingPanel);
        content->addView(videoArea);

        // Progress row: the bar and the clock / buffering speed.
        progressRow = new brls::Box(brls::Axis::ROW);
        progressRow->setWidthPercentage(100);
        progressRow->setAlignItems(brls::AlignItems::CENTER);
        progressRow->setMarginTop(space::sm);
        progressRow->setPadding(0, space::xs, 0, space::xs);

        progressBar = new ProgressBarView();
        progressBar->setGrow(1.0f);
        progressBar->setShrink(1.0f);
        progressBar->setHeight(24.0f);
        progressRow->addView(progressBar);

        timeLabel = new brls::Label();
        timeLabel->setText("00:00 / 00:00");
        timeLabel->setFontSize(type::bodyMedium);
        timeLabel->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        timeLabel->setMarginLeft(space::md);
        timeLabel->setSingleLine(true);
        timeLabel->setShrink(0.0f);
        progressRow->addView(timeLabel);
        content->addView(progressRow);

        // The transport strip: status on the left, pill buttons on the right.
        transportRow = new brls::Box(brls::Axis::ROW);
        transportRow->setWidthPercentage(100);
        transportRow->setAlignItems(brls::AlignItems::CENTER);
        transportRow->setMarginTop(space::xs);
        transportRow->setPadding(space::xs, space::sm, space::xs, space::sm);
        transportRow->setCornerRadius(shape::cornerLarge);
        transportRow->setBackgroundColor(nvgColor(currentScheme().surfaceContainerLow));

        statusLabel = new brls::Label();
        statusLabel->setText("正在准备播放器…");
        statusLabel->setFontSize(type::bodySmall);
        statusLabel->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        statusLabel->setSingleLine(true);
        statusLabel->setGrow(1.0f);
        statusLabel->setShrink(1.0f);
        transportRow->addView(statusLabel);

        auto addButton = [this](const std::string& text,
                                              std::function<void()> action) {
            auto* button = new brls::Button();
            button->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
            button->setText(text);
            button->setMarginLeft(space::xs);
            button->registerClickAction([action](brls::View*) {
                action();
                return true;
            });
            transportButtons_.push_back(button);
            transportRow->addView(button);
        };
        addButton("弹幕", [this]() { toggleDanmaku(); });
        addButton("倍速", [this]() { pickSpeed(); });
        addButton("选集", [this]() { openEpisodePicker(); });
        content->addView(transportRow);

        // Fullscreen bottom panel: progress bar + time + hints. Toggled with
        // the triangle button.
        fsPanel = new brls::Box(brls::Axis::COLUMN);
        fsPanel->setPositionType(brls::PositionType::ABSOLUTE);
        fsPanel->setPositionBottom(0);
        fsPanel->setPositionLeft(0);
        fsPanel->setWidthPercentage(100);
        fsPanel->setPadding(space::md, layout::sidePadding, space::lg, layout::sidePadding);
        fsPanel->setBackgroundColor(nvgRGBA(0, 0, 0, 165));
        fsPanel->setVisibility(brls::Visibility::GONE);

        auto* fsRow = new brls::Box(brls::Axis::ROW);
        fsRow->setWidthPercentage(100);
        fsRow->setAlignItems(brls::AlignItems::CENTER);
        fsProgress_ = new ProgressBarView();
        fsProgress_->setGrow(1.0f);
        fsProgress_->setShrink(1.0f);
        fsProgress_->setHeight(24.0f);
        fsRow->addView(fsProgress_);
        fsTimeLabel_ = new brls::Label();
        fsTimeLabel_->setText("00:00 / 00:00");
        fsTimeLabel_->setFontSize(type::bodyLarge);
        fsTimeLabel_->setTextColor(nvgRGBA(255, 255, 255, 245));
        fsTimeLabel_->setMarginLeft(space::md);
        fsTimeLabel_->setSingleLine(true);
        fsTimeLabel_->setShrink(0.0f);
        fsRow->addView(fsTimeLabel_);
        fsPanel->addView(fsRow);

        fsStatusLabel_ = new brls::Label();
        fsStatusLabel_->setText("");
        fsStatusLabel_->setFontSize(type::bodySmall);
        fsStatusLabel_->setTextColor(nvgRGBA(235, 235, 240, 225));
        fsStatusLabel_->setMarginTop(space::xs);
        fsStatusLabel_->setWidthPercentage(100);
        fsPanel->addView(fsStatusLabel_);

        fsHintLabel_ = new brls::Label();
        fsHintLabel_->setText("× 暂停/继续   ○ 退出全屏   △ 进度条   L2 快捷轮盘   L1/R1 快退/快进");
        fsHintLabel_->setFontSize(type::bodySmall);
        fsHintLabel_->setTextColor(nvgRGBA(235, 235, 240, 190));
        fsHintLabel_->setMarginTop(space::xxs);
        fsHintLabel_->setWidthPercentage(100);
        fsPanel->addView(fsHintLabel_);
        this->addView(fsPanel);

        osd_ = new PlayerOsdView();
        this->addView(osd_);
        radial_ = new RadialMenuView();
        this->addView(radial_);
        updateWheelConfig();

        // The player owns its own actions and hints while it is up.
        this->registerAction("确认", brls::BUTTON_A, [this](brls::View*) {
            if (radial_->active) return true;
            if (fullscreen_) {
                togglePlayPause();
            } else {
                enterFullscreen();
            }
            return true;
        });
        this->registerAction("返回", brls::BUTTON_B, [this](brls::View*) {
            if (radial_->active) return true;
            if (fullscreen_) {
                exitFullscreen();
            } else {
                stop();
                if (shell_ != nullptr) shell_->popOverlay();
            }
            return true;
        });
        this->registerAction("进度条", brls::BUTTON_Y, [this](brls::View*) {
            if (radial_->active) return true;
            if (fullscreen_) toggleFsProgress();
            return true;
        });
        this->registerAction("快退 10 秒", brls::BUTTON_LB, [this](brls::View*) {
            if (!radial_->active) seekBy(-10.0);
            return true;
        });
        this->registerAction("快进 10 秒", brls::BUTTON_RB, [this](brls::View*) {
            if (!radial_->active) seekBy(10.0);
            return true;
        });
        // Consume L2 so borealis does not play the "unhandled button" sound;
        // the quick wheel itself is polled in updateRadial().
        this->registerAction("快捷轮盘", brls::BUTTON_LT, [](brls::View*) { return true; }, true);

        setCloseCallback([this]() {
            stop();
            if (shell_ != nullptr) shell_->popOverlay();
        });

        showLoading("正在准备播放器…");
        if (useLogStyle_) {
            logLine("进入播放页: " + (episodeName_.empty() ? episodeUrl_ : episodeName_));
            logLine("解析起点: " + episodeUrl_);
        }
        updateHints();
    }

    ~PlayerOverlay() override {
        stop();
    }

    /// Called by the open helpers after the overlay is in the tree, so the
    /// first frame (the loading layer) is drawn before mpv is initialised.
    void begin() {
        auto aliveFlag = alive;
        // Let one frame draw the loading layer before mpv initialises, so the
        // screen never looks frozen and a native crash is not mis-attributed
        // to pushing the overlay.
        brls::delay(16, [this, aliveFlag]() {
            if (!aliveFlag->load()) return;
            start();
        });
    }

    void stop() {
        if (stopped_) return;
        stopped_ = true;
        alive->store(false);
        ++playGeneration_;
        if (player_ && playbackStarted_) {
            // Only save real progress: stopping while the episode is still
            // loading (time 0) must not overwrite the previous watch position.
            const PlaybackState state = player_->state();
            if (state.time > 1.0) saveHistory(state.time, state.duration);
        }
        if (subscribed) {
            brls::Application::getRunLoopEvent()->unsubscribe(runLoopSub_);
            brls::Application::getPreFrameEvent()->unsubscribe(preFrameSub_);
            subscribed = false;
        }
        if (videoView != nullptr) videoView->attach(nullptr, nullptr);
        if (player_) {
            player_->stop();
            player_.reset();
        }
        danmaku_.reset();
    }

private:
    Shell* shell_ = nullptr;
    BangumiItem item_;
    std::string pluginName_;
    std::string episodeUrl_;
    std::string episodeName_;
    int episodeIndex_ = 0;
    std::vector<std::string> roadEpisodes_;
    std::vector<std::string> roadNames_;
    std::string roadName_;
    std::string sourceUrl_;
    std::string playUrl_;
    double pendingSeekSeconds_ = 0.0;
    bool pendingSeekDone_ = true;
    bool showStats_ = false;
    bool statsApplied_ = false;
    long long lastStatsAtMs_ = 0;

    brls::Box* videoArea = nullptr;
    VideoView* videoView = nullptr;
    brls::Box* loadingPanel = nullptr;
    brls::ProgressSpinner* loadingSpinner = nullptr;
    brls::Label* loadingTitle = nullptr;
    brls::Label* loadingLogLabel = nullptr;
    brls::Box* progressRow = nullptr;
    ProgressBarView* progressBar = nullptr;
    brls::Label* timeLabel = nullptr;
    brls::Box* transportRow = nullptr;
    brls::Label* statusLabel = nullptr;
    std::vector<brls::Button*> transportButtons_;
    brls::Box* fsPanel = nullptr;
    ProgressBarView* fsProgress_ = nullptr;
    brls::Label* fsTimeLabel_ = nullptr;
    brls::Label* fsStatusLabel_ = nullptr;
    brls::Label* fsHintLabel_ = nullptr;
    PlayerOsdView* osd_ = nullptr;
    RadialMenuView* radial_ = nullptr;
    std::array<std::string, 4> wheelActions_;
    std::string lastBufferText_;
    std::unique_ptr<MpvPlayer> player_;
    std::unique_ptr<DanmakuEngine> danmaku_;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    brls::VoidEvent::Subscription runLoopSub_;
    brls::VoidEvent::Subscription preFrameSub_;
    bool subscribed = false;
    bool stopped_ = false;
    bool useLogStyle_ = true;
    bool loadingVisible_ = true;
    bool playbackStarted_ = false;
    bool playbackFailed_ = false;
    bool fullscreen_ = false;
    bool fsProgressVisible_ = true;
    bool wheelLatched_ = false;
    int radialLatchDir_ = -1;
    brls::View* lastFocus_ = nullptr;
    double lastSavedPosition = 0.0;
    int playGeneration_ = 0;
    PlaybackState lastState_;
    long long lastStateAtMs_ = 0;
    std::string lastPlaybackError_;
    long long lastPlaybackErrorAt_ = 0;
    std::vector<std::string> logLines_;
    std::string loadingTitleText_ = "正在准备播放器…";

    static std::string clockText() {
        std::time_t now = std::time(nullptr);
        std::tm parts{};
        ::localtime_r(&now, &parts);
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d", parts.tm_hour, parts.tm_min,
                      parts.tm_sec);
        return std::string(buffer);
    }

    void refreshTitle() {
        std::string title = item_.displayName();
        if (!episodeName_.empty()) title += " · " + episodeName_;
        this->setTitle(title);
    }

    void updateWheelConfig() {
        wheelActions_[0] = quickWheelSlot(settings::kQuickWheelUp, "danmaku");
        wheelActions_[1] = quickWheelSlot(settings::kQuickWheelRight, "next");
        wheelActions_[2] = quickWheelSlot(settings::kQuickWheelDown, "skip");
        wheelActions_[3] = quickWheelSlot(settings::kQuickWheelLeft, "prev");
        if (radial_ == nullptr) return;
        radial_->labels[0] = quickWheelActionLabel(wheelActions_[0]);
        radial_->labels[1] = quickWheelActionLabel(wheelActions_[1]);
        radial_->labels[2] = quickWheelActionLabel(wheelActions_[2]);
        radial_->labels[3] = quickWheelActionLabel(wheelActions_[3]);
    }

    void updateHints() {
        if (fullscreen_) return;
        const bool onVideo = brls::Application::getCurrentFocus() == videoView;
        this->setHints({{brls::BUTTON_A, onVideo ? "全屏" : "确认"},
                        {brls::BUTTON_LB, "快退 10 秒"},
                        {brls::BUTTON_RB, "快进 10 秒"},
                        {brls::BUTTON_B, "返回"}});
    }

    void rebuildLogLabel() {
        if (loadingLogLabel == nullptr) return;
        if (!useLogStyle_) {
            loadingLogLabel->setVisibility(brls::Visibility::GONE);
            loadingLogLabel->setText("");
            return;
        }
        loadingLogLabel->setVisibility(brls::Visibility::VISIBLE);
        // Keep the newest lines that fit above the transport row at every UI
        // scale. Each line is one wrapped line at bodySmall's 12-14 px size.
        const float logicalH = static_cast<float>(brls::Application::ORIGINAL_WINDOW_HEIGHT);
        int maxLines = static_cast<int>((logicalH * 0.42f) / 24.0f);
        maxLines = std::max(6, std::min(14, maxLines));
        std::string text;
        const size_t start = logLines_.size() > static_cast<size_t>(maxLines)
                                 ? logLines_.size() - static_cast<size_t>(maxLines)
                                 : 0;
        for (size_t i = start; i < logLines_.size(); ++i) {
            if (!text.empty()) text += "\n";
            text += utf8Truncate(logLines_[i], 120);
        }
        loadingLogLabel->setText(text);
    }

    void logLine(const std::string& message) {
        const std::string line = "[" + clockText() + "] " + message;
        logLines_.push_back(line);
        if (logLines_.size() > 160) logLines_.erase(logLines_.begin(), logLines_.begin() + 40);
        Logger::instance().info("player", message);
        rebuildLogLabel();
    }

    void showLoading(const std::string& title) {
        loadingVisible_ = true;
        loadingTitleText_ = title;
        if (loadingPanel != nullptr) loadingPanel->setVisibility(brls::Visibility::VISIBLE);
        if (loadingSpinner != nullptr) {
            loadingSpinner->setVisibility(useLogStyle_ ? brls::Visibility::GONE
                                                       : brls::Visibility::VISIBLE);
        }
        if (loadingTitle != nullptr) {
            loadingTitle->setText(title);
            loadingTitle->setVisibility(brls::Visibility::VISIBLE);
            loadingTitle->setTextColor(nvgRGBA(255, 255, 255, 255));
        }
        if (statusLabel != nullptr) statusLabel->setText(title);
        if (fsStatusLabel_ != nullptr && fullscreen_) fsStatusLabel_->setText(title);
        rebuildLogLabel();
    }

    void hideLoading() {
        loadingVisible_ = false;
        if (loadingPanel != nullptr) loadingPanel->setVisibility(brls::Visibility::GONE);
    }

    void showPlaybackError(const std::string& message) {
        const long long now = nowMs();
        if (message == lastPlaybackError_ && now - lastPlaybackErrorAt_ < 2500) return;
        lastPlaybackError_ = message;
        lastPlaybackErrorAt_ = now;
        playbackStarted_ = false;
        playbackFailed_ = true;
        showLoading("播放失败");
        if (loadingTitle != nullptr) loadingTitle->setTextColor(nvgRGBA(255, 138, 128, 255));
        logLine("播放失败: " + message);
        if (statusLabel != nullptr) {
            statusLabel->setText("播放失败：" + utf8Truncate(message, 90));
        }
        if (fsStatusLabel_ != nullptr) {
            fsStatusLabel_->setText("播放失败：" + utf8Truncate(message, 90));
        }
        // Stop the failed item; otherwise mpv with keep-open reports the same
        // loading error again and again.
        if (player_) player_->stop();
    }

    void start() {
        if (stopped_ || !alive->load()) return;
        markStage("animes5: player-start");
        try {
            player_ = std::make_unique<MpvPlayer>();
            if (!player_->initialize()) {
                showPlaybackError("播放器初始化失败");
                return;
            }
            logLine("mpv 初始化完成");

            danmaku_ = std::make_unique<DanmakuEngine>();
            danmaku_->setSettings(DanmakuSettings::fromSettings());

            // The render context has to exist before the first file is loaded.
            if (!player_->createRenderContext(
                    +[](void*, const char* name) -> void* { return SDL_GL_GetProcAddress(name); },
                    nullptr)) {
                showPlaybackError("视频渲染初始化失败");
                return;
            }
            logLine("视频渲染上下文已创建");
            if (videoView != nullptr) videoView->attach(player_.get(), danmaku_.get());
            preFrameSub_ = brls::Application::getPreFrameEvent()->subscribe([this]() {
                if (!alive->load()) return;
                if (videoView != nullptr) videoView->update();
            });
            runLoopSub_ = brls::Application::getRunLoopEvent()->subscribe([this]() {
                if (!alive->load()) return;
                if (videoView != nullptr) videoView->reportSwapIfRendered();
                tickPlayback();
            });
            subscribed = true;

            // The settings the player page owns.
            Settings& settings = Settings::instance();
            player_->setHardwareDecode(settings.getBool(settings::kPlayerHardwareDecode, true));
            player_->setVolume(settings.getInt(settings::kPlayerVolume, 100));
            player_->setSpeed(settings.getDouble(settings::kPlayerSpeed, 1.0));

            // Super resolution is hidden for now; it is not applied even if
            // an earlier version left it switched on.
            player_->clearShader();

            bindPlayerCallbacks(playGeneration_);

            if (pendingSeekSeconds_ > 1.0) {
                logLine("准备恢复上次观看位置: " +
                        formatClock(static_cast<int>(std::lround(pendingSeekSeconds_))));
            }
            if (item_.id <= 0) {
                // Playback test: item.id 0 means a bundled clip, not an
                // episode of a rule; open it directly without danmaku.
                openTestEpisode();
            } else {
                resolveAndPlay();
            }
        } catch (const std::exception& error) {
            Logger::instance().error("player", std::string("start failed: ") + error.what());
            showPlaybackError(std::string("初始化异常: ") + error.what());
        } catch (...) {
            showPlaybackError("初始化时出现未知错误");
        }
    }

    /// Binds mpv's state / error callbacks to the current playback generation.
    /// Callbacks queued by the previous episode are dropped after a switch.
    void bindPlayerCallbacks(int generation) {
        if (!player_) return;
        auto aliveFlag = alive;
        player_->setStateCallback([this, aliveFlag, generation](const PlaybackState& state) {
            // mpv reports progress from its own event thread; every UI write
            // is queued onto the main thread.
            brls::sync([this, aliveFlag, generation, state]() {
                if (!aliveFlag->load() || stopped_ || generation != playGeneration_) return;
                updateStatus(state);
            });
        });
        player_->setErrorCallback([this, aliveFlag, generation](const std::string& message) {
            brls::sync([this, aliveFlag, generation, message]() {
                if (!aliveFlag->load() || stopped_ || generation != playGeneration_) return;
                showPlaybackError(message.empty() ? "未知错误" : message);
            });
        });
    }

    std::map<std::string, std::string> playbackHeaders() const {
        std::map<std::string, std::string> headers;
        // Always speak with the same browser identity the resolver used: some
        // CDNs reject libmpv's default UA. Do not add a Referer by default:
        // QQ/Douyin video hosts answer 404 to a foreign Referer, and every
        // tested HLS host plays without one. A rule that explicitly declares
        // a referer still gets it.
        std::string agent = HttpClient::instance().userAgent();
        Plugin rule;
        if (PluginRepository::instance().find(pluginName_, rule)) {
            if (!rule.userAgent.empty()) agent = rule.userAgent;
            if (!rule.referer.empty()) headers["referer"] = rule.referer;
        }
        headers["user-agent"] = agent;
        return headers;
    }

    void openTestEpisode() {
        if (player_ == nullptr) return;
        const int generation = ++playGeneration_;
        bindPlayerCallbacks(generation);
        playbackStarted_ = false;
        playbackFailed_ = false;
        lastPlaybackError_.clear();
        lastPlaybackErrorAt_ = 0;
        lastState_ = PlaybackState{};
        pendingSeekDone_ = true;
        osd_->buffering_ = false;
        osd_->bufferText_.clear();
        lastBufferText_.clear();
        showLoading("正在打开测试视频…");
        logLine("打开测试视频: " + episodeName_ + " · " + episodeUrl_);
        playUrl_ = episodeUrl_;
        std::map<std::string, std::string> headers;
        headers["user-agent"] = HttpClient::instance().userAgent();
        player_->open(episodeUrl_, headers);
        player_->setPaused(false);
    }

    void resolveAndPlay() {
        markStage("animes5: player-resolve");
        const int generation = ++playGeneration_;
        bindPlayerCallbacks(generation);
        playbackStarted_ = false;
        playbackFailed_ = false;
        lastPlaybackError_.clear();
        lastPlaybackErrorAt_ = 0;
        osd_->buffering_ = false;
        osd_->bufferText_.clear();
        lastBufferText_.clear();
        showLoading("正在解析播放地址…");
        if (player_ == nullptr) return;

        const std::string pageUrl = episodeUrl_;
        const std::string pluginName = pluginName_;
        const int index = episodeIndex_;
        const int bangumiId = item_.id;
        const std::string titleCn = item_.nameCn;
        const std::string titleOriginal = item_.name;
        const std::map<std::string, std::string> headers = playbackHeaders();
        auto aliveFlag = alive;

        // Danmaku matching is independent of the media resolver; start it in
        // parallel so a slow danmaku API does not delay the picture.
        ThreadPool::instance().post([this, aliveFlag, generation, bangumiId, index, titleCn,
                                     titleOriginal]() {
            std::vector<DanmakuEntry> entries;
            std::string source;
            try {
                entries = DanmakuRepository::instance().forBangumiEpisode(
                    bangumiId, index + 1, titleCn, titleOriginal, &source);
            } catch (const std::exception& error) {
                Logger::instance().warn("danmaku", std::string("lookup failed: ") + error.what());
            } catch (...) {
            }
            brls::sync([this, aliveFlag, generation, entries = std::move(entries), source]() {
                if (!aliveFlag->load() || generation != playGeneration_ || !danmaku_) return;
                danmaku_->setEntries(entries);
                if (!entries.empty()) {
                    logLine("弹幕已加载: " + std::to_string(entries.size()) + " 条（" + source + "）");
                    const bool shown =
                        danmaku_ && danmaku_->settings().enabled;
                    osd_->showToast("弹幕已加载 " + std::to_string(entries.size()) + " 条（" +
                                        source + "）" + (shown ? "" : " · 显示已关闭"),
                                    2000);
                } else if (!anyDanmakuSourceEnabled()) {
                    logLine("未启用任何弹幕源");
                    osd_->showToast("未启用弹幕源，请在弹幕设置中开启", 2200);
                } else {
                    logLine("未找到该集的弹幕");
                    osd_->showToast("未找到该集的弹幕", 1800);
                }
            });
        });

        ThreadPool::instance().post([this, aliveFlag, generation, pageUrl, headers]() {
            MediaResolveResult result = MediaResolver::resolve(
                pageUrl, headers,
                [this, aliveFlag, generation](const std::string& line) {
                    brls::sync([this, aliveFlag, generation, line]() {
                        if (!aliveFlag->load() || generation != playGeneration_ || stopped_) return;
                        logLine(line);
                        if (loadingVisible_ && statusLabel != nullptr) {
                            statusLabel->setText(utf8Truncate(line, 90));
                        }
                    });
                });
            brls::sync([this, aliveFlag, generation, result = std::move(result), headers]() {
                if (!aliveFlag->load() || generation != playGeneration_ || stopped_ || !player_) {
                    return;
                }
                if (!result.okResult()) {
                    // The resolver already logged the last failure line; put
                    // its reason in the title too so it is readable at a glance.
                    showPlaybackError(result.error.empty() ? "没有解析出可播放的视频地址"
                                                           : result.error);
                    return;
                }
                showLoading("正在缓冲视频…");
                logLine("交给播放器加载: " + result.url);
                markStage("animes5: player-open");
                playUrl_ = result.url;
                player_->open(result.url, headers);
                player_->setPaused(false);
            });
        });
    }

    void tickPlayback() {
        // Focus changes swap the hint bar between "全屏" and "确认".
        brls::View* focus = brls::Application::getCurrentFocus();
        if (focus != lastFocus_) {
            lastFocus_ = focus;
            updateHints();
        }
        // Advance the progress bar between mpv's state events, without
        // querying mpv from the UI thread (a synchronous property read can
        // block while the core thread is handing over a frame).
        const double duration = lastState_.duration;
        if (duration > 0.0) {
            double time = lastState_.time;
            if (playbackStarted_ && !lastState_.paused && !lastState_.buffering) {
                const double elapsed =
                    static_cast<double>(nowMs() - lastStateAtMs_) / 1000.0;
                const double speed = lastState_.speed > 0.05 ? lastState_.speed : 1.0;
                time += std::max(0.0, elapsed) * speed;
            }
            time = std::min(time, duration);
            if (progressBar != nullptr) progressBar->setProgress(time, duration);
            if (fsProgress_ != nullptr) fsProgress_->setProgress(time, duration);
        }
        updateVideoStats();
        updateRadial();
    }

    bool focusInsideOverlay() const {
        for (brls::View* view = brls::Application::getCurrentFocus(); view != nullptr;
             view = view->getParent()) {
            if (view == this) return true;
        }
        return false;
    }

    void updateRadial() {
        if (radial_ == nullptr) return;
        if (!focusInsideOverlay()) {
            // A picker / keyboard Activity (or another overlay) is on top: do
            // not act on a held L2 while the user is in that dialog.
            if (radial_->active) cancelRadial();
            return;
        }
        const brls::ControllerState& state = brls::Application::getControllerState();
        const bool l2 = state.buttons[brls::BUTTON_LT];
        if (fullscreen_ && l2) {
            if (!radial_->active) {
                updateWheelConfig();
                radial_->active = true;
                radial_->activeDir = -1;
                radialLatchDir_ = -1;
            }
            const float ax = state.axes[brls::RIGHT_X];
            const float ay = state.axes[brls::RIGHT_Y];
            if (std::fabs(ax) > 0.42f || std::fabs(ay) > 0.42f) {
                if (std::fabs(ax) >= std::fabs(ay)) {
                    radialLatchDir_ = ax > 0.0f ? 1 : 3;
                } else {
                    radialLatchDir_ = ay < 0.0f ? 0 : 2;
                }
            }
            // Latch the last chosen direction until the stick picks another
            // one, so letting the stick center before releasing L2 still runs
            // the highlighted action.
            radial_->activeDir = radialLatchDir_;
            wheelLatched_ = true;
        } else if (radial_ != nullptr && radial_->active) {
            const int dir = radialLatchDir_;
            radial_->active = false;
            radial_->activeDir = -1;
            radialLatchDir_ = -1;
            if (wheelLatched_ && dir >= 0 && fullscreen_) {
                applyWheelAction(wheelActions_[static_cast<size_t>(dir)]);
            }
            wheelLatched_ = false;
        }
    }

    void cancelRadial() {
        if (radial_ == nullptr) return;
        radial_->active = false;
        radial_->activeDir = -1;
        radialLatchDir_ = -1;
        wheelLatched_ = false;
    }

    void applyWheelAction(const std::string& action) {
        if (action == "danmaku") {
            toggleDanmaku();
        } else if (action == "skip") {
            const int seconds = quickSkipSeconds();
            seekBy(static_cast<double>(seconds));
        } else if (action == "prev") {
            playAdjacent(-1);
        } else if (action == "next") {
            playAdjacent(1);
        } else if (action == "seek_back") {
            seekBy(-10.0);
        } else if (action == "seek_forward") {
            seekBy(10.0);
        } else if (action == "pause") {
            togglePlayPause();
        } else if (action == "episodes") {
            openEpisodePicker();
        } else if (action == "stats") {
            showStats_ = !showStats_;
            lastStatsAtMs_ = 0;
            updateVideoStats();
            if (osd_ != nullptr) {
                osd_->showToast(showStats_ ? "视频信息已开启" : "视频信息已关闭", 900);
            }
        }
    }

    void seekBy(double seconds) {
        if (player_) player_->seekRelative(seconds);
        if (std::isfinite(lastState_.time)) {
            lastSavedPosition = std::max(0.0, lastState_.time + seconds);
        }
        const int value = static_cast<int>(std::lround(seconds));
        std::string text = (value >= 0 ? "+" : "") + std::to_string(value) + " 秒";
        if (osd_ != nullptr) osd_->showToast(text);
    }

    void togglePlayPause() {
        if (!player_) return;
        player_->togglePause();
    }

    void toggleFsProgress() {
        fsProgressVisible_ = !fsProgressVisible_;
        if (fsPanel != nullptr) {
            fsPanel->setVisibility(fullscreen_ && fsProgressVisible_ ? brls::Visibility::VISIBLE
                                                                     : brls::Visibility::GONE);
        }
    }

    void enterFullscreen() {
        if (fullscreen_) return;
        fullscreen_ = true;
        cancelRadial();
        this->setChromeVisible(false);
        if (progressRow != nullptr) progressRow->setVisibility(brls::Visibility::GONE);
        if (transportRow != nullptr) transportRow->setVisibility(brls::Visibility::GONE);
        for (auto* button : transportButtons_) button->setFocusable(false);
        videoArea->setCornerRadius(0.0f);
        videoView->setFullscreen(true);
        loadingPanel->setCornerRadius(0.0f);
        fsProgressVisible_ = true;
        if (fsPanel != nullptr) fsPanel->setVisibility(brls::Visibility::VISIBLE);
        if (osd_ != nullptr) {
            osd_->showToast("已进入全屏", 900);
            osd_->pausedBadge_ = lastState_.loaded && lastState_.paused;
        }
        brls::Application::giveFocus(videoView);
    }

    void exitFullscreen() {
        if (!fullscreen_) return;
        cancelRadial();
        fullscreen_ = false;
        this->setChromeVisible(true);
        if (progressRow != nullptr) progressRow->setVisibility(brls::Visibility::VISIBLE);
        if (transportRow != nullptr) transportRow->setVisibility(brls::Visibility::VISIBLE);
        for (auto* button : transportButtons_) button->setFocusable(true);
        videoArea->setCornerRadius(shape::cornerLarge);
        videoView->setFullscreen(false);
        loadingPanel->setCornerRadius(shape::cornerLarge);
        if (fsPanel != nullptr) fsPanel->setVisibility(brls::Visibility::GONE);
        if (osd_ != nullptr) osd_->pausedBadge_ = false;
        brls::Application::giveFocus(videoView);
        updateHints();
    }

    void updateStatus(const PlaybackState& state) {
        lastState_ = state;
        lastStateAtMs_ = nowMs();
        const int current = static_cast<int>(state.time);
        const int total = static_cast<int>(state.duration);
        auto format = [](int seconds) {
            const int h = seconds / 3600;
            const int m = (seconds % 3600) / 60;
            const int s = seconds % 60;
            char buffer[16];
            if (h > 0) {
                std::snprintf(buffer, sizeof(buffer), "%d:%02d:%02d", h, m, s);
            } else {
                std::snprintf(buffer, sizeof(buffer), "%02d:%02d", m, s);
            }
            return std::string(buffer);
        };

        const std::string speed = formatSpeed(state.cacheSpeed);
        const std::string bufferText = "缓冲中…" + (speed.empty() ? "" : "  " + speed);

        std::string text = format(current) + " / " + format(total);
        if (state.buffering) text += "  " + bufferText;
        if (state.paused && state.loaded) text += "  已暂停";
        if (state.speed > 0.0 && std::fabs(state.speed - 1.0) > 0.01) {
            text += "  " + formatDouble(state.speed, 2) + "x";
        }
        if (!state.qualityLabel.empty()) text += "  " + state.qualityLabel;
        if (timeLabel != nullptr) timeLabel->setText(text);
        if (fsTimeLabel_ != nullptr) {
            std::string fsText = format(current) + " / " + format(total);
            if (state.paused && state.loaded) fsText += "  已暂停";
            if (state.speed > 0.0 && std::fabs(state.speed - 1.0) > 0.01) {
                fsText += "  " + formatDouble(state.speed, 2) + "x";
            }
            fsTimeLabel_->setText(fsText);
        }

        const bool played = state.loaded && !state.buffering && state.width > 0;
        if (played && !playbackStarted_ && !playbackFailed_) {
            playbackStarted_ = true;
            markStage("animes5: player-play");
            hideLoading();
            logLine("视频开始播放 " + std::to_string(state.width) + "x" +
                    std::to_string(state.height) +
                    (state.videoCodec.empty() ? "" : " · " + state.videoCodec));
            const std::string ready = pluginName_.empty() ? std::string("播放正常")
                                                          : episodeName_ + " · " + pluginName_;
            if (statusLabel != nullptr) statusLabel->setText(ready);
            if (fsStatusLabel_ != nullptr) fsStatusLabel_->setText(ready);
        } else if (state.loaded && !playbackStarted_ && loadingVisible_ && !playbackFailed_) {
            // While the stream is opening / buffering, keep the loading title
            // informative and add the measured download rate as soon as mpv
            // reports one (cache-speed).
            std::string waiting = loadingTitleText_;
            if (waiting.empty()) waiting = "正在缓冲视频…";
            if (state.buffering && waiting.find("缓冲") == std::string::npos) {
                waiting = "正在缓冲视频…";
            }
            if (!speed.empty()) waiting += "  " + speed;
            else if (state.buffering && waiting.find("缓冲中") == std::string::npos) {
                waiting += "  缓冲中…";
            }
            if (loadingTitle != nullptr) loadingTitle->setText(waiting);
            if (statusLabel != nullptr) statusLabel->setText(waiting);
            if (fsStatusLabel_ != nullptr) fsStatusLabel_->setText(waiting);
        }

        // Watch-history resume: seek once the file has been loaded.
        if (!pendingSeekDone_ && player_ != nullptr && state.loaded && state.width > 0 &&
            state.duration > 0.0) {
            pendingSeekDone_ = true;
            double target = pendingSeekSeconds_;
            if (target > state.duration - 1.0) target = std::max(0.0, state.duration - 1.0);
            pendingSeekSeconds_ = 0.0;
            lastSavedPosition = target;
            player_->seek(target);
            const int seconds = static_cast<int>(std::lround(target));
            const std::string clock = formatClock(seconds);
            logLine("恢复上次观看位置: " + clock);
            if (osd_ != nullptr) osd_->showToast("已跳转到 " + clock, 1400);
        }

        // The buffering badge over the fullscreen video always carries the
        // measured speed once playback has started.
        if (osd_ != nullptr) {
            const bool showBuffer = state.loaded && state.buffering && playbackStarted_;
            osd_->buffering_ = showBuffer;
            if (showBuffer) {
                if (bufferText != lastBufferText_ || osd_->bufferText_.empty()) {
                    lastBufferText_ = bufferText;
                    osd_->bufferText_ = bufferText;
                }
            } else {
                osd_->bufferText_.clear();
                lastBufferText_.clear();
            }
            osd_->pausedBadge_ = fullscreen_ && state.loaded && state.paused;
        }

        // Progress is written every ten seconds of playback, not every frame.
        if (playbackStarted_ && state.time > 1.0 &&
            std::fabs(state.time - lastSavedPosition) >= 10.0) {
            lastSavedPosition = state.time;
            saveHistory(state.time, state.duration);
        }
    }

    static std::string formatClock(int seconds)
    {
        if (seconds < 0) seconds = 0;
        const int h = seconds / 3600;
        const int m = (seconds % 3600) / 60;
        const int s = seconds % 60;
        char buffer[24];
        if (h > 0) {
            std::snprintf(buffer, sizeof(buffer), "%d:%02d:%02d", h, m, s);
        } else {
            std::snprintf(buffer, sizeof(buffer), "%02d:%02d", m, s);
        }
        return std::string(buffer);
    }

    static std::string bitrateText(double bitsPerSecond)
    {
        if (bitsPerSecond <= 0.0) return "未知";
        if (bitsPerSecond >= 1000000.0) {
            return formatDouble(bitsPerSecond / 1000000.0, 2) + " Mb/s";
        }
        return std::to_string(static_cast<int>(std::lround(bitsPerSecond / 1000.0))) + " kb/s";
    }

    static std::string channelText(int channels)
    {
        if (channels == 1) return "1 声道（单声道）";
        if (channels == 2) return "2 声道（立体声）";
        if (channels == 6) return "6 声道（5.1）";
        if (channels == 8) return "8 声道（7.1）";
        if (channels > 0) return std::to_string(channels) + " 声道";
        return "";
    }

    static std::string sampleRateText(int rate)
    {
        if (rate <= 0) return "";
        if (rate % 1000 == 0) return std::to_string(rate / 1000) + " kHz";
        return formatDouble(rate / 1000.0, 1) + " kHz";
    }

    static std::string colorValue(const std::string& value)
    {
        if (value.empty() || value == "unknown") return "";
        if (value == "bt709") return "BT.709";
        if (value == "bt2020nc" || value == "bt2020c") return "BT.2020";
        if (value == "smpte170m") return "BT.601";
        if (value == "bt1886") return "BT.1886";
        if (value == "smpte2084") return "PQ";
        if (value == "arib-std-b67") return "HLG";
        if (value == "limited") return "TV（有限）";
        if (value == "full") return "PC（完整）";
        return value;
    }

    void updateVideoStats()
    {
        if (videoView == nullptr) return;
        if (!showStats_) {
            if (statsApplied_) {
                statsApplied_ = false;
                lastStatsAtMs_ = 0;
                videoView->setStats(false, {});
            }
            return;
        }
        const long long now = nowMs();
        if (lastStatsAtMs_ != 0 && now - lastStatsAtMs_ < 400) return;
        lastStatsAtMs_ = now;
        auto prop = [this](const char* name) -> std::string {
            return player_ != nullptr ? player_->property(name) : std::string();
        };
        std::vector<std::string> lines;
        lines.push_back("视频信息");

        const std::string codecFull = trim(prop("video-codec"));
        const std::string format = trim(prop("video-format"));
        const std::string pix = trim(prop("video-params/pixelformat"));
        const bool hardware = codecFull.find("_ps5") != std::string::npos ||
                              codecFull.find("PS5") != std::string::npos ||
                              codecFull.find("ps5") != std::string::npos;
        std::string decoderName = format.empty() ? lastState_.videoCodec : format;
        if (decoderName.empty()) {
            const size_t space = codecFull.find(' ');
            decoderName = space == std::string::npos ? codecFull : codecFull.substr(0, space);
        }
        lines.push_back(std::string("解码方式: ") + (hardware ? "硬件解码（主机解码芯片）"
                                                              : "软件解码（CPU）"));

        std::string codec = codecFull;
        if (codec.empty()) codec = decoderName;
        std::string codecLine = "编码: " + (codec.empty() ? std::string("未知") : codec);
        if (!format.empty() && codec != format) codecLine += " (" + format + ")";
        if (!pix.empty()) codecLine += " · " + pix;
        lines.push_back(codecLine);

        lines.push_back("视频码率: " + bitrateText(parseDouble(prop("video-bitrate"), 0.0)));

        int width = lastState_.width;
        int height = lastState_.height;
        if (width <= 0) width = static_cast<int>(parseInt(prop("width"), 0));
        if (height <= 0) height = static_cast<int>(parseInt(prop("height"), 0));
        std::string resLine = "分辨率: " + (width > 0 && height > 0
                                                ? std::to_string(width) + "×" + std::to_string(height)
                                                : std::string("未知"));
        const int dw = static_cast<int>(parseInt(prop("dwidth"), 0));
        const int dh = static_cast<int>(parseInt(prop("dheight"), 0));
        if (dw > 0 && dh > 0 && (dw != width || dh != height)) {
            resLine += "（显示 " + std::to_string(dw) + "×" + std::to_string(dh) + "）";
        }
        lines.push_back(resLine);
        lines.push_back("输出分辨率: " + std::to_string(brls::Application::windowWidth) + "×" +
                        std::to_string(brls::Application::windowHeight) + "（渲染 1920×1080）");

        const double containerFps = parseDouble(prop("container-fps"), 0.0);
        double fps = parseDouble(prop("estimated-vf-fps"), 0.0);
        if (fps <= 0.0) fps = containerFps;
        std::string fpsLine = "帧率: " + (fps > 0.0 ? formatDouble(fps, 3) + " fps" : "未知");
        if (containerFps > 0.0 && std::fabs(fps - containerFps) > 0.01) {
            fpsLine += "（容器 " + formatDouble(containerFps, 3) + "）";
        }
        const double displayFps = parseDouble(prop("display-fps"), 0.0);
        if (displayFps > 0.0) fpsLine += " · 显示 " + formatDouble(displayFps, 2) + " Hz";
        lines.push_back(fpsLine);

        {
            std::string colorLine;
            auto addPart = [&colorLine](const std::string& text) {
                if (text.empty()) return;
                if (!colorLine.empty()) colorLine += " · ";
                colorLine += text;
            };
            const std::string levels = colorValue(trim(prop("video-params/colorlevels")));
            const std::string matrix = colorValue(trim(prop("video-params/colormatrix")));
            const std::string primaries = colorValue(trim(prop("video-params/primaries")));
            const std::string gamma = colorValue(trim(prop("video-params/gamma")));
            if (!levels.empty()) addPart("范围 " + levels);
            if (!matrix.empty()) addPart("矩阵 " + matrix);
            if (!primaries.empty()) addPart("原色 " + primaries);
            if (!gamma.empty()) addPart("传递 " + gamma);
            if (!colorLine.empty()) lines.push_back("色彩: " + colorLine);
        }

        std::string audio = trim(prop("audio-codec-name"));
        if (audio.empty()) audio = trim(prop("audio-codec"));
        if (audio.empty()) audio = lastState_.audioCodec;
        {
            std::string audioLine = "音频: " + (audio.empty() ? std::string("无") : audio);
            const std::string channels = channelText(
                static_cast<int>(parseInt(prop("audio-params/channel-count"), 0)));
            if (!channels.empty()) audioLine += " · " + channels;
            const std::string sampleRate = sampleRateText(
                static_cast<int>(parseInt(prop("audio-params/samplerate"), 0)));
            if (!sampleRate.empty()) audioLine += " · " + sampleRate;
            const double audioBitrate = parseDouble(prop("audio-bitrate"), 0.0);
            if (audioBitrate > 0.0) audioLine += " · " + bitrateText(audioBitrate);
            lines.push_back(audioLine);
        }
        if (lastState_.duration > 0.0) {
            lines.push_back("时长: " + formatClock(static_cast<int>(std::lround(lastState_.duration))) +
                            " · 当前 " + formatClock(static_cast<int>(std::lround(lastState_.time))));
        }

        {
            const long long decoderDrops = parseInt(prop("decoder-frame-drop-count"), 0);
            const long long renderDrops = parseInt(prop("frame-drop-count"), 0);
            lines.push_back("丢帧: 解码 " + std::to_string(decoderDrops) + " · 渲染 " +
                            std::to_string(renderDrops));
        }
        {
            const double cacheDuration = parseDouble(prop("demuxer-cache-duration"), 0.0);
            const double cacheSpeed = parseDouble(prop("cache-speed"), 0.0);
            if (cacheDuration > 0.0 || cacheSpeed > 0.0) {
                std::string cacheLine = "缓存: ";
                if (cacheDuration > 0.0) cacheLine += formatDouble(cacheDuration, 1) + " 秒";
                if (cacheSpeed > 0.0) {
                    if (cacheDuration > 0.0) cacheLine += " · ";
                    cacheLine += bitrateText(cacheSpeed * 8.0);
                }
                lines.push_back(cacheLine);
            }
        }

        const std::string source = !playUrl_.empty() ? playUrl_ : episodeUrl_;
        lines.push_back("源地址:");
        std::string remaining = source;
        while (!remaining.empty()) {
            const size_t chunk = std::min<size_t>(54, remaining.size());
            lines.push_back("  " + remaining.substr(0, chunk));
            remaining.erase(0, chunk);
        }
        statsApplied_ = true;
        videoView->setStats(true, lines);
    }

    void saveHistory(double position = 0.0, double duration = 0.0) {
        if (item_.id <= 0) return;
        HistoryRecord record;
        record.bangumiId = item_.id;
        record.name = item_.name;
        record.nameCn = item_.nameCn;
        record.imageUrl = item_.imageUrl;
        record.episodeName = episodeName_;
        record.episodeIndex = episodeIndex_;
        record.pluginName = pluginName_;
        record.sourceUrl = sourceUrl_;
        record.episodeUrl = episodeUrl_;
        record.roadName = roadName_;
        record.position = position;
        record.duration = duration;
        record.watchedAt = nowMs();
        HistoryStore::instance().record(record);
    }

    void toggleDanmaku() {
        if (!danmaku_) return;
        DanmakuSettings settings = danmaku_->settings();
        settings.enabled = !settings.enabled;
        danmaku_->setSettings(settings);
        Settings::instance().setBool(settings::kDanmakuEnabled, settings.enabled);
        Settings::instance().save();
        if (statusLabel != nullptr) {
            statusLabel->setText(settings.enabled ? "弹幕已开启" : "弹幕已关闭");
        }
        if (osd_ != nullptr) osd_->showToast(settings.enabled ? "弹幕已开启" : "弹幕已关闭", 700);
    }

    void pickSpeed() {
        static const double kSpeeds[] = {0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 3.0};
        std::vector<std::string> labels;
        std::vector<std::string> values;
        for (double speed : kSpeeds) {
            labels.push_back(formatDouble(speed, 2) + "x");
            values.push_back(formatDouble(speed, 2));
        }
        pickValue("播放速度", labels, values,
                  formatDouble(Settings::instance().getDouble(settings::kPlayerSpeed, 1.0), 2),
                  [this](const std::string& value) {
                      const double speed = parseDouble(value, 1.0);
                      if (player_) player_->setSpeed(speed);
                      Settings::instance().setDouble(settings::kPlayerSpeed, speed);
                      Settings::instance().save();
                  });
    }

    void pickSuperResolution() {
        static const SuperResolutionMode kModes[] = {SuperResolutionMode::Off,
                                                    SuperResolutionMode::Efficiency,
                                                    SuperResolutionMode::Quality};
        std::vector<std::string> labels;
        std::vector<std::string> values;
        for (SuperResolutionMode mode : kModes) {
            labels.push_back(superResolutionLabel(mode));
            values.push_back(std::to_string(static_cast<int>(mode)));
        }
        pickValue("超分辨率", labels, values,
                  std::to_string(static_cast<int>(superResolutionMode())),
                  [this](const std::string& value) {
                      const SuperResolutionMode mode =
                          static_cast<SuperResolutionMode>(parseInt(value, 1));
                      Settings::instance().setInt(settings::kSuperResolutionMode,
                                                  static_cast<int>(mode));
                      Settings::instance().save();
                      // The shader chain only takes effect on the next file.
                      if (player_ == nullptr) return;
                      const std::string chain = shaderChain(mode, superResolutionShader());
                      player_->setShader(chain);
                      if (statusLabel != nullptr) {
                          statusLabel->setText("超分辨率：" + superResolutionLabel(mode) +
                                               "（重新播放后完全生效）");
                      }
                  });
    }

    void openEpisodePicker() {
        cancelRadial();
        if (roadEpisodes_.empty()) {
            if (osd_ != nullptr) osd_->showToast("该视频没有选集", 1000);
            return;
        }
        std::vector<std::string> labels;
        std::vector<std::string> values;
        for (size_t i = 0; i < roadEpisodes_.size(); ++i) {
            std::string name = i < roadNames_.size() && !trim(roadNames_[i]).empty()
                                   ? roadNames_[i]
                                   : "第" + std::to_string(i + 1) + "集";
            if (static_cast<int>(i) == episodeIndex_) name += "  ✓";
            labels.push_back(name);
            values.push_back(std::to_string(i));
        }
        // A full-screen single-choice activity instead of brls::Dialog, which
        // lays out at most three buttons and cut longer episode lists off.
        pickValue("选集 · " + (episodeName_.empty() ? pluginName_ : episodeName_), labels, values,
                  std::to_string(episodeIndex_), [this](const std::string& value) {
                      const int index = parseInt(value, -1);
                      if (index >= 0) playEpisode(index);
                  });
    }

    void playAdjacent(int delta) {
        const int next = episodeIndex_ + delta;
        if (roadEpisodes_.empty()) {
            if (osd_ != nullptr) osd_->showToast("该视频没有选集", 1000);
            return;
        }
        if (next < 0) {
            if (osd_ != nullptr) osd_->showToast("已经是第一集", 900);
            return;
        }
        if (next >= static_cast<int>(roadEpisodes_.size())) {
            if (osd_ != nullptr) osd_->showToast("已经是最后一集", 900);
            return;
        }
        if (osd_ != nullptr) osd_->showToast(delta > 0 ? "下一集" : "上一集", 800);
        playEpisode(next);
    }

    void playEpisode(int index) {
        if (index < 0 || index >= static_cast<int>(roadEpisodes_.size())) return;
        if (player_ && playbackStarted_) {
            const PlaybackState state = player_->state();
            if (state.time > 1.0) saveHistory(state.time, state.duration);
        }
        episodeIndex_ = index;
        episodeUrl_ = roadEpisodes_[static_cast<size_t>(index)];
        episodeName_ = index < static_cast<int>(roadNames_.size()) &&
                               !trim(roadNames_[static_cast<size_t>(index)]).empty()
                           ? roadNames_[static_cast<size_t>(index)]
                           : "第" + std::to_string(index + 1) + "集";
        refreshTitle();
        lastSavedPosition = 0.0;
        playbackStarted_ = false;
        lastState_ = PlaybackState{};
        pendingSeekSeconds_ = 0.0;
        pendingSeekDone_ = true;
        if (videoView != nullptr) videoView->setStats(showStats_, {});
        if (progressBar != nullptr) progressBar->setProgress(0.0, 0.0);
        if (fsProgress_ != nullptr) fsProgress_->setProgress(0.0, 0.0);
        if (danmaku_) danmaku_->setEntries({});
        if (player_) player_->stop();
        if (osd_ != nullptr) {
            osd_->buffering_ = false;
            osd_->bufferText_.clear();
            osd_->pausedBadge_ = false;
        }
        logLines_.clear();
        logLine("切换剧集: " + episodeName_);
        logLine("解析起点: " + episodeUrl_);
        if (item_.id <= 0) {
            openTestEpisode();
        } else {
            resolveAndPlay();
        }
    }
};

}  // namespace

void openPlaybackTestOverlay(Shell* shell) {
    if (shell == nullptr) return;

    struct TestClip {
        const char* file;
        const char* label;
    };
    const TestClip clips[] = {
        {"playtest_h264.mp4", "H.264"},
        {"playtest_h265.mp4", "H.265 (HEVC)"},
        {"playtest_av1.mp4", "AV1"},
    };

    static std::vector<std::shared_ptr<LocalHttpServer>> testServers;
    testServers.clear();
    std::vector<std::string> urls;
    std::vector<std::string> names;

    auto readAsset = [](const std::string& relative, std::string& bytes) {
        const std::vector<std::string> candidates = {
            paths::assetsRoot() + "/" + relative,
            std::string("/app0/resources/") + relative,
            std::string("resources/") + relative,
        };
        bytes.clear();
        for (const auto& candidate : candidates) {
            errno = 0;
            FILE* file = std::fopen(candidate.c_str(), "rb");
            if (file != nullptr) {
                char buffer[65536];
                size_t count = 0;
                while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
                    bytes.append(buffer, count);
                }
                const bool failed = std::ferror(file) != 0;
                std::fclose(file);
                if (!failed && !bytes.empty()) return true;
                bytes.clear();
            }
            // The title sandbox may refuse stdio probes; try the raw syscall
            // the same way the bundled font loader does.
            const int fd = ::open(candidate.c_str(), O_RDONLY);
            if (fd >= 0) {
                char buffer[65536];
                ssize_t count = 0;
                while ((count = ::read(fd, buffer, sizeof(buffer))) > 0) {
                    bytes.append(buffer, static_cast<size_t>(count));
                }
                ::close(fd);
                if (!bytes.empty()) return true;
            }
            bytes.clear();
        }
        return false;
    };

    for (const TestClip& clip : clips) {
        std::string bytes;
        const std::string relative = std::string("media/") + clip.file;
        if (!readAsset(relative, bytes)) continue;

        // Serve each clip over loopback http so mpv takes the same streaming
        // path as a network episode; handing it a file from the title
        // sandbox crashed inside mpv's demuxer on the console.
        std::string url;
        auto server = std::make_shared<LocalHttpServer>();
        if (server->start(bytes, std::string("/") + clip.file)) {
            testServers.push_back(server);
            url = server->url();
        } else {
            url = paths::cacheDirectory() + "/" + clip.file;
            if (fsutil::fileSize(url) != bytes.size()) {
                fsutil::ensureDirectory(paths::cacheDirectory());
                if (!fsutil::writeFileAtomic(url, bytes)) url.clear();
            }
        }
        if (url.empty()) continue;
        Logger::instance().info("player", std::string("playback test clip: ") + clip.label + " " +
                                             url + " (" + std::to_string(bytes.size()) + " bytes)");
        urls.push_back(url);
        names.push_back(clip.label);
    }
    if (urls.empty()) {
        Logger::instance().error("player", "playback test: no bundled test clips found");
    }
    BangumiItem item;
    item.name = "播放测试";
    item.nameCn = "播放测试";
    auto* overlay = new PlayerOverlay(shell, item, "", urls.empty() ? std::string() : urls.front(),
                                      urls.empty() ? std::string() : names.front(), 0, urls, names,
                                      "编码测试", "");
    shell->pushOverlay(overlay);
    overlay->begin();
}

void openPlayerOverlay(Shell* shell, const BangumiItem& item, const std::string& pluginName,
                       const std::string& episodeUrl, const std::string& episodeName,
                       int episodeIndex, const std::vector<std::string>& roadEpisodes,
                       const std::vector<std::string>& roadNames, const std::string& roadName,
                       const std::string& sourceUrl, double initialPosition) {
    if (shell == nullptr) return;
    auto* overlay = new PlayerOverlay(shell, item, pluginName, episodeUrl, episodeName,
                                      episodeIndex, roadEpisodes, roadNames, roadName, sourceUrl,
                                      initialPosition);
    shell->pushOverlay(overlay);
    overlay->begin();
}

}  // namespace animes5
