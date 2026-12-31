// AnimeS5 - danmaku engine implementation.
#include "danmaku.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <future>
#include <map>
#include <mutex>
#include <regex>
#include <unordered_map>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include "../core/http.hpp"
#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"

namespace animes5 {
namespace {

/// How many lines may share one track before the next line is pushed down.
/// A line is only placed on a track whose previous line has already left the
/// screen plus a gap, so this is a safety cap rather than a layout rule.
constexpr size_t kMaxTracks = 64;

bool matchesText(const std::string& text, const std::string& pattern, bool caseSensitive) {
    if (caseSensitive) return contains(text, pattern);
    return containsIgnoreCase(text, pattern);
}

}  // namespace

DanmakuSettings DanmakuSettings::fromSettings() {
    Settings& settings = Settings::instance();
    DanmakuSettings out;
    out.enabled = settings.getBool(settings::kDanmakuEnabled, false);
    out.opacity = static_cast<float>(settings.getDouble(settings::kDanmakuOpacity, 1.0));
    out.fontSize = static_cast<float>(settings.getDouble(settings::kDanmakuFontSize, 28.0));
    // The stored speed is a multiplier of the default crossing time.
    const double speed = settings.getDouble(settings::kDanmakuSpeed, 1.0);
    out.duration = static_cast<float>(speed > 0.0 ? 8.0 / speed : 8.0);
    out.area = static_cast<float>(settings.getDouble(settings::kDanmakuArea, 0.75));
    out.timeOffset = settings.getDouble(settings::kDanmakuTimeOffset, 0.0);
    out.blockTop = settings.getBool(settings::kDanmakuBlockTop, false);
    out.blockBottom = settings.getBool(settings::kDanmakuBlockBottom, false);
    out.blockScroll = settings.getBool(settings::kDanmakuBlockScroll, false);
    out.blockColor = settings.getBool(settings::kDanmakuBlockColor, false);
    out.blockSelf = settings.getBool(settings::kDanmakuBlockSelf, false);
    return out;
}

bool ShieldRule::matches(const DanmakuEntry& entry) const {
    if (!enabled || value.empty()) return false;
    switch (kind) {
        case Kind::Text:
            return matchesText(entry.message, value, caseSensitive);
        case Kind::Regex:
            // An invalid pattern must not hide every line.
            return regexMatches(entry.message, value);
        case Kind::Color: {
            const int color = parseInt(value, -1);
            return color >= 0 && entry.color == color;
        }
        case Kind::Source:
            return matchesText(entry.source, value, caseSensitive);
    }
    return false;
}

struct DanmakuEngine::Impl {
    mutable std::mutex mutex;
    std::vector<DanmakuEntry> entries;
    DanmakuSettings settings;
    std::vector<ShieldRule> shieldRules;
    std::unordered_map<std::string, float> widthCache;
    float measureFontSize = 0.0f;
};

DanmakuEngine::DanmakuEngine() : impl_(new Impl) {}
DanmakuEngine::~DanmakuEngine() = default;

void DanmakuEngine::setEntries(std::vector<DanmakuEntry> entries) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::sort(entries.begin(), entries.end(),
              [](const DanmakuEntry& a, const DanmakuEntry& b) { return a.time < b.time; });
    impl_->entries = std::move(entries);
    impl_->widthCache.clear();
}

void DanmakuEngine::clear() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->entries.clear();
    impl_->widthCache.clear();
}

size_t DanmakuEngine::size() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->entries.size();
}

void DanmakuEngine::setSettings(const DanmakuSettings& settings) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->settings = settings;
}

DanmakuSettings DanmakuEngine::settings() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->settings;
}

void DanmakuEngine::setShieldRules(std::vector<ShieldRule> rules) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->shieldRules = std::move(rules);
}

std::vector<ShieldRule> DanmakuEngine::shieldRules() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->shieldRules;
}

bool DanmakuEngine::isBlocked(const DanmakuEntry& entry) const {
    const DanmakuSettings& settings = impl_->settings;
    if (!settings.enabled) return true;

    switch (entry.type) {
        case 5:
            if (settings.blockTop) return true;
            break;
        case 4:
            if (settings.blockBottom) return true;
            break;
        default:
            if (settings.blockScroll) return true;
            break;
    }

    // A coloured line is anything that is not the default white.
    if (settings.blockColor && entry.color != 0xFFFFFF) return true;
    if (settings.blockSelf && !settings.selfSource.empty() &&
        containsIgnoreCase(entry.source, settings.selfSource)) {
        return true;
    }

    for (const auto& rule : impl_->shieldRules) {
        if (rule.matches(entry)) return true;
    }
    return false;
}

size_t DanmakuEngine::countBlocked() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    size_t count = 0;
    for (const auto& entry : impl_->entries) {
        if (isBlocked(entry)) ++count;
    }
    return count;
}

