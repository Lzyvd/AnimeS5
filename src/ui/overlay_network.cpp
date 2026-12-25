// AnimeS5 - network diagnostics page.
//
// One page that answers "is the console online, and if not, why": the active
// proxy, DNS lookups with their console return code, real HTTPS requests to
// the internet / GitHub / Bangumi / the mirrors, and the difference between
// the console clock and the network's Date header (TLS fails with code 60
// when the clock is far off).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <borealis.hpp>
#include <borealis/core/input.hpp>
#include <borealis/core/thread.hpp>
#include <borealis/views/button.hpp>

#include "../core/http.hpp"
#include "../core/logger.hpp"
#include "../core/net_config.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"
#include "overlay_base.hpp"
#include "overlays.hpp"
#include "shell.hpp"

namespace animes5 {
namespace {

/// "Sat, 20 Dec 2026 00:00:00 GMT" -> Unix seconds, 0 when unparsable.
long long parseHttpDate(const std::string& value) {
    char month[4] = {0};
    int day = 0, year = 0, hour = 0, minute = 0, second = 0;
    if (std::sscanf(value.c_str(), "%*3s, %d %3s %d %d:%d:%d", &day, month, &year, &hour,
                    &minute, &second) != 6) {
        // Some servers omit the weekday name.
        if (std::sscanf(value.c_str(), "%d %3s %d %d:%d:%d", &day, month, &year, &hour, &minute,
                        &second) != 6) {
            return 0;
        }
    }
    static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int monthIndex = -1;
    for (int i = 0; i < 12; ++i) {
        if (std::strcmp(month, kMonths[i]) == 0) {
            monthIndex = i + 1;
            break;
        }
    }
    if (monthIndex < 0 || day < 1 || day > 31 || year < 1970) return 0;

    // Days from 1970-01-01 (Howard Hinnant's civil-to-days algorithm).
    const long long y = year - (monthIndex <= 2 ? 1 : 0);
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const long long yoe = y - era * 400;
    const long long mp = monthIndex + (monthIndex > 2 ? -3 : 9);
    const long long doy = (153 * mp + 2) / 5 + day - 1;
    const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long long days = era * 146097 + doe - 719468;
    return days * 86400LL + hour * 3600LL + minute * 60LL + second;
}

std::string formatUnixLocal(long long seconds) {
    const std::time_t value = static_cast<std::time_t>(seconds);
    std::tm parts{};
    localtime_r(&value, &parts);
    char buffer[64] = {0};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &parts);
    return buffer;
}

std::string formatUnixUtc(long long seconds) {
    const std::time_t value = static_cast<std::time_t>(seconds);
    std::tm parts{};
    gmtime_r(&value, &parts);
    char buffer[64] = {0};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S UTC", &parts);
    return buffer;
}

struct ProbeTarget {
    std::string title;
    std::string url;
    bool expectJson = false;
};

class NetworkTestOverlay : public Overlay {
public:
    enum class State { Pending, Ok, Warn, Fail };

    NetworkTestOverlay(Shell* shell, std::string context)
        : Overlay("联网测试"), shell_(shell), context_(std::move(context)) {
        auto* content = this->content();

        summary = new brls::Label();
        summary->setFontSize(type::bodyMedium);
        summary->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        summary->setWidthPercentage(100);
        summary->setMarginBottom(space::sm);
        content->addView(summary);

        auto* scroller = new brls::ScrollingFrame();
        scroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
        scroller->setGrow(1.0f);
        scroller->setWidthPercentage(100);
        auto* list = new brls::Box(brls::Axis::COLUMN);
        list->setWidthPercentage(100);
        listBox = list;

        if (!context_.empty()) {
            addRow("上次加载失败详情", context_, State::Fail);
        }
        timeRow = addRow("系统时间", "读取中…", State::Pending);
        dnsRow = addRow("DNS 解析", "等待测试…", State::Pending);
        for (const auto& probe : probes()) {
            rows.push_back({probe.title, addRow(probe.title, "等待测试…", State::Pending)});
        }
        clockRow = addRow("网络时间校准", "等待 HTTP 响应头…", State::Pending);

        retryRow = new brls::Box(brls::Axis::ROW);
        retryRow->setWidthPercentage(100);
        retryRow->setAlignItems(brls::AlignItems::CENTER);
        retryRow->setJustifyContent(brls::JustifyContent::CENTER);
        retryRow->setPadding(space::sm, space::lg, space::sm, space::lg);
        retryRow->setMarginTop(space::sm);
        retryRow->setCornerRadius(shape::cornerLarge);
        retryRow->setBackgroundColor(nvgColor(currentScheme().primaryContainer));
        retryRow->setFocusable(true);
        auto* retryLabel = new brls::Label();
        retryLabel->setText("重新测试");
        retryLabel->setFontSize(type::titleMedium);
        retryLabel->setTextColor(nvgColor(currentScheme().onPrimaryContainer));
        retryRow->addView(retryLabel);
        retryRow->registerClickAction([this](brls::View*) {
            start();
            return true;
        });
        list->addView(retryRow);

        scroller->setContentView(list);
        content->addView(scroller);

        start();
    }

