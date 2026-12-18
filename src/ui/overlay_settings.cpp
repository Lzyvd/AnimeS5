// AnimeS5 - rule manager, rule editor and the settings pages.
#include "overlays.hpp"

#include <algorithm>
#include <atomic>

#include <borealis/core/input.hpp>
#include <borealis/core/thread.hpp>
#include <borealis/views/button.hpp>
#include <borealis/views/dialog.hpp>

#include "../core/collect.hpp"
#include "../core/image_cache.hpp"
#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"
#include "../player/super_res.hpp"
#include "../rule/rule_engine.hpp"
#include "overlay_base.hpp"

namespace animes5 {
namespace {

// ----------------------------------------------------------- rule manager ---

class RuleManagerOverlay : public Overlay {
public:
    ~RuleManagerOverlay() override { alive->store(false); }

    explicit RuleManagerOverlay(Shell* shell) : Overlay("规则管理"), shell_(shell) {
        auto* content = this->content();

        auto* header = new SectionHeader();
        header->setTitle("视频源规则");
        header->setAction("从仓库更新", [this]() { updateFromRepository(); });
        content->addView(header);

        // The actions a rule manager needs: import, add, repository settings.
        auto* actions = new brls::Box(brls::Axis::ROW);
        actions->setWidthPercentage(100);
        actions->setMarginBottom(space::md);

        auto addButton = [actions](const std::string& text, std::function<void()> action) {
            auto* button = new brls::Button();
            button->setStyle(&brls::BUTTONSTYLE_BORDERED);
            button->setText(text);
            button->setMarginRight(space::sm);
            button->registerClickAction([action](brls::View*) {
                action();
                return true;
            });
            actions->addView(button);
        };
        addButton("导入规则", [this]() { importRules(); });
        addButton("新建规则", [this]() { openRuleEditorOverlay(shell_, nullptr); });
        addButton("规则仓库", [this]() { editRepository(); });
        content->addView(actions);

        listBox = new brls::Box(brls::Axis::COLUMN);
        listBox->setGrow(1.0f);
        listBox->setWidthPercentage(100);
        content->addView(listBox);

        this->registerAction("启用/停用", brls::BUTTON_Y, [this](brls::View*) {
            toggleFocused();
            return true;
        });
        this->registerAction("删除", brls::BUTTON_X, [this](brls::View*) {
            removeFocused();
            return true;
        });

        render();
    }

private:
    Shell* shell_ = nullptr;
    brls::Box* listBox = nullptr;
    std::vector<Plugin> rules;
    std::vector<brls::View*> rowViews;
    int focusedIndex = 0;
    int pendingFocus = -1;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);

    /// The index of the row the focus is actually on, not the last one clicked.
    int focusRowIndex() const {
        for (brls::View* view = brls::Application::getCurrentFocus(); view != nullptr;
             view = view->getParent()) {
            for (size_t i = 0; i < rowViews.size(); ++i) {
                if (rowViews[i] == view) return static_cast<int>(i);
            }
        }
        return focusedIndex;
    }

