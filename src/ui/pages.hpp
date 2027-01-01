// AnimeS5 - the five primary pages and the views they push.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "shell.hpp"

namespace animes5 {

class Shell;

/// The five pages of the primary menu. Each factory returns a page that has
/// not been built yet; `onShow()` builds it on first use so start-up only pays
/// for the page that is actually shown.
brls::View* createSearchPage(Shell* shell);
brls::View* createRecommendPage(Shell* shell);
brls::View* createTimelinePage(Shell* shell);
brls::View* createCollectPage(Shell* shell);
brls::View* createMinePage(Shell* shell);

/// What to restore when the detail page is opened from a watch history row:
/// the same rule source, source page and episode.
struct DetailResume {
    std::string pluginName;
    std::string sourceUrl;
    std::string episodeUrl;
    std::string roadName;
    std::string episodeName;
    int episodeIndex = 0;
    double position = 0.0;
};

/// Opens the detail page for a subject, pushed over the shell. When `resume`
/// is given the same source and episode are loaded and focused.
void openDetail(Shell* shell, const BangumiItem& item, const DetailResume* resume = nullptr);

/// Opens the player for one episode of a subject.
void openPlayer(Shell* shell, const BangumiItem& item, const std::string& pluginName,
                const std::string& episodeUrl, const std::string& episodeName, int episodeIndex,
                const std::vector<std::string>& roadEpisodes,
                const std::vector<std::string>& roadNames, const std::string& roadName,
                const std::string& sourceUrl = "", double initialPosition = 0.0);

/// Opens the rule manager.
void openRuleManager(Shell* shell);
/// Opens the rule editor for one rule, or a new one when `plugin` is null.
void openRuleEditor(Shell* shell, const Plugin* plugin);

/// Opens a settings sub-page by id.
void openSettingsPage(Shell* shell, const std::string& id);

/// Shows a transient message at the top of the shell.
void showToast(Shell* shell, const std::string& message);

}  // namespace animes5
