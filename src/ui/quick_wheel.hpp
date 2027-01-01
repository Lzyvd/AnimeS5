// AnimeS5 - the fullscreen quick wheel (hold L2, pick a direction with the
// right stick). Each slot is configurable in the player settings.
#pragma once

#include <string>
#include <vector>

#include "../core/store.hpp"

namespace animes5 {

struct QuickWheelAction {
    const char* id;
    const char* label;
};

/// Every action a wheel slot can be bound to. The first four are the defaults.
inline const std::vector<QuickWheelAction>& quickWheelActions() {
    static const std::vector<QuickWheelAction> actions = {
        {"danmaku", "开关弹幕"},
        {"skip", "快捷跳过"},
        {"prev", "上一集"},
        {"next", "下一集"},
        {"seek_back", "快退 10 秒"},
        {"seek_forward", "快进 10 秒"},
        {"pause", "暂停/继续"},
        {"episodes", "选集"},
        {"stats", "视频信息"},
        {"none", "无操作"},
    };
    return actions;
}

inline std::string quickWheelActionLabel(const std::string& id) {
    for (const auto& action : quickWheelActions()) {
        if (id == action.id) return action.label;
    }
    return id;
}

inline std::string quickWheelSlot(const char* key, const char* fallback) {
    const std::string value = Settings::instance().getString(key, fallback);
    for (const auto& action : quickWheelActions()) {
        if (value == action.id) return value;
    }
    return fallback;
}

inline int quickSkipSeconds() {
    const int value = Settings::instance().getInt(settings::kQuickSkipSeconds, 80);
    return value > 0 ? value : 80;
}

}  // namespace animes5