    void render() {
        listBox->clearViews();
        rowViews.clear();
        rules = PluginRepository::instance().all();

        if (rules.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("还没有规则");
            empty->setMessage("按「从仓库更新」下载 Kazumi 规则仓库，或按「导入规则」粘贴规则。");
            empty->setRetry([this]() { updateFromRepository(); });
            listBox->addView(empty);
            return;
        }

        auto* scroller = new brls::ScrollingFrame();
        scroller->setGrow(1.0f);
        scroller->setWidthPercentage(100);
        auto* list = new brls::Box(brls::Axis::COLUMN);
        list->setWidthPercentage(100);

        for (size_t i = 0; i < rules.size(); ++i) {
            const Plugin& plugin = rules[i];
            const bool enabled = PluginRepository::instance().isEnabled(plugin.name);

            auto* row = new brls::Box(brls::Axis::ROW);
            row->setWidthPercentage(100);
            row->setAlignItems(brls::AlignItems::CENTER);
            row->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
            row->setPadding(space::md, space::lg, space::md, space::lg);
            row->setMarginBottom(space::xs);
            row->setCornerRadius(shape::cornerLarge);
            row->setBackgroundColor(nvgColor(enabled ? currentScheme().surfaceContainer
                                                     : currentScheme().surfaceContainerLowest));
            row->setFocusable(true);

            auto* left = new brls::Box(brls::Axis::COLUMN);
            auto* name = new brls::Label();
            name->setText(plugin.name + (plugin.deprecated ? "（已弃用）" : ""));
            name->setFontSize(type::titleMedium);
            name->setTextColor(nvgColor(enabled ? currentScheme().onSurface
                                                : currentScheme().onSurfaceVariant));
            left->addView(name);

            auto* detail = new brls::Label();
            detail->setText("v" + plugin.version + " · api " + plugin.api +
                            (plugin.usesApiSearch() ? " · API" : " · XPath") +
                            (plugin.antiCrawlerConfig.enabled ? " · 需验证" : ""));
            detail->setFontSize(type::bodySmall);
            detail->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            left->addView(detail);
            row->addView(left);

            auto* state = new brls::Label();
            state->setText(enabled ? "已启用" : "已停用");
            state->setFontSize(type::labelLarge);
            state->setTextColor(nvgColor(enabled ? currentScheme().primary
                                                 : currentScheme().onSurfaceVariant));
            row->addView(state);

            const int index = static_cast<int>(i);
            row->registerClickAction([this, index](brls::View*) {
                focusedIndex = index;
                if (index >= 0 && index < static_cast<int>(rules.size())) {
                    openRuleEditorOverlay(shell_, &rules[static_cast<size_t>(index)]);
                }
                return true;
            });
            rowViews.push_back(row);
            list->addView(row);
        }

        scroller->setContentView(list);
        listBox->addView(scroller);

        // Rebuilding the rows destroyed the previously focused one; put the
        // focus back on the row the action applied to.
        if (pendingFocus >= 0 && !rowViews.empty()) {
            const int index = std::min(pendingFocus, static_cast<int>(rowViews.size()) - 1);
            pendingFocus = -1;
            brls::Application::giveFocus(rowViews[static_cast<size_t>(index)]);
        }
    }

    void toggleFocused() {
        const int index = focusRowIndex();
        if (index < 0 || index >= static_cast<int>(rules.size())) return;
        focusedIndex = index;
        const std::string name = rules[static_cast<size_t>(index)].name;
        const bool enabled = PluginRepository::instance().isEnabled(name);
        PluginRepository::instance().setEnabled(name, !enabled);
        pendingFocus = index;
        render();
    }

    void removeFocused() {
        const int index = focusRowIndex();
        if (index < 0 || index >= static_cast<int>(rules.size())) return;
        focusedIndex = index;
        const std::string name = rules[static_cast<size_t>(index)].name;
        auto* dialog = new brls::Dialog("删除规则「" + name + "」？");
        dialog->addButton("删除", [this, name, index]() {
            PluginRepository::instance().remove(name);
            focusedIndex = 0;
            pendingFocus = index;
            render();
        });
        dialog->addButton("取消", []() {});
        dialog->open();
    }

    void importRules() {
        promptText("导入规则", "", [this](const std::string& text) {
            // The dialog is long-lived: the result arrives after it closed.
            const PluginImportResult result = parsePluginImport(text);
            if (!result.ok()) {
                std::string message = "导入失败";
                if (!result.failures.empty()) message += "：" + result.failures.front();
                brls::Application::notify(message);
                return;
            }
            int added = 0;
            int updated = 0;
            PluginRepository::instance().upsert(result.plugins, &added, &updated);
            brls::Application::notify("导入成功：新增 " + std::to_string(added) + " 条，更新 " +
                                      std::to_string(updated) + " 条");
            render();
        });
    }