std::vector<DanmakuSprite> DanmakuEngine::layout(
    double time, float width, float height,
    const std::function<float(const std::string&, float)>& measureText) {
    std::vector<DanmakuSprite> sprites;
    std::lock_guard<std::mutex> lock(impl_->mutex);

    if (!impl_->settings.enabled || impl_->entries.empty() || width <= 0.0f || height <= 0.0f) {
        return sprites;
    }

    const DanmakuSettings& settings = impl_->settings;
    const float fontSize = settings.fontSize > 0.0f ? settings.fontSize : 28.0f;
    const float lineHeight = fontSize * 1.25f;
    const float usableHeight = height * std::min(1.0f, std::max(0.1f, settings.area));
    const size_t trackCount =
        std::min(kMaxTracks, static_cast<size_t>(std::max(1.0f, usableHeight / lineHeight)));
    const double adjusted = time - settings.timeOffset;
    const double duration = settings.duration > 0.5f ? settings.duration : 8.0;

    // Only entries whose lifetime overlaps the current instant can be on
    // screen. The vector is sorted by time, so skip everything older than the
    // window with a binary search instead of walking the whole episode every
    // frame (a popular episode carries tens of thousands of lines).
    const double windowStart = adjusted - duration;
    auto first = std::lower_bound(
        impl_->entries.begin(), impl_->entries.end(), windowStart,
        [](const DanmakuEntry& entry, double value) { return entry.time < value; });

    // Measuring text is the expensive part of the layout; cache the width per
    // message until the font size or the loaded entries change.
    if (impl_->measureFontSize != fontSize) {
        impl_->measureFontSize = fontSize;
        impl_->widthCache.clear();
    }
    auto measureCached = [&](const std::string& message) -> float {
        auto found = impl_->widthCache.find(message);
        if (found != impl_->widthCache.end()) return found->second;
        const float w = measureText ? measureText(message, fontSize) : 0.0f;
        if (impl_->widthCache.size() < 20000) impl_->widthCache.emplace(message, w);
        return w;
    };

    // One shared state per track so fixed (top/bottom) and scrolling lines
    // never sit on top of each other. `freeAt` is when the track is
    // completely clear; scrolling lines additionally check they do not catch
    // up with a previous, slower line.
    struct TrackState {
        double freeAt = -1.0;
        bool fixed = false;
        double start = 0.0;
        float width = 0.0f;
        double speed = 0.0;
    };
    std::vector<TrackState> tracks(trackCount);

    auto trackAvailable = [&](size_t track, double start, float newWidth) -> bool {
        const TrackState& previous = tracks[track];
        if (previous.freeAt <= start) return true;
        if (previous.fixed) return false;
        if (previous.start >= start) return false;
        // The previous scrolling line must have fully entered (its right edge
        // inside the screen) with a small gap when the new line starts.
        const double elapsed = start - previous.start;
        const float previousRight =
            width - static_cast<float>(elapsed * previous.speed) + previous.width;
        if (previousRight > width - 6.0f) return false;
        const double newSpeed = (width + newWidth) / duration;
        if (newSpeed <= previous.speed) return true;
        // A faster (wider) line must not catch the previous one before the
        // previous line leaves the left edge.
        const double previousEnd = previous.start + duration;
        const float newLeftAtEnd =
            width - static_cast<float>((previousEnd - start) * newSpeed);
        return newLeftAtEnd >= 0.0f;
    };

    for (auto it = first; it != impl_->entries.end(); ++it) {
        const DanmakuEntry& entry = *it;
        const double start = entry.time;
        const double elapsed = adjusted - start;
        if (elapsed < 0.0) break;  // entries are sorted by time
        if (elapsed > duration) continue;

        const float textWidth = measureCached(entry.message);
        if (isBlocked(entry)) continue;

        DanmakuSprite sprite;
        sprite.entry = &entry;
        sprite.width = textWidth;

        if (entry.type == 4 || entry.type == 5) {
            // A fixed line occupies one track for its whole lifetime. Top
            // lines use the upper half, bottom lines the lower half.
            const size_t half = trackCount > 1 ? trackCount / 2 : 1;
            size_t chosen = trackCount;
            if (entry.type == 5) {
                for (size_t i = 0; i < half; ++i) {
                    if (tracks[i].freeAt <= start) {
                        chosen = i;
                        break;
                    }
                }
            } else {
                for (size_t i = 0; i < trackCount - half; ++i) {
                    const size_t candidate = trackCount - 1 - i;
                    if (candidate < half) break;
                    if (tracks[candidate].freeAt <= start) {
                        chosen = candidate;
                        break;
                    }
                }
            }
            if (chosen == trackCount) continue;
            tracks[chosen].freeAt = start + duration;
            tracks[chosen].fixed = true;
            tracks[chosen].start = start;
            tracks[chosen].width = textWidth;
            tracks[chosen].speed = 0.0;
            sprite.x = (width - textWidth) * 0.5f;
            sprite.y = static_cast<float>(chosen) * lineHeight;
            sprite.alpha = settings.opacity;
            sprites.push_back(sprite);
            continue;
        }

        // A scrolling line moves right to left. Its speed depends on its own
        // width, so every line crosses the screen in the same `duration`.
        const float travel = width + textWidth;
        const double progress = elapsed / duration;
        const double speed = travel / duration;
        sprite.x = width - static_cast<float>(progress) * travel;
        sprite.y = 0.0f;

        size_t chosen = trackCount;
        for (size_t track = 0; track < trackCount; ++track) {
            if (trackAvailable(track, start, textWidth)) {
                chosen = track;
                break;
            }
        }
        if (chosen == trackCount) {
            // Every track is busy: drop the line rather than overlap. A busy
            // screen is better than an unreadable one.
            continue;
        }

        tracks[chosen].freeAt = start + duration;
        tracks[chosen].fixed = false;
        tracks[chosen].start = start;
        tracks[chosen].width = textWidth;
        tracks[chosen].speed = speed;

        sprite.y = static_cast<float>(chosen) * lineHeight;
        sprite.alpha = settings.opacity;
        sprites.push_back(sprite);
    }

    return sprites;
}

// ------------------------------------------------------ DanmakuRepository ---

namespace {

constexpr const char* kBrowserUA =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/131.0.0.0 Safari/537.36";

HttpResponse fetchGet(const std::string& url, const std::string& referer = "",
                      const std::string& origin = "", int timeoutMs = 15000) {
    HttpRequest request;
    request.url = url;
    request.timeoutMs = timeoutMs;
    request.connectTimeoutMs = 6000;
    request.headers["user-agent"] = kBrowserUA;
    request.headers["accept-language"] = "zh-CN,zh;q=0.9,en;q=0.8";
    if (!referer.empty()) request.headers["referer"] = referer;
    if (!origin.empty()) request.headers["origin"] = origin;
    return HttpClient::instance().send(request);
}

HttpResponse fetchPostJson(const std::string& url, const std::string& body,
                           const std::string& referer, const std::string& origin,
                           int timeoutMs = 15000) {
    HttpRequest request;
    request.method = "POST";
    request.url = url;
    request.body = body;
    request.bodyType = "json";
    request.timeoutMs = timeoutMs;
    request.connectTimeoutMs = 6000;
    request.headers["user-agent"] = kBrowserUA;
    request.headers["accept"] = "application/json, text/plain, */*";
    request.headers["accept-language"] = "zh-CN,zh;q=0.9,en;q=0.8";
    if (!referer.empty()) request.headers["referer"] = referer;
    if (!origin.empty()) request.headers["origin"] = origin;
    return HttpClient::instance().send(request);
}

std::string jsonText(const json& object, const char* key, const std::string& fallback = "") {
    if (!object.is_object()) return fallback;
    auto it = object.find(key);
    if (it == object.end()) return fallback;
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number_integer()) return std::to_string(it->get<long long>());
    if (it->is_number_unsigned()) return std::to_string(it->get<unsigned long long>());
    if (it->is_number_float()) return formatDouble(it->get<double>(), 3);
    return fallback;
}

int jsonIntValue(const json& object, const char* key, int fallback = 0) {
    if (!object.is_object()) return fallback;
    auto it = object.find(key);
    if (it == object.end()) return fallback;
    if (it->is_number_integer()) return it->get<int>();
    if (it->is_number_unsigned()) return static_cast<int>(it->get<unsigned int>());
    if (it->is_number_float()) return static_cast<int>(it->get<double>());
    if (it->is_string()) return parseInt(it->get<std::string>(), fallback);
    return fallback;
}

int parseHexColor(const std::string& value) {
    std::string hex = replaceAll(value, "#", "");
    hex = trim(hex);
    if (hex.empty()) return -1;
    char* end = nullptr;
    const long parsed = std::strtol(hex.c_str(), &end, 16);
    if (end == hex.c_str() || parsed < 0 || parsed > 0xFFFFFF) return -1;
    return static_cast<int>(parsed);
}

std::string base64Encode(const unsigned char* data, size_t size) {
    std::string out(((size + 2) / 3) * 4 + 1, '\0');
    const int written = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(&out[0]), data,
                                        static_cast<int>(size));
    if (written <= 0) return "";
    out.resize(static_cast<size_t>(written));
    return out;
}

std::string normalizeTitle(const std::string& raw) {
    std::string text = decodeHtmlEntities(stripHtml(raw));
    text = toLower(text);
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        // Drop ASCII punctuation so "葬送的芙莉莲" matches "葬送的芙莉莲！";
        // multi-byte punctuation is removed below as full UTF-8 sequences.
        if (c == '!' || c == '?' || c == '.' || c == ',' || c == ':' || c == ';' || c == '-' ||
            c == '_' || c == '\'' || c == '"' || c == '(' || c == ')' || c == '[' || c == ']') {
            continue;
        }
        out.push_back(static_cast<char>(c));
    }
    static const char* kPunctuation[] = {"！", "？", "。", "，", "：", "；", "・", "·",
                                         "（", "）", "【", "】", "《", "》", "「", "」",
                                         "『", "』", "～", "~", "　"};
    for (const char* p : kPunctuation) out = replaceAll(out, p, "");
    return out;
}

