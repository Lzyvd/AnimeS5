// AnimeS5 - bundled offline data.
//
// The console is often behind a network that cannot reach any Bangumi host
// (DNS for api.kazumi.fyi / next.bgm.tv fails on mainland connections). The
// title therefore ships a snapshot generated at build time: the popular list,
// the weekly calendar, the wider catalogue used for local search, and the
// cover images of the snapshot entries. Pages fall back to this data instead
// of showing an empty screen, and say so in the UI.
#pragma once

#include <string>
#include <vector>

#include "../api/api.hpp"

namespace animes5 {

namespace OfflineData {

/// True when the bundled snapshot could be read.
bool available();

/// Date the snapshot was generated ("YYYY-MM-DD"), or "" when unavailable.
std::string generatedAt();

/// The popular list, optionally filtered by a tag. Paged with limit/offset.
std::vector<BangumiItem> popular(const std::string& tag, int limit, int offset);

/// The wider catalogue (popular pages 0..7 of the mirror), for local search.
const std::vector<BangumiItem>& catalog();

/// The weekly calendar snapshot, index 0 = Monday.
std::vector<std::vector<BangumiItem>> calendar();

/// Reads a bundled cover for an `offline:<id>` URL. Returns false when the
/// cover was not shipped.
bool readCover(const std::string& imageUrl, std::string& bytes);

/// True when a bundled cover exists for this subject id.
bool hasCover(int id);

/// Uses the bundled cover (`offline:<id>`) for any item that has one, so a
/// freshly fetched list reuses the local pictures instead of re-downloading.
void applyLocalCovers(std::vector<BangumiItem>& items);

}  // namespace OfflineData

}  // namespace animes5