    void updateFromRepository() {
        brls::Application::notify("正在从规则仓库更新…");
        auto aliveFlag = alive;
        ThreadPool::instance().post([this, aliveFlag]() {
            std::vector<std::string> failures;
            int added = 0;
            int updated = 0;
            const bool ok = RulesRepositoryClient::instance().fetchAll(nullptr, failures, &added, &updated);
            std::string message = ok ? "更新完成：新增 " + std::to_string(added) + " 条，更新 " +
                                           std::to_string(updated) + " 条"
                                     : "更新失败：" + (failures.empty() ? "未知错误" : failures.front());
            brls::sync([this, aliveFlag, message]() {
                if (!aliveFlag->load()) return;
                brls::Application::notify(message);
                render();
            });
        });
    }

    void editRepository() {
        promptText("规则仓库地址", Settings::instance().getString(settings::kRulesRepository), [this](const std::string& text) {
            std::string error;
            if (!RulesRepositoryClient::instance().setCustomRepository(text, error)) {
                brls::Application::notify(error);
                return;
            }
            brls::Application::notify(text.empty() ? "已恢复官方仓库" : "已设置自定义仓库");
        });
    }
};

}  // namespace

void openRuleManagerOverlay(Shell* shell) {
    if (shell == nullptr) return;
    auto* overlay = new RuleManagerOverlay(shell);
    overlay->setCloseCallback([shell]() { shell->popOverlay(); });
    shell->pushOverlay(overlay);
}

// ------------------------------------------------------------ rule editor ---

void openRuleEditorOverlay(Shell* shell, const Plugin* plugin) {
    if (shell == nullptr) return;

    // Shared ownership: the field rows and the save button all capture it and
    // outlive this function.
    auto draft = std::make_shared<Plugin>(plugin != nullptr ? *plugin : Plugin::fromTemplate());
    auto* overlay = new Overlay(draft->name.empty() ? "新建规则" : "编辑规则");
    overlay->setCloseCallback([shell]() { shell->popOverlay(); });

    auto* content = overlay->content();
    auto* scroller = new brls::ScrollingFrame();
    scroller->setGrow(1.0f);
    scroller->setWidthPercentage(100);
    auto* form = new brls::Box(brls::Axis::COLUMN);
    form->setWidthPercentage(100);
    scroller->setContentView(form);
    content->addView(scroller);

    // Every editable field, with the label the rule editor uses.
    struct Field {
        std::string label;
        std::string hint;
        std::string* value;
    };
    std::vector<Field> fields = {
        {"规则名称", "必填", &draft->name},
        {"版本", "例如 1.0", &draft->version},
        {"基础地址", "例如 https://example.com/", &draft->baseUrl},
        {"搜索地址", "使用 @keyword 作为关键词占位符", &draft->searchURL},
        {"搜索结果列表 XPath", "例如 //div[@class='item']", &draft->searchList},
        {"条目名称 XPath", "相对于列表节点", &draft->searchName},
        {"条目链接 XPath", "相对于列表节点", &draft->searchResult},
        {"播放线路列表 XPath", "例如 //ul[@class='road']", &draft->chapterRoads},
        {"剧集列表 XPath", "相对于线路节点", &draft->chapterResult},
        {"User-Agent", "留空使用默认值", &draft->userAgent},
        {"Referer", "留空使用基础地址", &draft->referer},
    };

    for (auto& field : fields) {
        auto* row = new SettingRow(field.label, field.hint, []() {});
        row->setValue("");
        // The row's own click opens a text dialog for the field.
        std::string* target = field.value;
        const std::string label = field.label;
        row->registerClickAction([target, label](brls::View*) {
            promptText(label, *target, [target](const std::string& text) { *target = text; });
            return true;
        });
        form->addView(row);
    }

    // The boolean switches.
    auto addToggle = [form](const std::string& label, const std::string& hint, bool* value) {
        auto* row = new SettingRow(label, hint, []() {});
        row->setValue(*value ? "开启" : "关闭");
        row->registerClickAction([row, value](brls::View*) {
            *value = !*value;
            row->setValue(*value ? "开启" : "关闭");
            return true;
        });
        form->addView(row);
    };
    addToggle("POST 搜索", "把查询作为表单提交", &draft->usePost);
    addToggle("多播放线路", "站点提供多条线路", &draft->muliSources);
    addToggle("广告拦截", "过滤片头广告", &draft->adBlocker);

    // Save.
    auto* actions = new brls::Box(brls::Axis::ROW);
    actions->setMarginTop(space::lg);
    auto* save = new brls::Button();
    save->setStyle(&brls::BUTTONSTYLE_PRIMARY);
    save->setText("保存");
    save->setMarginRight(space::md);
    save->registerClickAction([shell, overlay, draft](brls::View*) {
        const std::vector<std::string> problems = draft->validate();
        if (!problems.empty()) {
            brls::Application::notify("无法保存：" + problems.front());
            return true;
        }
        if (PluginRepository::instance().save(*draft)) {
            brls::Application::notify("规则已保存");
            shell->popOverlay();
            shell->popOverlay();  // the editor sits above the manager
        } else {
            brls::Application::notify("保存失败");
        }
        return true;
    });
    actions->addView(save);
    form->addView(actions);

    shell->pushOverlay(overlay);
}