int titleScore(const std::string& candidate, const std::string& wanted) {
    const std::string a = normalizeTitle(candidate);
    const std::string b = normalizeTitle(wanted);
    if (a.empty() || b.empty()) return -1000;
    int score = 0;
    if (a == b) {
        score += 100;
    } else if (startsWith(a, b)) {
        score += 60;
    } else if (startsWith(b, a)) {
        // The candidate is the base title of an appended search variant such
        // as "葬送的芙莉莲 第一季".
        score += 80;
    } else if (contains(a, b)) {
        score += 35;
    } else if (contains(b, a)) {
        score += 15;
    } else {
        return -1000;
    }
    // A title that only says "葬送的芙莉莲 第二季" should not win over the
    // exact season when the user asked for the first one.
    const bool wantedSeason = contains(b, "第") && contains(b, "季");
    if (contains(a, "中配") && !contains(b, "中配")) score -= 30;
    if (contains(a, "国语") && !contains(b, "国语")) score -= 20;
    if (!wantedSeason && (contains(a, "第二季") || contains(a, "第三季") || contains(a, "第四季"))) {
        score -= 25;
    }
    if (wantedSeason) {
        // Prefer a candidate that names the same season; a bare base title is
        // usually season one and must not win for "… 第二季".
        const size_t seasonAt = b.find("第");
        const size_t jiAt = b.find("季", seasonAt == std::string::npos ? 0 : seasonAt);
        if (seasonAt != std::string::npos && jiAt != std::string::npos) {
            const std::string token = b.substr(seasonAt, jiAt - seasonAt + 1);
            if (!contains(a, token)) score -= 45;
        }
    }
    if (contains(a, "预告") || contains(a, "花絮") || contains(a, "解说") || contains(a, "混剪") ||
        contains(a, "片段")) {
        score -= 120;
    }
    return score;
}

std::vector<std::string> searchVariants(const std::string& titleCn,
                                        const std::string& titleOriginal) {
    std::vector<std::string> out;
    auto add = [&out](const std::string& value) {
        const std::string trimmed = trim(value);
        if (trimmed.empty()) return;
        if (std::find(out.begin(), out.end(), trimmed) == out.end()) out.push_back(trimmed);
    };
    auto addVariants = [&add](const std::string& raw) {
        const std::string base = trim(raw);
        if (base.empty()) return;
        add(base);
        const bool hasSeason = (contains(base, "第") && contains(base, "季")) ||
                               containsIgnoreCase(base, "season");
        if (!hasSeason) add(base + " 第一季");
    };
    addVariants(titleCn);
    if (normalizeTitle(titleOriginal) != normalizeTitle(titleCn)) addVariants(titleOriginal);
    return out;
}

// ------------------------------------------------------------- Tencent ---

struct TencentMatch {
    std::string cid;
    std::string title;
    int score = -1000;
};

bool tencentSearchBest(const std::string& keyword, TencentMatch& best) {
    const std::string searchUrl =
        "https://pbaccess.video.qq.com/trpc.videosearch.mobile_search.MultiTerminalSearch/"
        "MbSearch?vplatform=2";
    json payload = {
        {"version", "25071701"},
        {"clientType", 1},
        {"filterValue", ""},
        {"uuid", "0379274D-05A0-4EB6-A89C-878C9A460426"},
        {"query", keyword},
        {"retry", 0},
        {"pagenum", 0},
        {"isPrefetch", true},
        {"pagesize", 30},
        {"queryFrom", 0},
        {"searchDatakey", ""},
        {"transInfo", ""},
        {"isneedQc", true},
        {"preQid", ""},
        {"adClientInfo", ""},
        {"extraInfo", {{"multi_terminal_pc", "1"},
                       {"themeType", "1"},
                       {"sugRelatedIds", "{}"},
                       {"appVersion", ""}}},
    };
    const std::string referer =
        "https://v.qq.com/x/search/?q=" + urlEncode(keyword) + "&stag=&smartbox_ab=";
    const HttpResponse response =
        fetchPostJson(searchUrl, payload.dump(), referer, "https://v.qq.com");
    if (!response.ok()) {
        Logger::instance().warn("danmaku", "tencent search failed: " + response.errorSummary());
        return false;
    }
    json document;
    try {
        document = json::parse(response.text);
    } catch (const std::exception&) {
        return false;
    }

    std::vector<json> items;
    if (document.contains("data") && document["data"].is_object()) {
        const json& data = document["data"];
        if (data.contains("areaBoxList") && data["areaBoxList"].is_array()) {
            for (const auto& box : data["areaBoxList"]) {
                if (box.is_object() && box.value("boxId", "") == "MainNeed" &&
                    box.contains("itemList") && box["itemList"].is_array()) {
                    for (const auto& item : box["itemList"]) items.push_back(item);
                }
            }
        }
        if (items.empty() && data.contains("normalList") && data["normalList"].is_object()) {
            const json& normal = data["normalList"];
            if (normal.contains("itemList") && normal["itemList"].is_array()) {
                for (const auto& item : normal["itemList"]) items.push_back(item);
            }
        }
    }

    TencentMatch local;
    for (const auto& item : items) {
        if (!item.is_object()) continue;
        if (!item.contains("doc") || !item["doc"].is_object()) continue;
        // dataType 2 is a licensed series/film entry; dataType 1 is a UGC
        // clip (comments, edits) that has no episode list or danmaku.
        if (jsonIntValue(item["doc"], "dataType", 0) != 2) continue;
        const std::string cid = jsonText(item["doc"], "id");
        if (cid.empty()) continue;
        const json video = item.contains("videoInfo") && item["videoInfo"].is_object()
                               ? item["videoInfo"]
                               : json::object();
        const std::string title = jsonText(video, "title");
        int score = titleScore(title, keyword);
        if (score < -500) continue;
        const std::string typeName = jsonText(video, "typeName");
        if (contains(typeName, "动漫") || contains(typeName, "动画")) score += 15;
        const std::string subTitle = jsonText(video, "subTitle");
        if (contains(subTitle, "全网搜") || contains(subTitle, "预告")) score -= 40;
        if (score > local.score) {
            local.cid = cid;
            local.title = title;
            local.score = score;
        }
    }
    if (local.cid.empty() || local.score < 20) {
        Logger::instance().info("danmaku", "tencent: query '" + keyword + "' items=" +
                                                 std::to_string(items.size()) + " best=" +
                                                 std::to_string(local.score));
        return false;
    }
    if (local.score > best.score) best = local;
    return true;
}