    ~NetworkTestOverlay() override { alive->store(false); }

private:
    struct Row {
        std::string title;
        brls::Box* card = nullptr;
        brls::Label* titleLabel = nullptr;
        brls::Label* bodyLabel = nullptr;
        State state = State::Pending;
    };

    struct ProbeRow {
        std::string title;
        Row* row = nullptr;
    };

    Shell* shell_ = nullptr;
    std::string context_;
    brls::Label* summary = nullptr;
    brls::Box* listBox = nullptr;
    brls::Box* retryRow = nullptr;
    Row* timeRow = nullptr;
    Row* dnsRow = nullptr;
    Row* clockRow = nullptr;
    std::vector<ProbeRow> rows;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    int running = 0;

    static std::vector<ProbeTarget> probes() {
        return {
            {"互联网连通性（百度）", "https://www.baidu.com/", false},
            {"GitHub API", "https://api.github.com/zen", false},
            {"GitHub 原始文件", "https://raw.githubusercontent.com/Predidit/KazumiRules/main/index.json", true},
            {"Bangumi 官方接口", "https://api.bgm.tv/v0/subjects/2", true},
            {"Bangumi 热门镜像", "https://api.kazumi.fyi/kazumi/v1/popular/subjects?limit=1&offset=0", true},
            {"规则仓库镜像（gh-proxy）",
             "https://gh-proxy.org/https://raw.githubusercontent.com/Predidit/KazumiRules/main/index.json",
             true},
        };
    }

    Row* addRow(const std::string& title, const std::string& body, State state) {
        const Md3Scheme scheme = currentScheme();
        auto* card = new brls::Box(brls::Axis::COLUMN);
        card->setWidthPercentage(100);
        card->setPadding(space::sm, space::lg, space::sm, space::lg);
        card->setMarginBottom(space::sm);
        card->setCornerRadius(shape::cornerLarge);
        card->setBackgroundColor(nvgColor(scheme.surfaceContainer));
        card->setFocusable(true);

        auto* titleLabel = new brls::Label();
        titleLabel->setText(title);
        titleLabel->setFontSize(type::titleMedium);
        titleLabel->setTextColor(nvgColor(scheme.onSurface));
        card->addView(titleLabel);

        auto* bodyLabel = new brls::Label();
        bodyLabel->setText(body);
        bodyLabel->setFontSize(type::bodyMedium);
        bodyLabel->setTextColor(nvgColor(scheme.onSurfaceVariant));
        bodyLabel->setMarginTop(space::xxs);
        bodyLabel->setWidthPercentage(100);
        card->addView(bodyLabel);
        listBox->addView(card);

        auto* row = new Row();
        row->title = title;
        row->card = card;
        row->titleLabel = titleLabel;
        row->bodyLabel = bodyLabel;
        row->state = state;
        ownedRows.push_back(row);
        apply(row);
        return row;
    }

    std::vector<Row*> ownedRows;