// --------------------------------------------------------------- settings ---

namespace {

/// The settings overlay: a list of sub-pages, selected by id.
class SettingsOverlay : public Overlay {
public:
    ~SettingsOverlay() override { alive->store(false); }

    SettingsOverlay(Shell* shell, const std::string& id)
        : Overlay(titleFor(id)), shell_(shell), id_(id) {
        auto* content = this->content();
        auto* scroller = new brls::ScrollingFrame();
        scroller->setGrow(1.0f);
        scroller->setWidthPercentage(100);
        auto* list = new brls::Box(brls::Axis::COLUMN);
        list->setWidthPercentage(100);
        scroller->setContentView(list);
        content->addView(scroller);

        build(list);
    }

private:
    Shell* shell_ = nullptr;
    std::string id_;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);

    static std::string titleFor(const std::string& id) {
        if (id == "history") return "观看历史";
        if (id == "downloads") return "下载";
        if (id == "player") return "播放设置";
        if (id == "danmaku") return "弹幕设置";
        if (id == "network") return "网络与代理";
        if (id == "interface") return "界面";
        if (id == "sync") return "同步";
        if (id == "storage") return "存储";
        if (id == "logs") return "日志";
        if (id == "about") return "关于";
        return "设置";
    }

    void build(brls::Box* list) {
        Settings& settings = Settings::instance();

        if (id_ == "interface") {
            // The start page, which the brief asks to be changeable.
            std::vector<std::string> labels;
            std::vector<std::string> values;
            for (int i = 0; i < kPageCount; ++i) {
                labels.emplace_back(pageTitle(static_cast<Page>(i)));
                values.emplace_back(pageSettingValue(static_cast<Page>(i)));
            }
            auto* startRow = new SettingRow("启动页面", "打开应用时显示的页面", []() {});
            startRow->setValue(pageTitle(pageFromSettingValue(
                settings.getString(settings::kStartPage, settings::kDefaultStartPage))));
            startRow->registerClickAction([startRow, labels, values](brls::View*) {
                pickValue("启动页面", labels, values,
                          Settings::instance().getString(settings::kStartPage,
                                                         settings::kDefaultStartPage),
                          [startRow](const std::string& value) {
                              Settings::instance().setString(settings::kStartPage, value);
                              Settings::instance().save();
                              startRow->setValue(pageTitle(pageFromSettingValue(value)));
                          });
                return true;
            });
            list->addView(startRow);

            // The theme seed.
            std::vector<std::string> seedLabels;
            std::vector<std::string> seedValues;
            for (const auto& seed : md3Seeds()) {
                seedLabels.push_back(seed.second.first);
                seedValues.push_back(seed.first);
            }
            auto* seedRow = new SettingRow("主题配色", "Material Design 3 配色方案", []() {});
            seedRow->setValue(settings.getString(settings::kThemeColor, "violet"));
            seedRow->registerClickAction([this, seedRow, seedLabels, seedValues](brls::View*) {
                pickValue("主题配色", seedLabels, seedValues,
                          Settings::instance().getString(settings::kThemeColor, "violet"),
                          [this, seedRow](const std::string& value) {
                              Settings::instance().setString(settings::kThemeColor, value);
                              Settings::instance().save();
                              // Rebuild the whole UI: views capture their
                              // colours when constructed, so only fresh views
                              // show the new scheme in every place.
                              refreshTheme();
                              if (shell_ != nullptr) shell_->reloadTheme(id_);
                          });
                return true;
            });
            list->addView(seedRow);

            auto* modeRow = new SettingRow("深色模式", "大屏环境推荐深色", []() {});
            const bool dark = settings.getString(settings::kThemeMode, "dark") != "light";
            modeRow->setValue(dark ? "深色" : "浅色");
            modeRow->registerClickAction([this, modeRow](brls::View*) {
                const bool nowDark =
                    Settings::instance().getString(settings::kThemeMode, "dark") != "light";
                Settings::instance().setString(settings::kThemeMode, nowDark ? "light" : "dark");
                Settings::instance().save();
                refreshTheme();
                if (shell_ != nullptr) shell_->reloadTheme(id_);
                return true;
            });
            list->addView(modeRow);

            auto* nsfwRow = new SettingRow("显示 NSFW 条目", "搜索与榜单中包含成人条目", []() {});
            const bool nsfw = settings.getBool(settings::kNsfwEnabled, false);
            nsfwRow->setValue(nsfw ? "开启" : "关闭");
            nsfwRow->registerClickAction([nsfwRow](brls::View*) {
                const bool now = Settings::instance().getBool(settings::kNsfwEnabled, false);
                Settings::instance().setBool(settings::kNsfwEnabled, !now);
                Settings::instance().save();
                nsfwRow->setValue(!now ? "开启" : "关闭");
                return true;
            });
            list->addView(nsfwRow);
            return;
        }

        if (id_ == "player") {
            auto addToggle = [list](const std::string& label, const std::string& hint,
                                    const char* key, bool fallback) {
                auto* row = new SettingRow(label, hint, []() {});
                const bool value = Settings::instance().getBool(key, fallback);
                row->setValue(value ? "开启" : "关闭");
                row->registerClickAction([row, key, fallback](brls::View*) {
                    const bool now = Settings::instance().getBool(key, fallback);
                    Settings::instance().setBool(key, !now);
                    Settings::instance().save();
                    row->setValue(!now ? "开启" : "关闭");
                    return true;
                });
                list->addView(row);
            };
            addToggle("硬件解码", "使用主机的硬件解码器，支持 4K 与 HDR",
                      settings::kPlayerHardwareDecode, true);
            addToggle("低内存模式", "降低缓存，适合内存紧张时", settings::kPlayerLowMemory, false);

            // Super resolution.
            auto* superRow = new SettingRow("超分辨率", "Anime4K 实时超分", []() {});
            superRow->setValue(superResolutionLabel(superResolutionMode()));
            superRow->registerClickAction([superRow](brls::View*) {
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
                          [superRow](const std::string& value) {
                              Settings::instance().setInt(settings::kSuperResolutionMode,
                                                          parseInt(value, 1));
                              Settings::instance().save();
                              superRow->setValue(superResolutionLabel(
                                  static_cast<SuperResolutionMode>(parseInt(value, 1))));
                          });
                return true;
            });
            list->addView(superRow);
            return;
        }