bool tencentEpisodes(const std::string& cid, std::vector<std::string>& vids,
                     std::vector<std::string>& titles) {
    const std::string pageUrl =
        "https://pbaccess.video.qq.com/trpc.universal_backend_service.page_server_rpc.PageServer/"
        "GetPageData?video_appid=3000010&vversion_name=8.2.96&vversion_platform=2";
    const std::string referer = "https://v.qq.com/x/cover/" + cid + ".html";

    auto parsePage = [&](const json& document, std::vector<std::string>& tabsOut) {
        if (!document.contains("data") || !document["data"].is_object()) return;
        const json& data = document["data"];
        if (!data.contains("module_list_datas") || !data["module_list_datas"].is_array()) return;
        for (const auto& mld : data["module_list_datas"]) {
            if (!mld.is_object() || !mld.contains("module_datas")) continue;
            for (const auto& md : mld["module_datas"]) {
                if (!md.is_object()) continue;
                if (md.contains("module_params") && md["module_params"].is_object()) {
                    const json& mp = md["module_params"];
                    if (mp.contains("tabs")) {
                        try {
                            json tabs = mp["tabs"].is_string()
                                            ? json::parse(mp["tabs"].get<std::string>())
                                            : mp["tabs"];
                            if (tabs.is_array()) {
                                for (const auto& tab : tabs) {
                                    if (tab.is_object() && tab.contains("page_context") &&
                                        tab["page_context"].is_string()) {
                                        tabsOut.push_back(tab["page_context"].get<std::string>());
                                    }
                                }
                            }
                        } catch (const std::exception&) {
                        }
                    }
                }
                if (!md.contains("item_data_lists") || !md["item_data_lists"].is_object()) continue;
                const json& idl = md["item_data_lists"];
                if (!idl.contains("item_datas") || !idl["item_datas"].is_array()) continue;
                for (const auto& it : idl["item_datas"]) {
                    if (!it.is_object() || !it.contains("item_params") ||
                        !it["item_params"].is_object()) {
                        continue;
                    }
                    const json& params = it["item_params"];
                    const std::string vid = jsonText(params, "vid");
                    if (vid.empty()) continue;
                    if (jsonText(params, "is_trailer") == "1") continue;
                    if (std::find(vids.begin(), vids.end(), vid) != vids.end()) continue;
                    std::string title = jsonText(params, "title");
                    if (title.empty()) title = jsonText(params, "play_title");
                    if (title.empty()) title = jsonText(params, "union_title");
                    vids.push_back(vid);
                    titles.push_back(title);
                }
            }
        }
    };

    auto makeBody = [&cid](const std::string& context) {
        json payload = {{"has_cache", 1},
                        {"page_params",
                         {{"req_from", "web_vsite"},
                          {"page_id", "vsite_episode_list"},
                          {"page_type", "detail_operation"},
                          {"id_type", "1"},
                          {"page_size", ""},
                          {"cid", cid},
                          {"vid", ""},
                          {"lid", ""},
                          {"page_num", ""},
                          {"page_context", context},
                          {"detail_page_type", "1"}}}};
        return payload.dump();
    };

    const std::string firstContext = "cid=" + cid +
                                     "&detail_page_type=1&req_from=web_vsite&req_from_second_type="
                                     "&req_type=0";
    const HttpResponse first =
        fetchPostJson(pageUrl, makeBody(firstContext), referer, "https://v.qq.com");
    if (!first.ok()) {
        Logger::instance().warn("danmaku", "tencent episodes failed: " + first.errorSummary());
        return false;
    }
    json document;
    try {
        document = json::parse(first.text);
    } catch (const std::exception&) {
        return false;
    }
    std::vector<std::string> tabs;
    parsePage(document, tabs);
    // The first response holds page 1 together with the list of pages. Snapshot
    // that list: parsing later pages yields the tab list again, and iterating
    // the growing vector would never finish.
    const std::vector<std::string> allTabs = tabs;
    for (size_t i = 1; i < allTabs.size() && i < 8; ++i) {
        if (allTabs[i].empty() || allTabs[i] == allTabs[0]) continue;
        if (std::find(allTabs.begin(), allTabs.begin() + static_cast<long>(i), allTabs[i]) !=
            allTabs.begin() + static_cast<long>(i)) {
            continue;  // repeated page context
        }
        const HttpResponse page =
            fetchPostJson(pageUrl, makeBody(allTabs[i]), referer, "https://v.qq.com");
        if (!page.ok()) continue;
        std::vector<std::string> ignoredTabs;
        try {
            parsePage(json::parse(page.text), ignoredTabs);
        } catch (const std::exception&) {
        }
    }
    return !vids.empty();
}

struct TencentSegment {
    std::string name;
    int start = 0;
};

bool tencentSegments(const std::string& vid, std::vector<TencentSegment>& segments) {
    const HttpResponse base =
        fetchGet("https://dm.video.qq.com/barrage/base/" + vid, "https://v.qq.com/");
    if (!base.ok()) {
        Logger::instance().warn("danmaku", "tencent barrage base failed: " + base.errorSummary());
        return false;
    }
    json document;
    try {
        document = json::parse(base.text);
    } catch (const std::exception&) {
        return false;
    }
    if (!document.contains("segment_index") || !document["segment_index"].is_object()) return false;
    for (auto it = document["segment_index"].begin(); it != document["segment_index"].end(); ++it) {
        const json& value = it.value();
        if (!value.is_object()) continue;
        const std::string name = jsonText(value, "segment_name");
        if (name.empty()) continue;
        TencentSegment segment;
        segment.name = name;
        segment.start = jsonIntValue(value, "segment_start", 0);
        segments.push_back(segment);
    }
    std::sort(segments.begin(), segments.end(),
              [](const TencentSegment& a, const TencentSegment& b) { return a.start < b.start; });
    return !segments.empty();
}

void parseTencentSegment(const std::string& text, std::vector<DanmakuEntry>& out) {
    json document;
    try {
        document = json::parse(text);
    } catch (const std::exception&) {
        return;
    }
    if (!document.contains("barrage_list") || !document["barrage_list"].is_array()) return;
    for (const auto& item : document["barrage_list"]) {
        if (!item.is_object()) continue;
        const std::string content = jsonText(item, "content");
        if (content.empty()) continue;
        const double millis = parseDouble(jsonText(item, "time_offset", "0"), 0.0);
        if (millis < 0.0) continue;
        DanmakuEntry entry;
        entry.message = content;
        entry.time = millis / 1000.0;
        entry.type = 1;
        entry.color = 0xFFFFFF;
        entry.source = "[腾讯视频]";

        const std::string style = jsonText(item, "content_style");
        if (!style.empty()) {
            try {
                const json parsed = json::parse(style);
                int color = 0xFFFFFF;
                auto parseHex = [](const std::string& value) -> int {
                    const std::string hex = replaceAll(value, "#", "");
                    if (hex.empty()) return -1;
                    char* end = nullptr;
                    const long parsedValue = std::strtol(hex.c_str(), &end, 16);
                    if (end == hex.c_str() || parsedValue < 0 || parsedValue > 0xFFFFFF) return -1;
                    return static_cast<int>(parsedValue);
                };
                if (parsed.contains("gradient_colors") && parsed["gradient_colors"].is_array() &&
                    !parsed["gradient_colors"].empty()) {
                    const json& firstColor = parsed["gradient_colors"][0];
                    if (firstColor.is_string()) {
                        const int parsedColor = parseHex(firstColor.get<std::string>());
                        if (parsedColor >= 0) color = parsedColor;
                    }
                } else if (parsed.contains("color") && parsed["color"].is_string()) {
                    const int parsedColor = parseHex(parsed["color"].get<std::string>());
                    if (parsedColor >= 0) color = parsedColor;
                }
                entry.color = color;
                const int position = jsonIntValue(parsed, "position", 0);
                if (position == 2) {
                    entry.type = 5;  // top
                } else if (position == 3) {
                    entry.type = 4;  // bottom
                }
            } catch (const std::exception&) {
            }
        }
        out.push_back(std::move(entry));
    }
}