    void apply(Row* row) {
        if (row == nullptr) return;
        const Md3Scheme scheme = currentScheme();
        Color titleColor = scheme.onSurface;
        if (row->state == State::Ok) titleColor = scheme.primary;
        if (row->state == State::Warn) titleColor = scheme.tertiary;
        if (row->state == State::Fail) titleColor = scheme.error;
        row->titleLabel->setText(row->title);
        row->titleLabel->setTextColor(nvgColor(titleColor));
        row->card->setBackgroundColor(nvgColor(row->state == State::Fail
                                                   ? scheme.errorContainer.withAlpha(0.35f)
                                                   : scheme.surfaceContainer));
    }

    void setRow(Row* row, const std::string& body, State state) {
        if (row == nullptr) return;
        row->bodyLabel->setText(body);
        row->bodyLabel->setTextColor(nvgColor(state == State::Fail
                                                  ? currentScheme().error
                                                  : currentScheme().onSurfaceVariant));
        row->state = state;
        apply(row);
    }

    void start() {
        const int token = ++runToken;
        setRow(timeRow, "系统中…", State::Pending);
        setRow(dnsRow, "等待测试…", State::Pending);
        for (auto& probe : rows) setRow(probe.row, "等待测试…", State::Pending);
        setRow(clockRow, "等待 HTTP 响应头…", State::Pending);
        summary->setText("当前设置：" + proxySummary() +
                         " · 测试会经过上面的代理设置，请稍候（最长约 1 分钟）");
        summary->setTextColor(nvgColor(currentScheme().onSurfaceVariant));

        auto aliveFlag = alive;
        ThreadPool::instance().post([this, aliveFlag, token]() {
            run(token, aliveFlag);
        });
    }

    int runToken = 0;

    void run(int token, std::shared_ptr<std::atomic<bool>> aliveFlag) {
        // Worker-side helper: queued work only dereferences `this` on the main
        // thread and only while the overlay is still alive, so a test that is
        // still running after the page closes touches nothing freed.
        auto onMain = [this, aliveFlag, token](std::function<void()> work) {
            brls::sync([this, aliveFlag, token, work = std::move(work)]() {
                if (!aliveFlag->load() || token != runToken) return;
                work();
            });
        };

        // 1) System clock.
        {
            const long long now = static_cast<long long>(std::time(nullptr));
            const std::string text = "系统时间：" + formatUnixLocal(now) + "（本地）\n" +
                                     formatUnixUtc(now) + "\nUnix 时间戳：" +
                                     std::to_string(now) +
                                     "\nHTTPS 证书校验依赖此时间；若与真实时间相差很大，会出现错误代码 60（证书校验失败）。";
            onMain([this, text]() { setRow(timeRow, text, State::Ok); });
        }

        // 2) DNS lookups.
        {
            const std::vector<std::string> hosts = {
                "www.baidu.com", "api.github.com", "raw.githubusercontent.com",
                "api.bgm.tv", "api.kazumi.fyi", "gh-proxy.org", "cdn.jsdelivr.net"};
            std::string lines;
            int okCount = 0;
            for (const auto& host : hosts) {
                std::string ip;
                int code = 0;
                int ms = 0;
                std::string detail;
                const bool ok = resolveHost(host, ip, code, detail, ms);
                if (ok) {
                    ++okCount;
                    lines += "✓ " + host + " → " + ip + "（" + std::to_string(ms) + " ms）";
                } else {
                    lines += "✗ " + host + "：" + detail + "（" + std::to_string(ms) + " ms）";
                }
                if (host != hosts.back()) lines += "\n";
            }
            const State state = okCount == static_cast<int>(hosts.size())
                                    ? State::Ok
                                    : (okCount > 0 ? State::Warn : State::Fail);
            const std::string text = lines;
            onMain([this, text, state]() { setRow(dnsRow, text, state); });
        }

        // 3) HTTPS probes + collect network time.
        int passed = 0;
        int reachable = 0;
        const std::vector<ProbeTarget> allProbes = probes();
        const int total = static_cast<int>(allProbes.size());
        long long networkEpoch = 0;
        std::string networkSource;
        for (size_t i = 0; i < allProbes.size(); ++i) {
            if (!aliveFlag->load()) return;
            const ProbeTarget& probe = allProbes[i];
            HttpRequest request;
            request.method = "GET";
            request.url = probe.url;
            request.timeoutMs = 8000;
            request.connectTimeoutMs = 4000;
            request.headers["User-Agent"] = "AnimeS5/1.0 (PS5)";
            const auto started = std::chrono::steady_clock::now();
            const HttpResponse response = HttpClient::instance().send(request);
            const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - started)
                                     .count();

            if (response.status > 0 && networkEpoch == 0) {
                const std::string date = response.header("date");
                if (!date.empty()) {
                    const long long parsed = parseHttpDate(date);
                    if (parsed > 0) {
                        networkEpoch = parsed;
                        networkSource = probe.title;
                    }
                }
            }

            State state = State::Fail;
            std::string body;
            if (response.ok()) {
                ++passed;
                ++reachable;
                state = State::Ok;
                body = "正常 · HTTP " + std::to_string(response.status) + " · " +
                       std::to_string(ms) + " ms · 响应 " + std::to_string(response.body.size()) +
                       " 字节";
            } else if (response.status > 0) {
                ++reachable;
                state = State::Warn;
                body = "已连通 · HTTP " + std::to_string(response.status) +
                       "（服务器有响应，状态非 2xx）· " + std::to_string(ms) + " ms";
                if (!response.error.empty()) body += "\n" + response.errorSummary();
            } else {
                body = "失败 · " + response.errorSummary() + "\n耗时 " + std::to_string(ms) +
                       " ms · 地址 " + probe.url;
                if (!response.error.empty()) body += "\n底层信息：" + response.error;
            }
            onMain([this, i, body, state]() {
                if (i < rows.size()) setRow(rows[i].row, body, state);
            });
        }