        if (id_ == "danmaku") {
            auto addToggle = [list](const std::string& label, const std::string& hint,
                                    const char* key, bool fallback) {
                auto* row = new SettingRow(label, hint, []() {});
                const bool value = Settings::instance().getBool(key, fallback);
                row->setValue(value ? "开启" : "关闭");
                row->registerClickAction([row, key, fallback](brls::View*) {
                    const bool now = Settings::instance().getBool(key, fallback);
                    Settings::instance().setBool(key, !now);
                    Settings::instance().save();
                    row->setValue(!now ? "开启" : "关闭");
                    return true;
                });
                list->addView(row);
            };
            addToggle("显示弹幕", "", settings::kDanmakuEnabled, true);
            addToggle("屏蔽顶部弹幕", "", settings::kDanmakuBlockTop, false);
            addToggle("屏蔽底部弹幕", "", settings::kDanmakuBlockBottom, false);
            addToggle("屏蔽滚动弹幕", "", settings::kDanmakuBlockScroll, false);
            addToggle("屏蔽彩色弹幕", "", settings::kDanmakuBlockColor, false);

            auto* convertRow = new SettingRow("简繁转换", "弹幕文字转换", []() {});
            const int conversion = settings.getInt(settings::kDanmakuChConvert, 0);
            convertRow->setValue(conversion == 1 ? "转简体" : (conversion == 2 ? "转繁体" : "不转换"));
            convertRow->registerClickAction([convertRow](brls::View*) {
                pickValue("简繁转换", {"不转换", "转简体", "转繁体"}, {"0", "1", "2"},
                          std::to_string(Settings::instance().getInt(settings::kDanmakuChConvert, 0)),
                          [convertRow](const std::string& value) {
                              const int mode = parseInt(value, 0);
                              Settings::instance().setInt(settings::kDanmakuChConvert, mode);
                              Settings::instance().save();
                              convertRow->setValue(mode == 1 ? "转简体"
                                                             : (mode == 2 ? "转繁体" : "不转换"));
                          });
                return true;
            });
            list->addView(convertRow);
            return;
        }