std::vector<DanmakuEntry> tencentDanmaku(const std::string& vid, int timeoutBudgetMs = 14000) {
    std::vector<DanmakuEntry> entries;
    std::vector<TencentSegment> segments;
    if (!tencentSegments(vid, segments)) return entries;
    if (segments.size() > 240) segments.resize(240);

    const auto started = std::chrono::steady_clock::now();
    const size_t batchSize = 6;
    std::vector<DanmakuEntry> all;
    for (size_t offset = 0; offset < segments.size(); offset += batchSize) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
        if (elapsed > timeoutBudgetMs) {
            Logger::instance().warn("danmaku", "tencent segment budget reached, partial result");
            break;
        }
        const size_t end = std::min(segments.size(), offset + batchSize);
        std::vector<std::future<std::vector<DanmakuEntry>>> futures;
        futures.reserve(end - offset);
        for (size_t i = offset; i < end; ++i) {
            const std::string url =
                "https://dm.video.qq.com/barrage/segment/" + vid + "/" + segments[i].name;
            futures.push_back(std::async(std::launch::async, [url]() {
                std::vector<DanmakuEntry> part;
                const HttpResponse response = fetchGet(url, "https://v.qq.com/", "", 10000);
                if (response.ok()) parseTencentSegment(response.text, part);
                return part;
            }));
        }
        for (auto& future : futures) {
            try {
                std::vector<DanmakuEntry> part = future.get();
                all.insert(all.end(), std::make_move_iterator(part.begin()),
                           std::make_move_iterator(part.end()));
            } catch (...) {
            }
        }
    }
    Logger::instance().info("danmaku", "tencent vid=" + vid + " segments=" +
                                           std::to_string(segments.size()) + " entries=" +
                                           std::to_string(all.size()));
    return all;
}

// ------------------------------------------------------------- Bilibili ---

std::string md5Hex(const std::string& value) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_Digest(value.data(), value.size(), digest, &length, EVP_md5(), nullptr);
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(length * 2);
    for (unsigned int i = 0; i < length; ++i) {
        out.push_back(hex[digest[i] >> 4]);
        out.push_back(hex[digest[i] & 0x0F]);
    }
    return out;
}

struct BiliWbiKeys {
    std::string imgKey;
    std::string subKey;
    long long fetchedAt = 0;
};

bool bilibiliWbiKeys(std::string& mixinKey) {
    static std::mutex mutex;
    static BiliWbiKeys cached;
    std::lock_guard<std::mutex> lock(mutex);
    const long long now = nowMs();
    if (cached.imgKey.empty() || now - cached.fetchedAt > 3600LL * 1000LL) {
        const HttpResponse nav = fetchGet("https://api.bilibili.com/x/web-interface/nav",
                                          "https://www.bilibili.com/");
        if (!nav.ok()) return false;
        try {
            const json document = json::parse(nav.text);
            if (!document.contains("data") || !document["data"].contains("wbi_img")) return false;
            const json& wbi = document["data"]["wbi_img"];
            const std::string img = wbi.value("img_url", "");
            const std::string sub = wbi.value("sub_url", "");
            auto keyOf = [](const std::string& url) -> std::string {
                const size_t slash = url.find_last_of('/');
                const std::string file = slash == std::string::npos ? url : url.substr(slash + 1);
                const size_t dot = file.find('.');
                return dot == std::string::npos ? file : file.substr(0, dot);
            };
            cached.imgKey = keyOf(img);
            cached.subKey = keyOf(sub);
            cached.fetchedAt = now;
        } catch (const std::exception&) {
            return false;
        }
    }
    if (cached.imgKey.empty() || cached.subKey.empty()) return false;
    static const int kMixTab[] = {46, 47, 18, 2,  53, 8,  23, 32, 15, 50, 10, 31, 58, 3,  45, 35,
                                  27, 43, 5,  49, 33, 9,  42, 19, 29, 28, 14, 39, 12, 38, 41, 13,
                                  37, 48, 7,  16, 24, 55, 40, 61, 26, 17, 0,  1,  60, 51, 30, 4,
                                  22, 25, 54, 21, 56, 59, 6,  63, 57, 62, 11, 36, 20, 34, 44, 52};
    const std::string raw = cached.imgKey + cached.subKey;
    mixinKey.clear();
    for (int index : kMixTab) {
        if (index >= 0 && index < static_cast<int>(raw.size())) mixinKey.push_back(raw[index]);
        if (mixinKey.size() >= 32) break;
    }
    return mixinKey.size() == 32;
}

std::string bilibiliSignedQuery(const std::vector<std::pair<std::string, std::string>>& params,
                                const std::string& mixinKey) {
    const long long wts = static_cast<long long>(std::time(nullptr));
    std::map<std::string, std::string> sorted;
    for (const auto& p : params) sorted[p.first] = p.second;
    sorted["wts"] = std::to_string(wts);
    std::string query;
    for (const auto& entry : sorted) {
        std::string value = entry.second;
        std::string filtered;
        for (char c : value) {
            if (c == '!' || c == '\'' || c == '(' || c == ')' || c == '*') continue;
            filtered.push_back(c);
        }
        if (!query.empty()) query += "&";
        query += urlEncode(entry.first) + "=" + urlEncode(filtered);
    }
    const std::string wRid = md5Hex(query + mixinKey);
    return query + "&w_rid=" + wRid;
}

struct BiliMatch {
    int seasonId = 0;
    int score = -1000;
    std::vector<int> episodeIds;
};

bool bilibiliSearchBest(const std::string& keyword, BiliMatch& best) {
    std::string mixinKey;
    if (!bilibiliWbiKeys(mixinKey)) return false;
    const std::string query = bilibiliSignedQuery(
        {{"search_type", "media_bangumi"},
         {"keyword", keyword},
         {"page", "1"},
         {"order", "totalrank"},
         {"platform", "pc"}},
        mixinKey);
    const std::string url =
        "https://api.bilibili.com/x/web-interface/wbi/search/type?" + query;
    const HttpResponse response =
        fetchGet(url, "https://search.bilibili.com/bangumi?keyword=" + urlEncode(keyword));
    if (!response.ok()) {
        Logger::instance().warn("danmaku", "bilibili search failed: " + response.errorSummary());
        return false;
    }
    json document;
    try {
        document = json::parse(response.text);
    } catch (const std::exception&) {
        return false;
    }
    if (!document.contains("data") || !document["data"].is_object()) return false;
    const json& data = document["data"];
    if (!data.contains("result") || !data["result"].is_array()) return false;
    BiliMatch local;
    for (const auto& item : data["result"]) {
        if (!item.is_object()) continue;
        const std::string title = jsonText(item, "title");
        int score = titleScore(title, keyword);
        if (score < -500) continue;
        if (!item.contains("season_id")) continue;
        const int seasonId = jsonIntValue(item, "season_id", 0);
        if (seasonId <= 0) continue;
        std::vector<int> episodeIds;
        if (item.contains("eps") && item["eps"].is_array()) {
            for (const auto& ep : item["eps"]) {
                if (!ep.is_object()) continue;
                const int id = jsonIntValue(ep, "id", 0);
                if (id > 0) episodeIds.push_back(id);
            }
        }
        if (score > local.score) {
            local.seasonId = seasonId;
            local.score = score;
            local.episodeIds = std::move(episodeIds);
        }
    }
    if (local.seasonId <= 0 || local.score < 20) return false;
    if (local.score > best.score) best = local;
    return true;
}

