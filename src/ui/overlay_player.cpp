// AnimeS5 - the player overlay.
//
// Opens an episode, matches its danmaku and renders both. The episode list
// stays reachable so the next episode is one button away.
#include "overlays.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>

#include <glad/glad.h>
#include <nanovg.h>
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
#include "../player/media_resolver.hpp"
#include "../player/mpv_player.hpp"
#include "../player/super_res.hpp"
#include "overlay_base.hpp"

// SDL2 and nanovg symbols the player needs; declared here so this file does not
// have to pull in the SDL headers (which clash with glad's OpenGL types).
extern "C" void* SDL_GL_GetProcAddress(const char* name);
extern "C" int nvglCreateImageFromHandleGL3(NVGcontext* ctx, unsigned int textureId, int w, int h,
                                            int flags);

namespace animes5 {
namespace {

/// Draws the mpv picture (an offscreen GL texture) and the danmaku on top.
///
/// mpv renders into the texture after the UI frame has been presented, when
/// the OpenGL state belongs to the application and nanovg is not mid-frame.
/// draw() only samples that texture and draws text.
class VideoView : public brls::Box {
public:
    VideoView() : brls::Box(brls::Axis::COLUMN) {
        this->setGrow(1.0f);
        this->setWidthPercentage(100);
        this->setCornerRadius(shape::cornerLarge);
        this->setHideHighlight(true);
    }

    ~VideoView() override { release(); }

    void attach(MpvPlayer* player, DanmakuEngine* danmaku) {
        player_ = player;
        danmaku_ = danmaku;
    }

    /// Called once per frame after Application::frame().
    void update() {
        if (player_ == nullptr || drawWidth_ <= 0.0f || drawHeight_ <= 0.0f) return;

        const float scale =
            brls::Application::windowScale > 0.0f ? brls::Application::windowScale : 1.0f;
        const PlaybackState state = player_->state();
        // mpv has nothing to render until a file has been loaded.
        if (!state.loaded) return;
        const float aspect = (state.width > 0 && state.height > 0)
                                 ? static_cast<float>(state.width) / static_cast<float>(state.height)
                                 : 16.0f / 9.0f;
        int wantWidth = static_cast<int>(std::lround(drawWidth_ * scale));
        if (wantWidth < 64) wantWidth = 64;
        if (wantWidth > 1920) wantWidth = 1920;
        int wantHeight = static_cast<int>(std::lround(static_cast<float>(wantWidth) / aspect));
        if (wantHeight < 64) wantHeight = 64;
        if (wantHeight > 1080) {
            wantHeight = 1080;
            wantWidth = static_cast<int>(std::lround(static_cast<float>(wantHeight) * aspect));
        }

        // Consume mpv's update flag first: calling render without a new frame
        // is undefined in libmpv and crashed the title right after the player
        // overlay was pushed. Recreating the target texture also must not
        // render an old/nonexistent frame by itself.
        const bool hasFrame = player_->hasNewFrame();
        if (wantWidth != textureWidth_ || wantHeight != textureHeight_ || image_ == 0 ||
            framebuffer_ == 0 || texture_ == 0) {
            recreate(wantWidth, wantHeight);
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
        player_->reportSwap();

        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousFbo));
        glViewport(previousViewport[0], previousViewport[1], previousViewport[2],
                   previousViewport[3]);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override {
        (void)style;
        (void)ctx;
        drawWidth_ = width;
        drawHeight_ = height;

        // The black backdrop, visible while the first frame is on its way.
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, shape::cornerLarge);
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

        const double time = player_->state().time;
        const std::vector<DanmakuSprite> sprites = danmaku_->layout(time, width, height, measure);
        if (sprites.empty()) return;