        if (id_ == "network") {
            auto addChoice = [list](const std::string& label, const std::string& hint,
                                    const char* key, const std::vector<std::string>& labels,
                                    const std::vector<std::string>& values,
                                    const std::string& fallback) {
                auto* row = new SettingRow(label, hint, []() {});
                const std::string value = Settings::instance().getString(key, fallback);
                const size_t index = std::find(values.begin(), values.end(), value) - values.begin();
                row->setValue(index < labels.size() ? labels[index] : value);
                row->registerClickAction([row, key, label, labels, values, fallback](brls::View*) {
                    pickValue(label, labels, values,
                              Settings::instance().getString(key, fallback),
                              [row, key, labels, values](const std::string& picked) {
                                  Settings::instance().setString(key, picked);
                                  Settings::instance().save();
                                  const size_t i =
                                      std::find(values.begin(), values.end(), picked) - values.begin();
                                  row->setValue(i < labels.size() ? labels[i] : picked);
                              });
                    return true;
                });
                list->addView(row);
            };

            addChoice("番剧条目加速", "番剧信息与评论（失败时自动切换）",
                      settings::kBangumiAcceleration, {"镜像", "直连"}, {"mirror", "direct"},
                      "mirror");
            addChoice("规则仓库加速", "规则下载与更新（失败时自动切换）", settings::kRulesMirror,
                      {"jsDelivr", "gh-proxy", "直连", "GitCode", "fastly", "ghfast"},
                      {"jsdelivr", "ghproxy", "github", "gitcode", "fastly", "ghfast"},
                      "jsdelivr");
            addChoice("图片加速", "封面与头像（直连失败时自动走镜像）", settings::kImageAcceleration,
                      {"直连", "镜像"}, {"direct", "mirror"}, "direct");

            // The proxy, which the brief asks for.
            auto* proxyRow = new SettingRow("代理", "HTTP 或 SOCKS5", []() {});
            const std::string proxyType = settings.getString(settings::kProxyType, "none");
            proxyRow->setValue(proxyType == "none" ? "未启用" : proxyType);
            proxyRow->registerClickAction([proxyRow](brls::View*) {
                pickValue("代理类型", {"不使用代理", "HTTP", "SOCKS5"}, {"none", "http", "socks5"},
                          Settings::instance().getString(settings::kProxyType, "none"),
                          [proxyRow](const std::string& value) {
                              Settings::instance().setString(settings::kProxyType, value);
                              Settings::instance().save();
                              proxyRow->setValue(value == "none" ? "未启用" : value);
                          });
                return true;
            });
            list->addView(proxyRow);

            auto addText = [list](const std::string& label, const std::string& hint,
                                  const char* key) {
                auto* row = new SettingRow(label, hint, []() {});
                row->setValue(Settings::instance().getString(key).empty()
                                  ? "未设置"
                                  : Settings::instance().getString(key));
                row->registerClickAction([row, key, label](brls::View*) {
                    promptText(label, Settings::instance().getString(key), [row, key](const std::string& text) {
                        Settings::instance().setString(key, text);
                        Settings::instance().save();
                        row->setValue(text.empty() ? "未设置" : text);
                    });
                    return true;
                });
                list->addView(row);
            };
            addText("代理地址", "例如 127.0.0.1", settings::kProxyHost);
            addText("代理端口", "例如 7890", settings::kProxyPort);
            addText("代理用户名", "可选", settings::kProxyUsername);
            addText("代理密码", "可选", settings::kProxyPassword);
            return;
        }