std::vector<DanmakuEntry> bilibiliDanmaku(int cid) {
    std::vector<DanmakuEntry> entries;
    if (cid <= 0) return entries;
    const HttpResponse response =
        fetchGet("https://comment.bilibili.com/" + std::to_string(cid) + ".xml",
                 "https://www.bilibili.com/");
    if (!response.ok()) {
        Logger::instance().warn("danmaku", "bilibili comment failed: " + response.errorSummary());
        return entries;
    }
    // Linear scan instead of std::regex: a busy episode's XML can be several
    // megabytes and libstdc++'s regex engine is both slow and recursion-heavy.
    const std::string& xml = response.text;
    size_t pos = 0;
    while (true) {
        const size_t tag = xml.find("<d p=\"", pos);
        if (tag == std::string::npos) break;
        const size_t pStart = tag + 6;
        const size_t pEnd = xml.find('"', pStart);
        if (pEnd == std::string::npos) break;
        const size_t gt = xml.find('>', pEnd);
        if (gt == std::string::npos) break;
        const size_t close = xml.find("</d>", gt + 1);
        if (close == std::string::npos) break;
        const std::string p = xml.substr(pStart, pEnd - pStart);
        std::string body = xml.substr(gt + 1, close - (gt + 1));
        pos = close + 4;
        // Unwrap CDATA if present, otherwise decode XML entities.
        const size_t cdata = body.find("<![CDATA[");
        if (cdata != std::string::npos) {
            const size_t cdataEnd = body.find("]]>", cdata + 9);
            if (cdataEnd != std::string::npos) {
                body = body.substr(cdata + 9, cdataEnd - (cdata + 9));
            }
        } else {
            body = decodeHtmlEntities(body);
        }
        const std::vector<std::string> parts = split(p, ',');
        if (parts.size() < 4) continue;
        DanmakuEntry entry;
        entry.time = parseDouble(parts[0], 0.0);
        const int mode = parseInt(parts[1], 1);
        entry.type = (mode == 4) ? 4 : (mode == 5 ? 5 : 1);
        entry.color = parseInt(parts[2], 0xFFFFFF) & 0xFFFFFF;
        entry.message = trim(body);
        if (entry.message.empty()) continue;
        entry.source = "[Bilibili]";
        entries.push_back(std::move(entry));
    }
    Logger::instance().info("danmaku", "bilibili cid=" + std::to_string(cid) + " entries=" +
                                           std::to_string(entries.size()));
    return entries;
}

struct ProviderResult {
    std::vector<DanmakuEntry> entries;
    std::string source;
};

ProviderResult fetchTencent(const std::string& titleCn, const std::string& titleOriginal,
                            int episode) {
    ProviderResult result;
    const std::vector<std::string> variants = searchVariants(titleCn, titleOriginal);
    TencentMatch best;
    for (const std::string& query : variants) {
        TencentMatch candidate;
        if (tencentSearchBest(query, candidate)) {
            if (candidate.score > best.score) best = candidate;
            if (best.score >= 60) break;  // confident title match
        }
    }
    if (best.cid.empty()) {
        Logger::instance().warn("danmaku", "tencent: no search hit");
        return result;
    }
    Logger::instance().info("danmaku", "tencent: selected cid=" + best.cid + " score=" +
                                             std::to_string(best.score) + " title=" + best.title);
    std::vector<std::string> vids;
    std::vector<std::string> epTitles;
    if (!tencentEpisodes(best.cid, vids, epTitles)) {
        Logger::instance().warn("danmaku", "tencent: episode list failed");
        return result;
    }
    if (vids.empty()) return result;
    int index = episode - 1;
    if (index < 0) index = 0;
    if (index >= static_cast<int>(vids.size())) {
        // Never substitute another episode's danmaku: if the matched season
        // is shorter, let another provider / search variant try instead.
        Logger::instance().info("danmaku", "tencent matched cid=" + best.cid + " with " +
                                               std::to_string(vids.size()) +
                                               " episodes, requested " + std::to_string(episode));
        return result;
    }
    Logger::instance().info("danmaku", "tencent match cid=" + best.cid + " title=" + best.title +
                                           " episodes=" + std::to_string(vids.size()) +
                                           " pick=" + std::to_string(index + 1));
    result.entries = tencentDanmaku(vids[static_cast<size_t>(index)]);
    if (!result.entries.empty()) result.source = "腾讯视频";
    return result;
}

struct BiliEpisodeRef {
    int seasonId = 0;
    int episodeId = 0;
    int cid = 0;
    bool ok() const { return cid > 0; }
};

bool resolveBilibiliEpisode(const std::string& titleCn, const std::string& titleOriginal,
                            int episode, BiliEpisodeRef& out) {
    const std::vector<std::string> variants = searchVariants(titleCn, titleOriginal);
    BiliMatch best;
    for (const std::string& query : variants) {
        BiliMatch candidate;
        if (bilibiliSearchBest(query, candidate)) {
            if (candidate.score > best.score) best = candidate;
            if (best.score >= 100) break;
        }
    }
    if (best.seasonId <= 0) return false;

    // The search result carries the episode ids but not their cids; the
    // season endpoint adds cid (the danmaku file id) per episode.
    const HttpResponse seasonResponse =
        fetchGet("https://api.bilibili.com/pgc/view/web/season?season_id=" +
                     std::to_string(best.seasonId),
                 "https://www.bilibili.com/bangumi/play/");
    if (!seasonResponse.ok()) return false;
    json season;
    try {
        season = json::parse(seasonResponse.text);
    } catch (const std::exception&) {
        return false;
    }
    if (!season.contains("result") || !season["result"].is_object()) return false;
    const json& info = season["result"];
    if (!info.contains("episodes") || !info["episodes"].is_array()) return false;

    struct BiliEpisode {
        int id = 0;
        int cid = 0;
    };
    std::vector<BiliEpisode> episodes;
    int wantedId = 0;
    if (episode - 1 >= 0 && episode - 1 < static_cast<int>(best.episodeIds.size())) {
        wantedId = best.episodeIds[static_cast<size_t>(episode - 1)];
    }
    for (const auto& ep : info["episodes"]) {
        if (!ep.is_object()) continue;
        BiliEpisode item;
        item.id = jsonIntValue(ep, "id", 0);
        item.cid = jsonIntValue(ep, "cid", 0);
        if (item.cid > 0) episodes.push_back(item);
    }
    if (episodes.empty()) return false;

    int chosenId = 0;
    int cid = 0;
    if (wantedId > 0) {
        for (const auto& ep : episodes) {
            if (ep.id == wantedId) {
                chosenId = ep.id;
                cid = ep.cid;
                break;
            }
        }
    }
    if (cid == 0) {
        int index = episode - 1;
        if (index < 0) index = 0;
        if (index >= static_cast<int>(episodes.size())) {
            Logger::instance().info("danmaku", "bilibili season " +
                                                   std::to_string(best.seasonId) + " has " +
                                                   std::to_string(episodes.size()) +
                                                   " episodes, requested " +
                                                   std::to_string(episode));
            return false;
        }
        chosenId = episodes[static_cast<size_t>(index)].id;
        cid = episodes[static_cast<size_t>(index)].cid;
    }
    out.seasonId = best.seasonId;
    out.episodeId = chosenId;
    out.cid = cid;
    return true;
}

ProviderResult fetchBilibili(const std::string& titleCn, const std::string& titleOriginal,
                             int episode) {
    ProviderResult result;
    BiliEpisodeRef ref;
    if (!resolveBilibiliEpisode(titleCn, titleOriginal, episode, ref)) return result;
    result.entries = bilibiliDanmaku(ref.cid);
    if (!result.entries.empty()) result.source = "Bilibili";
    return result;
}

// ------------------------------------------------------- 公共弹幕库 zxz ---