        nvgSave(vg);
        nvgScissor(vg, x, y, width, height);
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
            const float textX = x + sprite.x;
            const float textY = y + sprite.y;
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

/// The player screen: video, danmaku, transport bar and episode list.
class PlayerOverlay : public Overlay {
public:
    PlayerOverlay(Shell* shell, const BangumiItem& item, const std::string& pluginName,
                  const std::string& episodeUrl, const std::string& episodeName, int episodeIndex,
                  const std::vector<std::string>& roadEpisodes,
                  const std::vector<std::string>& roadNames, const std::string& roadName)
        : Overlay(item.displayName()),
          shell_(shell),
          item_(item),
          pluginName_(pluginName),
          episodeUrl_(episodeUrl),
          episodeName_(episodeName),
          episodeIndex_(episodeIndex),
          roadEpisodes_(roadEpisodes),
          roadNames_(roadNames),
          roadName_(roadName) {
        auto* content = this->content();
        useLogStyle_ = Settings::instance().getString(settings::kPlayerLoadingStyle, "log") != "animation";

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

        statusLabel = new brls::Label();
        statusLabel->setText("正在准备播放器…");
        statusLabel->setFontSize(type::bodyMedium);
        statusLabel->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        statusLabel->setMarginTop(space::sm);
        statusLabel->setSingleLine(true);
        statusLabel->setWidthPercentage(100);
        content->addView(statusLabel);

        // The transport row.
        auto* transport = new brls::Box(brls::Axis::ROW);
        transport->setWidthPercentage(100);
        transport->setAlignItems(brls::AlignItems::CENTER);
        transport->setMarginTop(space::sm);

        timeLabel = new brls::Label();
        timeLabel->setText("00:00 / 00:00");
        timeLabel->setFontSize(type::bodyMedium);
        timeLabel->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        timeLabel->setGrow(1.0f);
        transport->addView(timeLabel);

        auto addButton = [transport](const std::string& text, std::function<void()> action) {
            auto* button = new brls::Button();
            button->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
            button->setText(text);
            button->setMarginLeft(space::sm);
            button->registerClickAction([action](brls::View*) {
                action();
                return true;
            });
            transport->addView(button);
        };

        addButton("弹幕", [this]() { toggleDanmaku(); });
        addButton("倍速", [this]() { pickSpeed(); });
        addButton("超分", [this]() { pickSuperResolution(); });
        addButton("选集", [this]() { openEpisodePicker(); });
        content->addView(transport);

        // The player owns its own hints, which replace the overlay's back hint
        // while it is running.
        this->registerAction("暂停/播放", brls::BUTTON_A, [this](brls::View*) {
            if (player_) player_->togglePause();
            return true;
        });
        this->registerAction("快退 10 秒", brls::BUTTON_LEFT, [this](brls::View*) {
            if (player_) player_->seekRelative(-10.0);
            return true;
        });
        this->registerAction("快进 10 秒", brls::BUTTON_RIGHT, [this](brls::View*) {
            if (player_) player_->seekRelative(10.0);
            return true;
        });
        this->registerAction("下一集", brls::BUTTON_RB, [this](brls::View*) {
            playAdjacent(1);
            return true;
        });
        this->registerAction("上一集", brls::BUTTON_LB, [this](brls::View*) {
            playAdjacent(-1);
            return true;
        });

        setCloseCallback([this]() {
            stop();
            if (shell_ != nullptr) shell_->popOverlay();
        });

        showLoading("正在准备播放器…");
        if (useLogStyle_) {
            logLine("进入播放页: " + (episodeName_.empty() ? episodeUrl_ : episodeName_));
            logLine("解析起点: " + episodeUrl_);
        }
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
        if (player_) {
            // A record is written before the player is torn down, so closing
            // the application mid-episode still keeps the progress.
            const PlaybackState state = player_->state();
            saveHistory(state.time, state.duration);
        } else {
            saveHistory();
        }
        if (subscribed) {
            brls::Application::getRunLoopEvent()->unsubscribe(runLoopSub_);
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

    brls::Box* videoArea = nullptr;
    VideoView* videoView = nullptr;
    brls::Box* loadingPanel = nullptr;
    brls::ProgressSpinner* loadingSpinner = nullptr;
    brls::Label* loadingTitle = nullptr;
    brls::Label* loadingLogLabel = nullptr;
    brls::Label* statusLabel = nullptr;
    brls::Label* timeLabel = nullptr;
    std::unique_ptr<MpvPlayer> player_;
    std::unique_ptr<DanmakuEngine> danmaku_;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    brls::VoidEvent::Subscription runLoopSub_;
    bool subscribed = false;
    bool stopped_ = false;
    bool useLogStyle_ = true;
    bool loadingVisible_ = true;
    bool playbackStarted_ = false;
    double lastSavedPosition = 0.0;
    int playGeneration_ = 0;
    std::vector<std::string> logLines_;

    static std::string clockText() {
        std::time_t now = std::time(nullptr);
        std::tm parts{};
        ::localtime_r(&now, &parts);
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d", parts.tm_hour, parts.tm_min,
                      parts.tm_sec);
        return std::string(buffer);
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
        rebuildLogLabel();
    }

    void hideLoading() {
        loadingVisible_ = false;
        if (loadingPanel != nullptr) loadingPanel->setVisibility(brls::Visibility::GONE);
    }

    void showPlaybackError(const std::string& message) {
        playbackStarted_ = false;
        showLoading("播放失败");
        if (loadingTitle != nullptr) loadingTitle->setTextColor(nvgRGBA(255, 138, 128, 255));
        logLine("播放失败: " + message);
        if (statusLabel != nullptr) {
            statusLabel->setText("播放失败：" + utf8Truncate(message, 90));
        }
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
            runLoopSub_ = brls::Application::getRunLoopEvent()->subscribe([this]() {
                if (alive->load() && videoView != nullptr) videoView->update();
            });
            subscribed = true;

            // The settings the player page owns.
            Settings& settings = Settings::instance();
            player_->setHardwareDecode(settings.getBool(settings::kPlayerHardwareDecode, true));
            player_->setVolume(settings.getInt(settings::kPlayerVolume, 100));
            player_->setSpeed(settings.getDouble(settings::kPlayerSpeed, 1.0));

            // Super resolution is applied before playback starts, because mpv
            // reads the shader chain when it opens the file.
            const SuperResolutionMode mode = superResolutionMode();
            if (mode != SuperResolutionMode::Off) {
                const std::string chain = shaderChain(mode, superResolutionShader());
                if (!chain.empty()) {
                    player_->setShader(chain);
                    logLine("超分辨率: " + superResolutionLabel(mode));
                }
            }

            auto aliveFlag = alive;
            player_->setStateCallback([this, aliveFlag](const PlaybackState& state) {
                // mpv reports progress from its own event thread; every UI
                // write is queued onto the main thread.
                brls::sync([this, aliveFlag, state]() {
                    if (!aliveFlag->load() || stopped_) return;
                    updateStatus(state);
                });
            });
            player_->setErrorCallback([this, aliveFlag](const std::string& message) {
                brls::sync([this, aliveFlag, message]() {
                    if (!aliveFlag->load() || stopped_) return;
                    showPlaybackError(message.empty() ? "未知错误" : message);
                });
            });

            if (item_.id <= 0) {
                // Playback test: item.id 0 means a local file, not an episode
                // of a rule; open it directly without danmaku or a rule lookup.
                showLoading("正在打开测试视频…");
                logLine("打开本地测试视频: " + episodeUrl_);
                player_->open(episodeUrl_);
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

    void resolveAndPlay() {
        markStage("animes5: player-resolve");
        const int generation = ++playGeneration_;
        playbackStarted_ = false;
        showLoading("正在解析播放地址…");
        if (player_ == nullptr) return;

        const std::string pageUrl = episodeUrl_;
        const std::string pluginName = pluginName_;
        const int index = episodeIndex_;
        const int bangumiId = item_.id;
        const std::map<std::string, std::string> headers = playbackHeaders();
        auto aliveFlag = alive;

        // Danmaku matching is independent of the media resolver; start it in
        // parallel so a slow danmaku API does not delay the picture.
        ThreadPool::instance().post([this, aliveFlag, generation, bangumiId, index]() {
            std::vector<DanmakuEntry> entries;
            try {
                entries = DanmakuRepository::instance().forBangumiEpisode(bangumiId, index + 1);
            } catch (const std::exception& error) {
                Logger::instance().warn("danmaku", std::string("lookup failed: ") + error.what());
            } catch (...) {
            }
            brls::sync([this, aliveFlag, generation, entries = std::move(entries)]() {
                if (!aliveFlag->load() || generation != playGeneration_ || !danmaku_) return;
                danmaku_->setEntries(entries);
                if (!entries.empty()) logLine("弹幕已加载: " + std::to_string(entries.size()) + " 条");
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
                player_->open(result.url, headers);
            });
        });
    }

    void updateStatus(const PlaybackState& state) {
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

        std::string text = format(current) + " / " + format(total);
        if (state.buffering) text += "  缓冲中…";
        if (state.speed != 1.0) text += "  " + formatDouble(state.speed, 2) + "x";
        if (!state.qualityLabel.empty()) text += "  " + state.qualityLabel;
        timeLabel->setText(text);

        const bool played = state.loaded && !state.buffering && state.width > 0;
        if (played && !playbackStarted_) {
            playbackStarted_ = true;
            markStage("animes5: player-play");
            hideLoading();
            logLine("视频开始播放 " + std::to_string(state.width) + "x" +
                    std::to_string(state.height) +
                    (state.videoCodec.empty() ? "" : " · " + state.videoCodec));
            statusLabel->setText(pluginName_.empty() ? "播放正常"
                                                     : episodeName_ + " · " + pluginName_);
        } else if (state.loaded && state.buffering && !playbackStarted_) {
            if (loadingTitle != nullptr && loadingVisible_) {
                loadingTitle->setText("正在缓冲视频…");
                statusLabel->setText("正在缓冲视频…");
            }
        }

        if (!playbackStarted_ && loadingVisible_ && loadingLogLabel != nullptr) {
            // Keep the log mode panel informative while the request is in
            // progress even before a frame arrives.
            if (state.loaded && state.duration > 0.0) {
                if (loadingTitle != nullptr) loadingTitle->setText("正在缓冲视频…");
            }
        }

        // Progress is written every ten seconds of playback, not every frame.
        if (playbackStarted_ && state.time - lastSavedPosition >= 10.0) {
            lastSavedPosition = state.time;
            saveHistory(state.time, state.duration);
        }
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
        statusLabel->setText(settings.enabled ? "弹幕已开启" : "弹幕已关闭");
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
                      statusLabel->setText("超分辨率：" + superResolutionLabel(mode) +
                                           "（重新播放后完全生效）");
                  });
    }

    void openEpisodePicker() {
        if (roadEpisodes_.empty()) return;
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
        if (next < 0 || next >= static_cast<int>(roadEpisodes_.size())) return;
        playEpisode(next);
    }

    void playEpisode(int index) {
        if (index < 0 || index >= static_cast<int>(roadEpisodes_.size())) return;
        if (player_) {
            const PlaybackState state = player_->state();
            saveHistory(state.time, state.duration);
        } else {
            saveHistory();
        }
        episodeIndex_ = index;
        episodeUrl_ = roadEpisodes_[static_cast<size_t>(index)];
        episodeName_ = index < static_cast<int>(roadNames_.size()) &&
                               !trim(roadNames_[static_cast<size_t>(index)]).empty()
                           ? roadNames_[static_cast<size_t>(index)]
                           : "第" + std::to_string(index + 1) + "集";
        lastSavedPosition = 0.0;
        playbackStarted_ = false;
        if (danmaku_) danmaku_->setEntries({});
        if (player_) player_->stop();
        logLines_.clear();
        logLine("切换剧集: " + episodeName_);
        logLine("解析起点: " + episodeUrl_);
        resolveAndPlay();
    }
};

}  // namespace

void openPlaybackTestOverlay(Shell* shell) {
    if (shell == nullptr) return;
    const std::vector<std::string> candidates = {
        paths::assetsRoot() + "/media/playtest.mp4",
        std::string("/app0/resources/media/playtest.mp4"),
        std::string("resources/media/playtest.mp4"),
    };
    std::string videoPath;
    for (const auto& candidate : candidates) {
        if (fsutil::exists(candidate)) {
            videoPath = candidate;
            break;
        }
    }
    if (videoPath.empty()) videoPath = candidates.front();
    Logger::instance().info("player", "playback test: " + videoPath);
    BangumiItem item;
    item.name = "播放测试";
    item.nameCn = "播放测试";
    auto* overlay = new PlayerOverlay(shell, item, "", videoPath, "内置测试视频", 0, {}, {}, "");
    shell->pushOverlay(overlay);
    overlay->begin();
}

void openPlayerOverlay(Shell* shell, const BangumiItem& item, const std::string& pluginName,
                       const std::string& episodeUrl, const std::string& episodeName,
                       int episodeIndex, const std::vector<std::string>& roadEpisodes,
                       const std::vector<std::string>& roadNames, const std::string& roadName) {
    if (shell == nullptr) return;
    auto* overlay = new PlayerOverlay(shell, item, pluginName, episodeUrl, episodeName,
                                      episodeIndex, roadEpisodes, roadNames, roadName);
    shell->pushOverlay(overlay);
    overlay->begin();
}

}  // namespace animes5