        if (id_ == "sync") {
            auto* tokenRow = new SettingRow("Bangumi 访问令牌", "用于追番同步", []() {});
            tokenRow->setValue(settings.getString(settings::kBangumiToken).empty() ? "未设置" : "已设置");
            tokenRow->registerClickAction([tokenRow](brls::View*) {
                promptText("Bangumi 访问令牌", Settings::instance().getString(settings::kBangumiToken), [tokenRow](const std::string& text) {
                    Settings::instance().setString(settings::kBangumiToken, trim(text));
                    Settings::instance().save();
                    tokenRow->setValue(trim(text).empty() ? "未设置" : "已设置");
                });
                return true;
            });
            list->addView(tokenRow);

            auto* syncRow = new SettingRow("立即同步", "与 Bangumi 双向同步追番", []() {});
            syncRow->setValue("›");
            syncRow->registerClickAction([this](brls::View*) {
                if (!BangumiApi::instance().hasToken()) {
                    brls::Application::notify("请先填写 Bangumi 访问令牌");
                    return true;
                }
                brls::Application::notify("正在同步…");
                ThreadPool::instance().post([]() {
                    const int merged = CollectStore::instance().syncFromBangumi();
                    CollectStore::instance().syncToBangumi();
                    brls::sync([merged]() {
                        brls::Application::notify("同步完成，共同步 " + std::to_string(merged) +
                                                  " 个条目");
                    });
                });
                return true;
            });
            list->addView(syncRow);

            auto addText = [list](const std::string& label, const std::string& hint,
                                  const char* key) {
                auto* row = new SettingRow(label, hint, []() {});
                const std::string value = Settings::instance().getString(key);
                row->setValue(value.empty() ? "未设置" : value);
                row->registerClickAction([row, key, label](brls::View*) {
                    promptText(label, Settings::instance().getString(key), [row, key](const std::string& text) {
                        Settings::instance().setString(key, text);
                        Settings::instance().save();
                        row->setValue(text.empty() ? "未设置" : text);
                    });
                    return true;
                });
                list->addView(row);
            };
            addText("WebDAV 地址", "例如 https://dav.example.com/animes5", settings::kWebdavUrl);
            addText("WebDAV 用户名", "", settings::kWebdavUsername);
            addText("WebDAV 密码", "", settings::kWebdavPassword);
            return;
        }