ProviderResult fetchZxz(const std::string& titleCn, const std::string& titleOriginal,
                        int episode) {
    ProviderResult result;
    std::string pageUrl;
    BiliEpisodeRef bili;
    if (resolveBilibiliEpisode(titleCn, titleOriginal, episode, bili) && bili.episodeId > 0) {
        pageUrl = "https://www.bilibili.com/bangumi/play/ep" + std::to_string(bili.episodeId);
    } else {
        // Fall back to a Tencent Video episode URL; the public library accepts
        // platform links as its id parameter.
        const std::vector<std::string> variants = searchVariants(titleCn, titleOriginal);
        TencentMatch best;
        for (const std::string& query : variants) {
            TencentMatch candidate;
            if (tencentSearchBest(query, candidate)) {
                if (candidate.score > best.score) best = candidate;
                if (best.score >= 60) break;
            }
        }
        if (!best.cid.empty()) {
            std::vector<std::string> vids;
            std::vector<std::string> titles;
            if (tencentEpisodes(best.cid, vids, titles) && episode >= 1 &&
                episode <= static_cast<int>(vids.size())) {
                pageUrl = "https://v.qq.com/x/cover/" + best.cid + "/" +
                          vids[static_cast<size_t>(episode - 1)] + ".html";
            }
        }
    }
    if (pageUrl.empty()) {
        Logger::instance().info("danmaku", "zxz: no platform episode matched");
        return result;
    }
    const std::string url =
        "https://danmu.zxz.ee/?type=json&id=" + urlEncode(pageUrl);
    const HttpResponse response = fetchGet(url, "https://danmu.zxz.ee/", "", 15000);
    if (!response.ok()) {
        Logger::instance().warn("danmaku", "zxz request failed: " + response.errorSummary());
        return result;
    }
    json document;
    try {
        document = json::parse(response.text);
    } catch (const std::exception&) {
        return result;
    }
    if (!document.is_object() || !document.contains("danmuku") ||
        !document["danmuku"].is_array()) {
        return result;
    }
    for (const auto& row : document["danmuku"]) {
        if (!row.is_array() || row.size() < 4) continue;
        DanmakuEntry entry;
        if (row[0].is_number()) entry.time = row[0].get<double>();
        else if (row[0].is_string()) entry.time = parseDouble(row[0].get<std::string>(), 0.0);
        else continue;
        const int mode = row[1].is_number_integer() ? row[1].get<int>()
                                                    : (row[1].is_string()
                                                           ? parseInt(row[1].get<std::string>(), 1)
                                                           : 1);
        entry.type = (mode == 4) ? 4 : (mode == 5 ? 5 : 1);
        if (row[2].is_string()) {
            const int color = parseHexColor(row[2].get<std::string>());
            entry.color = color >= 0 ? color : 0xFFFFFF;
        }
        if (!row[3].is_string()) continue;
        entry.message = row[3].get<std::string>();
        // The service prepends a welcome line the first time an id is fetched.
        if (contains(entry.message, "弹幕礼仪")) continue;
        if (entry.message.empty()) continue;
        entry.source = "[公共弹幕库]";
        result.entries.push_back(std::move(entry));
    }
    if (!result.entries.empty()) result.source = "公共弹幕库";
    Logger::instance().info("danmaku", "zxz page=" + pageUrl + " entries=" +
                                           std::to_string(result.entries.size()));
    return result;
}

// ---------------------------------------- DanDanPlay / 兼容 danmu_api 服务 ---

std::string trimApiBase(std::string base) {
    base = trim(base);
    while (!base.empty() && base.back() == '/') base.pop_back();
    const std::string suffix = "/api/v2";
    if (base.size() > suffix.size() &&
        base.compare(base.size() - suffix.size(), suffix.size(), suffix) == 0) {
        base.resize(base.size() - suffix.size());
    }
    return base;
}

HttpResponse fetchWithHeaders(const std::string& url,
                              const std::map<std::string, std::string>& extraHeaders,
                              int timeoutMs = 12000) {
    HttpRequest request;
    request.url = url;
    request.timeoutMs = timeoutMs;
    request.connectTimeoutMs = 6000;
    request.headers["user-agent"] = kBrowserUA;
    request.headers["accept"] = "application/json";
    for (const auto& entry : extraHeaders) request.headers[entry.first] = entry.second;
    return HttpClient::instance().send(request);
}

std::map<std::string, std::string> dandanSignedHeaders(const std::string& base,
                                                       const std::string& path,
                                                       const std::string& appId,
                                                       const std::string& secret) {
    const long long timestamp = static_cast<long long>(std::time(nullptr));
    const std::string payload =
        appId + std::to_string(timestamp) + path + secret;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    EVP_Digest(payload.data(), payload.size(), digest, &length, EVP_sha256(), nullptr);
    std::map<std::string, std::string> headers;
    headers["X-Auth"] = "1";
    headers["X-AppId"] = appId;
    headers["X-Timestamp"] = std::to_string(timestamp);
    headers["X-Signature"] = base64Encode(digest, length);
    (void)base;
    return headers;
}

ProviderResult fetchDandanLike(const std::string& rawBase, const std::string& titleCn,
                               const std::string& titleOriginal, int episode,
                               const std::string& appId, const std::string& appSecret,
                               bool signedMode, const std::string& sourceTag) {
    ProviderResult result;
    const std::string base = trimApiBase(rawBase);
    if (base.empty()) return result;
    auto headersFor = [&](const std::string& path) {
        if (signedMode) return dandanSignedHeaders(base, path, appId, appSecret);
        return std::map<std::string, std::string>{};
    };

    const std::vector<std::string> variants = searchVariants(titleCn, titleOriginal);
    for (const std::string& query : variants) {
        const std::string searchPath = "/api/v2/search/episodes";
        const std::string url =
            base + searchPath + "?anime=" + urlEncode(query);
        const HttpResponse search =
            fetchWithHeaders(url, headersFor(searchPath), 10000);
        if (!search.ok()) continue;
        json document;
        try {
            document = json::parse(search.text);
        } catch (const std::exception&) {
            continue;
        }
        if (!document.is_object()) continue;
        auto animes = document.find("animes");
        if (animes == document.end() || !animes->is_array()) continue;

        struct AnimeRef {
            int animeId = 0;
            int episodeId = 0;
            int score = -10000;
        };
        AnimeRef best;
        for (const auto& anime : *animes) {
            if (!anime.is_object()) continue;
            const std::string title = jsonText(anime, "animeTitle");
            if (title.empty()) continue;
            int score = titleScore(title, query);
            if (score < -500) continue;
            auto eps = anime.find("episodes");
            if (eps == anime.end() || !eps->is_array()) continue;
            int episodeId = 0;
            const auto& list = *eps;
            for (size_t i = 0; i < list.size(); ++i) {
                if (!list[i].is_object()) continue;
                const int number = jsonIntValue(list[i], "episodeNumber", 0);
                if (number == episode) {
                    episodeId = jsonIntValue(list[i], "episodeId", 0);
                    break;
                }
            }
            if (episodeId == 0 && episode >= 1 && episode <= static_cast<int>(list.size())) {
                episodeId = jsonIntValue(list[static_cast<size_t>(episode - 1)], "episodeId", 0);
            }
            if (episodeId <= 0) continue;
            if (score > best.score) {
                best.animeId = jsonIntValue(anime, "animeId", 0);
                best.episodeId = episodeId;
                best.score = score;
            }
        }
        if (best.episodeId <= 0) continue;
        const std::string commentPath = "/api/v2/comment/" + std::to_string(best.episodeId);
        const int conversion = Settings::instance().getInt(settings::kDanmakuChConvert, 0);
        const std::string commentUrl = base + commentPath + "?withRelated=true&chConvert=" +
                                       std::to_string(conversion);
        const HttpResponse comment =
            fetchWithHeaders(commentUrl, headersFor(commentPath), 15000);
        if (!comment.ok()) continue;
        json payload;
        try {
            payload = json::parse(comment.text);
        } catch (const std::exception&) {
            continue;
        }
        auto comments = payload.is_object() ? payload.find("comments") : payload.end();
        if (comments == payload.end() || !comments->is_array()) continue;
        for (const auto& item : *comments) {
            DanmakuEntry entry = DanmakuEntry::fromJson(item);
            if (entry.message.empty()) continue;
            entry.source = "[" + sourceTag + "]";
            result.entries.push_back(std::move(entry));
        }
        if (!result.entries.empty()) {
            result.source = sourceTag;
            break;
        }
    }
    Logger::instance().info("danmaku", sourceTag + " base=" + base + " entries=" +
                                           std::to_string(result.entries.size()));
    return result;
}

