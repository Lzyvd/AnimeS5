// AnimeS5 - declarations of the overlays that live in their own files.
#pragma once

#include <string>
#include <vector>

#include "../api/api.hpp"
#include "../rule/rule_model.hpp"
#include "pages.hpp"

namespace animes5 {

/// The search filter sheet. `onApply` receives the edited filter.
void openSearchFilter(Shell* shell, const SearchFilter& initial,
                      const std::function<void(const SearchFilter&)>& onApply);

/// Plays the bundled short test clip through the real player pipeline.
void openPlaybackTestOverlay(Shell* shell);

/// The player overlay for one episode.
void openPlayerOverlay(Shell* shell, const BangumiItem& item, const std::string& pluginName,
                       const std::string& episodeUrl, const std::string& episodeName,
                       int episodeIndex, const std::vector<std::string>& roadEpisodes,
                       const std::vector<std::string>& roadNames, const std::string& roadName,
                       const std::string& sourceUrl = "", double initialPosition = 0.0);

/// The rule manager: the installed rules, import, update and the editor.
void openRuleManagerOverlay(Shell* shell);
/// The rule editor; `plugin` is null for a new rule.
void openRuleEditorOverlay(Shell* shell, const Plugin* plugin);

/// A settings sub-page, selected by id.
void openSettingsOverlay(Shell* shell, const std::string& id);

/// The network diagnostics page: proxy summary, DNS, HTTPS probes, clock
/// calibration. `failureContext` (optional) lists a failed page load's error
/// codes at the top.
void openNetworkTestOverlay(Shell* shell, const std::string& failureContext = "");

}  // namespace animes5