        // 4) Network time calibration.
        {
            const long long now = static_cast<long long>(std::time(nullptr));
            State state = State::Ok;
            std::string text;
            if (networkEpoch <= 0) {
                state = State::Warn;
                text = "未从任何 HTTP 响应中取得 Date 头，无法比较网络时间。\n系统时间：" +
                       formatUnixLocal(now);
            } else {
                const long long diff = now - networkEpoch;
                const long long absDiff = diff < 0 ? -diff : diff;
                text = "系统时间：" + formatUnixUtc(now) + "\n网络时间：" +
                       formatUnixUtc(networkEpoch) + "（来自 " + networkSource + "）\n相差 " +
                       std::to_string(diff) + " 秒（" +
                       (diff >= 0 ? "系统快" : "系统慢") + "）";
                if (absDiff > 60) {
                    state = State::Fail;
                    text += "\n⚠ 偏差超过 60 秒：HTTPS 握手可能失败（错误代码 60，证书校验失败）。"
                            "请在 PS5「设置 → 系统 → 日期与时间」中开启自动校准。";
                } else {
                    state = State::Ok;
                    text += "\n时间偏差在允许范围内，不会影响证书校验。";
                }
            }
            onMain([this, text, state]() { setRow(clockRow, text, state); });
        }

        // 5) Summary.
        onMain([this, passed, reachable, total]() {
            std::string text = "已连通 " + std::to_string(reachable) + "/" +
                               std::to_string(total) + " 个 HTTPS 测试，其中 " +
                               std::to_string(passed) + " 个返回正常结果。";
            if (reachable == 0) {
                text += " 全部失败：请先检查网线/Wi-Fi、代理地址与端口（当前：" + proxySummary() +
                        "），或查看下方每项的错误代码。";
                summary->setTextColor(nvgColor(currentScheme().error));
            } else if (passed < total) {
                text += " 部分站点被拦截或不可达，见下方各项详情。";
                summary->setTextColor(nvgColor(currentScheme().tertiary));
            } else {
                text += " 网络正常。";
                summary->setTextColor(nvgColor(currentScheme().primary));
            }
            summary->setText(text + "\n当前设置：" + proxySummary() +
                             " · 系统版本 " + std::string("1.0.10"));
        });
        (void)token;
        (void)shell_;
    }
};

}  // namespace

void openNetworkTestOverlay(Shell* shell, const std::string& failureContext) {
    if (shell == nullptr) return;
    auto* overlay = new NetworkTestOverlay(shell, failureContext);
    overlay->setCloseCallback([shell]() { shell->popOverlay(); });
    shell->pushOverlay(overlay);
}

}  // namespace animes5