ProviderResult fetchDanDan(const std::string& titleCn, const std::string& titleOriginal,
                           int episode) {
    const std::string appId =
        trim(Settings::instance().getString(settings::kDanmakuDanDanAppId));
    const std::string secret =
        trim(Settings::instance().getString(settings::kDanmakuDanDanAppSecret));
    if (appId.empty() || secret.empty()) {
        Logger::instance().info("danmaku", "dandanplay: AppId/AppSecret not configured");
        return ProviderResult{};
    }
    return fetchDandanLike("https://api.dandanplay.net", titleCn, titleOriginal, episode,
                           appId, secret, true, "弹弹play");
}

ProviderResult fetchDanmuApi(const std::string& titleCn, const std::string& titleOriginal,
                             int episode) {
    const std::string custom =
        trimApiBase(Settings::instance().getString(settings::kDanmakuApiBase));
    if (!custom.empty()) {
        return fetchDandanLike(custom, titleCn, titleOriginal, episode, "", "", false,
                               "弹弹API");
    }
    static const char* kPublicNodes[] = {
        "https://danmu.api.tangbai.cc",
        "https://logvardanmu.konfan.cn/87654321",
    };
    for (const char* node : kPublicNodes) {
        ProviderResult result =
            fetchDandanLike(node, titleCn, titleOriginal, episode, "", "", false, "弹弹API");
        if (!result.entries.empty()) return result;
    }
    return ProviderResult{};
}

}  // namespace

struct DanmakuRepository::Impl {
    mutable std::mutex mutex;
    /// Bangumi subject id -> DanDanPlay bangumi id (legacy fallback).
    std::map<int, int> bangumiMatches;
    /// DanDanPlay episode id -> cached danmaku (legacy fallback).
    std::map<int, std::vector<DanmakuEntry>> cache;
    /// Request key -> resolved entries, so flipping episodes does not refetch.
    std::map<std::string, std::vector<DanmakuEntry>> resolved;
    std::map<std::string, std::string> resolvedSources;
};

DanmakuRepository::DanmakuRepository() : impl_(new Impl) {}
DanmakuRepository::~DanmakuRepository() = default;

DanmakuRepository& DanmakuRepository::instance() {
    static DanmakuRepository repository;
    return repository;
}

bool anyDanmakuSourceEnabled() {
    Settings& settings = Settings::instance();
    return settings.getBool(settings::kDanmakuSourceTencent, false) ||
           settings.getBool(settings::kDanmakuSourceBilibili, false) ||
           settings.getBool(settings::kDanmakuSourceZxz, false) ||
           settings.getBool(settings::kDanmakuSourceDanDan, false) ||
           settings.getBool(settings::kDanmakuSourceApi, false);
}

std::vector<DanmakuEntry> DanmakuRepository::forBangumiEpisode(int bangumiId, int episode,
                                                               const std::string& titleCn,
                                                               const std::string& titleOriginal,
                                                               std::string* sourceOut) {
    Settings& settings = Settings::instance();
    const bool srcTencent = settings.getBool(settings::kDanmakuSourceTencent, false);
    const bool srcBilibili = settings.getBool(settings::kDanmakuSourceBilibili, false);
    const bool srcZxz = settings.getBool(settings::kDanmakuSourceZxz, false);
    const bool srcDanDan = settings.getBool(settings::kDanmakuSourceDanDan, false);
    const bool srcApi = settings.getBool(settings::kDanmakuSourceApi, false);
    const std::string apiBase = settings.getString(settings::kDanmakuApiBase, "");
    const std::string danDanId = settings.getString(settings::kDanmakuDanDanAppId, "");

    std::string mask;
    if (srcTencent) mask += "t";
    if (srcBilibili) mask += "b";
    if (srcZxz) mask += "z";
    if (srcDanDan) mask += "d";
    if (srcApi) mask += "a";
    const std::string key =
        (bangumiId > 0 ? std::to_string(bangumiId) : titleCn + "|" + titleOriginal) + "#" +
        std::to_string(episode) + "|" + mask + "|" + apiBase + "|" + (srcDanDan ? danDanId : "");

    if (mask.empty()) {
        Logger::instance().info("danmaku", "no danmaku source enabled");
        if (sourceOut != nullptr) sourceOut->clear();
        return {};
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->resolved.find(key);
        if (it != impl_->resolved.end()) {
            if (sourceOut != nullptr) {
                auto src = impl_->resolvedSources.find(key);
                if (src != impl_->resolvedSources.end()) *sourceOut = src->second;
            }
            return it->second;
        }
    }

    ProviderResult result;
    const bool hasTitle = !trim(titleCn).empty() || !trim(titleOriginal).empty();
    auto tryProvider = [&](const char* name, const std::function<ProviderResult()>& fn) {
        if (!result.entries.empty()) return;
        try {
            ProviderResult candidate = fn();
            if (!candidate.entries.empty()) {
                result = std::move(candidate);
            } else {
                Logger::instance().info("danmaku", std::string(name) + ": no entries");
            }
        } catch (const std::exception& error) {
            Logger::instance().warn("danmaku", std::string(name) + " exception: " + error.what());
        } catch (...) {
            Logger::instance().warn("danmaku", std::string(name) + " exception");
        }
    };

    if (hasTitle && srcTencent) {
        tryProvider("tencent", [&]() { return fetchTencent(titleCn, titleOriginal, episode); });
    }
    if (hasTitle && srcBilibili) {
        tryProvider("bilibili", [&]() { return fetchBilibili(titleCn, titleOriginal, episode); });
    }
    if (hasTitle && srcZxz) {
        tryProvider("zxz", [&]() { return fetchZxz(titleCn, titleOriginal, episode); });
    }
    if (srcDanDan) {
        tryProvider("dandanplay", [&]() { return fetchDanDan(titleCn, titleOriginal, episode); });
    }
    if (srcApi) {
        tryProvider("danmuapi", [&]() { return fetchDanmuApi(titleCn, titleOriginal, episode); });
    }

    Logger::instance().info("danmaku", "episode " + std::to_string(episode) + " result=" +
                                           std::to_string(result.entries.size()) +
                                           (result.source.empty() ? "" : " source=" + result.source));
    // Only successes are cached: a transient failure should be retried the
    // next time the episode is opened.
    if (!result.entries.empty()) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->resolved[key] = result.entries;
        impl_->resolvedSources[key] = result.source;
    }
    if (sourceOut != nullptr) *sourceOut = result.source;
    return result.entries;
}

std::vector<DanmakuEntry> DanmakuRepository::forEpisodeId(int episodeId) {
    if (episodeId <= 0) return {};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->cache.find(episodeId);
        if (it != impl_->cache.end()) return it->second;
    }

    std::vector<DanmakuEntry> entries = DanmakuApi::instance().byEpisodeId(episodeId);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->cache[episodeId] = entries;
    return entries;
}

DanmakuSearchResult DanmakuRepository::search(const std::string& title) {
    return DanmakuApi::instance().search(title);
}

void DanmakuRepository::clearMatch(int bangumiId) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->bangumiMatches.erase(bangumiId);
}

void DanmakuRepository::clearCache() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->cache.clear();
    impl_->bangumiMatches.clear();
    impl_->resolved.clear();
    impl_->resolvedSources.clear();
}

}  // namespace animes5
