// AnimeS5 - the player overlay.
//
// Opens an episode, matches its danmaku and renders both. The episode list
// stays reachable so the next episode is one button away.
#include "overlays.hpp"

#include <algorithm>
#include <atomic>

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

namespace animes5 {
namespace {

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

        // The video surface. The platform layer draws mpv into this view.
        videoBox = new brls::Box(brls::Axis::COLUMN);
        videoBox->setGrow(1.0f);
        videoBox->setWidthPercentage(100);
        videoBox->setBackgroundColor(nvgColor(Color(0, 0, 0, 1)));
        videoBox->setCornerRadius(shape::cornerLarge);
        content->addView(videoBox);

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

    ~PlayerOverlay() override { alive->store(false); }

    void stop() {
        // A record is written before the player is torn down, so closing the
        // application mid-episode still keeps the progress.
        saveHistory();
        if (player_) {
            player_->stop();
            player_.reset();
        }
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

    brls::Box* videoBox = nullptr;
    brls::Label* statusLabel = nullptr;
    brls::Label* timeLabel = nullptr;
    std::unique_ptr<MpvPlayer> player_;
    std::unique_ptr<DanmakuEngine> danmaku_;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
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

        resolveAndPlay();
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
            statusLabel->setText(episodeName_ + " · " + pluginName_);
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
        saveHistory();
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