        if (id_ == "history") {
            const std::vector<HistoryRecord> records = HistoryStore::instance().all();
            if (records.empty()) {
                auto* empty = new EmptyState();
                empty->setTitle("还没有观看记录");
                list->addView(empty);
                return;
            }
            for (const auto& record : records) {
                auto* row = new SettingRow(record.displayName(),
                                           record.episodeName + " · " +
                                               formatDateTime(record.watchedAt),
                                           []() {});
                row->setValue(std::to_string(static_cast<int>(record.progress() * 100)) + "%");
                list->addView(row);
            }
            return;
        }

        if (id_ == "downloads") {
            const std::vector<DownloadTask> tasks = DownloadManager::instance().all();
            if (tasks.empty()) {
                auto* empty = new EmptyState();
                empty->setTitle("没有下载任务");
                list->addView(empty);
                return;
            }
            for (const auto& task : tasks) {
                auto* row = new SettingRow(task.name + " · " + task.episodeName,
                                           downloadStateLabel(task.state), []() {});
                row->setValue(std::to_string(static_cast<int>(task.progress() * 100)) + "%");
                list->addView(row);
            }
            return;
        }

        if (id_ == "storage") {
            auto* cacheRow = new SettingRow("图片缓存", "清除后封面会重新下载", []() {});
            const size_t size = ImageCache::instance().size();
            cacheRow->setValue(std::to_string(size / (1024 * 1024)) + " MB");
            cacheRow->registerClickAction([cacheRow](brls::View*) {
                const size_t freed = ImageCache::instance().clear();
                cacheRow->setValue("已清除 " + std::to_string(freed / (1024 * 1024)) + " MB");
                return true;
            });
            list->addView(cacheRow);

            auto* dataRow = new SettingRow("数据目录", paths::dataRoot(), []() {});
            dataRow->setValue("");
            list->addView(dataRow);
            return;
        }

        if (id_ == "logs") {
            const std::vector<LogEntry> entries = Logger::instance().recent(200);
            for (const auto& entry : entries) {
                auto* label = new brls::Label();
                label->setText(Logger::format(entry));
                label->setFontSize(type::bodySmall);
                label->setTextColor(nvgColor(entry.level == LogLevel::Error
                                                 ? currentScheme().error
                                                 : currentScheme().onSurfaceVariant));
                label->setMarginBottom(space::xxs);
                list->addView(label);
            }
            return;
        }

        if (id_ == "about") {
            auto* name = new brls::Label();
            name->setText("AnimeS5");
            name->setFontSize(type::displaySmall);
            name->setTextColor(nvgColor(currentScheme().primary));
            list->addView(name);

            auto* version = new brls::Label();
            version->setText("版本 1.0.6");
            version->setFontSize(type::titleMedium);
            version->setTextColor(nvgColor(currentScheme().onSurface));
            version->setMarginTop(space::xs);
            list->addView(version);

            auto* description = new brls::Label();
            description->setText("PS5 一站式追番弹幕平台，兼容 Kazumi 规则。");
            description->setFontSize(type::bodyMedium);
            description->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            description->setMarginTop(space::md);
            list->addView(description);

            auto* thanks = new brls::Label();
            thanks->setText("规则仓库：KazumiRules（Predidit）\n界面框架：borealis\n"
                            "播放：mpv / FFmpeg\n超分辨率：Anime4K（bloc97，MIT）");
            thanks->setFontSize(type::bodySmall);
            thanks->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
            thanks->setMarginTop(space::md);
            list->addView(thanks);
            return;
        }
    }
};

}  // namespace

void openSettingsOverlay(Shell* shell, const std::string& id) {
    if (shell == nullptr) return;
    auto* overlay = new SettingsOverlay(shell, id);
    overlay->setCloseCallback([shell]() { shell->popOverlay(); });
    shell->pushOverlay(overlay);
}

}  // namespace animes5
