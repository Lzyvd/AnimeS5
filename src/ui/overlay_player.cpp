// AnimeS5 - the player overlay.
//
// Opens an episode, matches its danmaku and renders both. The episode list
// stays reachable so the next episode is one button away.
#include "overlays.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>

#include <glad/glad.h>
#include <nanovg.h>
#include <borealis/core/input.hpp>
#include <borealis/core/thread.hpp>
#include <borealis/views/button.hpp>
#include <borealis/views/dialog.hpp>
#include <borealis/views/progress_spinner.hpp>

#include "../core/collect.hpp"
#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"
#include "../player/danmaku.hpp"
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

        bool recreated = false;
        if (wantWidth != textureWidth_ || wantHeight != textureHeight_ || image_ == 0 ||
            framebuffer_ == 0 || texture_ == 0) {
            recreate(wantWidth, wantHeight);
            recreated = true;
        }
        if (textureWidth_ <= 0 || framebuffer_ == 0) return;
        if (!recreated && !player_->hasNewFrame()) return;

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

        // The video surface: mpv's frames and the danmaku are drawn into it.
        videoView = new VideoView();
        content->addView(videoView);

        statusLabel = new brls::Label();
        statusLabel->setText("正在解析播放地址…");
        statusLabel->setFontSize(type::titleMedium);
        statusLabel->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        statusLabel->setMarginTop(space::md);
        content->addView(statusLabel);

        // The transport row.
        auto* transport = new brls::Box(brls::Axis::ROW);
        transport->setWidthPercentage(100);
        transport->setAlignItems(brls::AlignItems::CENTER);
        transport->setMarginTop(space::md);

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

        start();
    }

    ~PlayerOverlay() override {
        alive->store(false);
        stop();
    }

    void stop() {
        if (!player_) return;
        // A record is written before the player is torn down, so closing the
        // application mid-episode still keeps the progress.
        const PlaybackState state = player_->state();
        saveHistory(state.time, state.duration);
        if (subscribed) {
            brls::Application::getRunLoopEvent()->unsubscribe(runLoopSub_);
            subscribed = false;
        }
        if (videoView != nullptr) videoView->attach(nullptr, nullptr);
        player_->stop();
        player_.reset();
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

    VideoView* videoView = nullptr;
    brls::Label* statusLabel = nullptr;
    brls::Label* timeLabel = nullptr;
    std::unique_ptr<MpvPlayer> player_;
    std::unique_ptr<DanmakuEngine> danmaku_;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    brls::VoidEvent::Subscription runLoopSub_;
    bool subscribed = false;
    double lastSavedPosition = 0.0;

    void start() {
        // The player is created lazily so a failed start does not leave a
        // half-initialised mpv behind.
        player_ = std::make_unique<MpvPlayer>();
        if (!player_->initialize()) {
            statusLabel->setText("播放器初始化失败");
            return;
        }

        danmaku_ = std::make_unique<DanmakuEngine>();
        danmaku_->setSettings(DanmakuSettings::fromSettings());

        // The render context has to exist before the first file is loaded.
        if (!player_->createRenderContext(
                +[](void*, const char* name) -> void* { return SDL_GL_GetProcAddress(name); },
                nullptr)) {
            statusLabel->setText("视频渲染初始化失败");
        }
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

        // Super resolution is applied before playback starts, because mpv reads
        // the shader chain when it opens the file.
        const SuperResolutionMode mode = superResolutionMode();
        if (mode != SuperResolutionMode::Off) {
            const std::string chain = shaderChain(mode, superResolutionShader());
            if (!chain.empty()) player_->setShader(chain);
        }

        auto aliveFlag = alive;
        player_->setStateCallback([this, aliveFlag](const PlaybackState& state) {
            // mpv reports progress from its own event thread; every UI write
            // is queued onto the main thread.
            brls::sync([this, aliveFlag, state]() {
                if (!aliveFlag->load()) return;
                updateStatus(state);
            });
        });
        player_->setErrorCallback([this, aliveFlag](const std::string& message) {
            brls::sync([this, aliveFlag, message]() {
                if (!aliveFlag->load()) return;
                statusLabel->setText("播放失败：" + message);
            });
        });

        if (item_.id <= 0) {
            // Playback test: item.id 0 means a local file, not an episode of a
            // rule; open it directly without danmaku or a rule lookup.
            statusLabel->setText("正在播放内置测试视频…");
            player_->open(episodeUrl_);
        } else {
            resolveAndPlay();
        }
    }

    void resolveAndPlay() {
        statusLabel->setText("正在解析播放地址…");

        const std::string url = episodeUrl_;
        const std::string plugin = pluginName_;
        const int index = episodeIndex_;
        const int bangumiId = item_.id;
        auto aliveFlag = alive;

        ThreadPool::instance()
            .postThen<std::vector<DanmakuEntry>>([bangumiId, index]() {
                return DanmakuRepository::instance().forBangumiEpisode(bangumiId, index + 1);
            },
            [this, aliveFlag, url, plugin](std::vector<DanmakuEntry> entries) {
                brls::sync([this, aliveFlag, url, plugin, entries = std::move(entries)]() {
                    if (!aliveFlag->load()) return;
                    if (danmaku_) danmaku_->setEntries(entries);

                    // The episode page URL is what a rule gives us; a source that
                    // serves the stream directly is opened as it is.
                    std::map<std::string, std::string> headers;
                    Plugin rule;
                    if (PluginRepository::instance().find(plugin, rule)) {
                        if (!rule.userAgent.empty()) headers["user-agent"] = rule.userAgent;
                        headers["referer"] = rule.referer.empty() ? rule.baseUrl : rule.referer;
                    }

                    player_->open(url, headers);
                    statusLabel->setText("正在缓冲…");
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

        if (state.loaded && !state.buffering) {
            statusLabel->setText(pluginName_.empty() ? episodeName_ + " · 播放正常"
                                                     : episodeName_ + " · " + pluginName_);
        }

        // Progress is written every ten seconds of playback, not every frame.
        if (state.time - lastSavedPosition >= 10.0) {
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
        auto* dialog = new brls::Dialog("选集");
        for (size_t i = 0; i < roadEpisodes_.size(); ++i) {
            const std::string name = i < roadNames_.size() ? roadNames_[i]
                                                           : "第" + std::to_string(i + 1) + "集";
            dialog->addButton(name + (static_cast<int>(i) == episodeIndex_ ? "  ✓" : ""),
                              [this, i]() { playEpisode(static_cast<int>(i)); });
        }
        dialog->addButton("取消", []() {});
        dialog->open();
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
        episodeName_ = index < static_cast<int>(roadNames_.size())
                           ? roadNames_[static_cast<size_t>(index)]
                           : "第" + std::to_string(index + 1) + "集";
        lastSavedPosition = 0.0;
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
}

void openPlayerOverlay(Shell* shell, const BangumiItem& item, const std::string& pluginName,
                       const std::string& episodeUrl, const std::string& episodeName,
                       int episodeIndex, const std::vector<std::string>& roadEpisodes,
                       const std::vector<std::string>& roadNames, const std::string& roadName) {
    if (shell == nullptr) return;
    auto* overlay = new PlayerOverlay(shell, item, pluginName, episodeUrl, episodeName,
                                      episodeIndex, roadEpisodes, roadNames, roadName);
    shell->pushOverlay(overlay);
}

}  // namespace animes5
