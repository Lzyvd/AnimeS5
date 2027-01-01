// AnimeS5 - rule manager, rule editor and the settings pages.
#include "overlays.hpp"

#include <algorithm>
#include <atomic>
#include <set>

#include <borealis/core/input.hpp>
#include <borealis/core/thread.hpp>
#include <borealis/views/button.hpp>
#include <borealis/views/dialog.hpp>

#include "../api/api.hpp"
#include "../core/collect.hpp"
#include "../core/image_cache.hpp"
#include "../core/logger.hpp"
#include "../core/net_config.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"
#include "../player/super_res.hpp"
#include "quick_wheel.hpp"
#include "../rule/rule_engine.hpp"
#include "overlay_base.hpp"

namespace animes5 {
namespace {

// ----------------------------------------------------------- rule manager ---

/// First visible, focusable view in a subtree (containers yield to children).
brls::View* firstFocusableIn(brls::View* view) {
    if (view == nullptr || view->getVisibility() != brls::Visibility::VISIBLE) return nullptr;
    if (auto* box = dynamic_cast<brls::Box*>(view)) {
        for (auto* child : box->getChildren()) {
            if (auto* found = firstFocusableIn(child)) return found;
        }
    }
    if (view->isFocusable()) return view;
    return nullptr;
}

/// The import page: the rule repository's catalogue, one row per rule. The
/// rule is downloaded and installed only when its row is activated, so the
/// user picks what to import instead of pulling the whole repository.
class RuleCatalogOverlay : public Overlay {
public:
    explicit RuleCatalogOverlay(Shell* shell) : Overlay("导入规则"), shell_(shell) {
        auto* content = this->content();

        info = new brls::Label();
        info->setFontSize(type::bodySmall);
        info->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        info->setMarginBottom(space::sm);
        info->setText("正在获取规则仓库目录…");
        content->addView(info);

        listBox = new brls::Box(brls::Axis::COLUMN);
        listBox->setGrow(1.0f);
        listBox->setWidthPercentage(100);
        content->addView(listBox);

        this->registerAction("刷新列表", brls::BUTTON_Y, [this](brls::View*) {
            load();
            return true;
        });

        markStage("animes5: rule-import-open");
        Logger::instance().info("rules", "open import page");
        showLoading("正在获取规则仓库目录…");
        load();
    }

    ~RuleCatalogOverlay() override { alive->store(false); }

private:
    Shell* shell_ = nullptr;
    brls::Label* info = nullptr;
    brls::Box* listBox = nullptr;
    std::vector<RuleCatalogEntry> entries;
    std::vector<brls::View*> rowViews;
    std::vector<brls::Label*> statusLabels;
    std::set<std::string> installing;
    std::string loadError;
    bool loading = false;
    bool cachedOnly = false;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);

    void showLoading(const std::string& text) {
        listBox->clearViews();
        rowViews.clear();
        statusLabels.clear();
        listBox->addView(makeLoading(text));
    }

    void load() {
        if (loading) return;
        loading = true;
        loadError.clear();
        cachedOnly = false;
        info->setText("正在获取规则仓库目录…");
        info->setTextColor(nvgColor(currentScheme().onSurfaceVariant));
        showLoading("正在获取规则仓库目录…");

        auto aliveFlag = alive;
        ThreadPool::instance().post([this, aliveFlag]() {
            std::vector<RuleCatalogEntry> fetched;
            std::string error;
            const bool ok = RulesRepositoryClient::instance().fetchCatalog(fetched, error);
            bool fromCache = false;
            if (!ok) {
                fromCache = RulesRepositoryClient::instance().loadCachedCatalog(fetched);
            }
            brls::sync([this, aliveFlag, fetched = std::move(fetched), error, ok, fromCache]() {
                if (!aliveFlag->load()) return;
                loading = false;
                entries = fetched;
                if (!ok) {
                    loadError = error;
                    cachedOnly = fromCache;
                }
                Logger::instance().info("rules", "catalog ready: " + std::to_string(entries.size()) +
                                                   " rules" + (loadError.empty() ? "" : "（" + loadError + "）"));
                markStage("animes5: rule-import-list");
                render();
            });
        });
    }

    std::string statusText(const RuleCatalogEntry& entry) const {
        if (installing.count(entry.name)) return "下载中…";
        Plugin existing;
        if (PluginRepository::instance().find(entry.name, existing)) {
            if (!entry.version.empty() && existing.version != entry.version) return "更新";
            return "已安装 · 重新导入";
        }
        return "导入";
    }

    void refreshStatus(size_t index) {
        if (index >= statusLabels.size() || index >= entries.size()) return;
        const RuleCatalogEntry& entry = entries[index];
        const bool busy = installing.count(entry.name) != 0;
        const bool installed = PluginRepository::instance().exists(entry.name);
        statusLabels[index]->setText(statusText(entry));
        statusLabels[index]->setTextColor(nvgColor(busy ? currentScheme().tertiary
                                                          : (installed ? currentScheme().onSurfaceVariant
                                                                       : currentScheme().primary)));
    }

    void render() {
        listBox->clearViews();
        rowViews.clear();
        statusLabels.clear();

        const Md3Scheme scheme = currentScheme();
        if (!loadError.empty()) {
            const std::string text =
                (cachedOnly ? "规则仓库暂时无法访问，显示上次缓存的目录。错误代码："
                            : "无法访问规则仓库。错误代码：") +
                loadError;
            info->setText(utf8Truncate(text, 150));
            info->setTextColor(nvgColor(scheme.error));
        } else {
            info->setText("规则仓库（KazumiRules）· 共 " + std::to_string(entries.size()) +
                          " 条 · 选中条目后才下载对应规则");
            info->setTextColor(nvgColor(scheme.onSurfaceVariant));
        }

        if (entries.empty()) {
            auto* empty = new EmptyState();
            empty->setTitle("无法获取规则列表");
            empty->setMessage(loadError.empty() ? "规则仓库没有返回任何规则"
                                                : "错误代码：" + utf8Truncate(loadError, 150));
            empty->setRetry([this]() { load(); });
            listBox->addView(empty);
            focusListIfNeeded();
            return;
        }

        auto* scroller = new brls::ScrollingFrame();
        scroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
        scroller->setGrow(1.0f);
        scroller->setWidthPercentage(100);
        auto* list = new brls::Box(brls::Axis::COLUMN);
        list->setWidthPercentage(100);

        for (size_t i = 0; i < entries.size(); ++i) {
            const RuleCatalogEntry& entry = entries[i];
            const bool installed = PluginRepository::instance().exists(entry.name);

            auto* row = new brls::Box(brls::Axis::ROW);
            row->setWidthPercentage(100);
            row->setAlignItems(brls::AlignItems::CENTER);
            row->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
            row->setPadding(space::sm, space::lg, space::sm, space::lg);
            row->setMarginBottom(space::xs);
            row->setCornerRadius(shape::cornerLarge);
            row->setBackgroundColor(nvgColor(installed ? scheme.surfaceContainer
                                                       : scheme.surfaceContainerLow));
            row->setFocusable(true);

            auto* left = new brls::Box(brls::Axis::COLUMN);
            auto* name = new brls::Label();
            name->setText(entry.name);
            name->setFontSize(type::titleMedium);
            name->setTextColor(nvgColor(scheme.onSurface));
            left->addView(name);

            std::string subtitle = "v" + entry.version;
            if (!entry.author.empty()) subtitle = entry.author + " · " + subtitle;
            if (entry.lastUpdate > 0) subtitle += " · 更新于 " + formatDate(entry.lastUpdate);
            if (entry.antiCrawlerEnabled) subtitle += " · 含验证";
            auto* detail = new brls::Label();
            detail->setText(subtitle);
            detail->setFontSize(type::bodySmall);
            detail->setTextColor(nvgColor(scheme.onSurfaceVariant));
            left->addView(detail);
            row->addView(left);

            auto* state = new brls::Label();
            state->setFontSize(type::labelLarge);
            row->addView(state);
            statusLabels.push_back(state);

            const size_t index = i;
            row->registerClickAction([this, index](brls::View*) {
                installAt(index);
                return true;
            });
            rowViews.push_back(row);
            list->addView(row);
        }

        scroller->setContentView(list);
        listBox->addView(scroller);
        for (size_t i = 0; i < entries.size(); ++i) refreshStatus(i);
        focusListIfNeeded();
    }

    /// The focus sits on the overlay itself while the catalogue is loading;
    /// once rows exist it has to move onto the first one or navigation would
    /// have nowhere to go.
    void focusListIfNeeded() {
        brls::View* current = brls::Application::getCurrentFocus();
        for (brls::View* view = current; view != nullptr; view = view->getParent()) {
            if (view == listBox) return;
        }
        if (auto* target = firstFocusableIn(listBox)) {
            brls::Application::giveFocus(target);
        }
    }

    void installAt(size_t index) {
        if (index >= entries.size()) return;
        const RuleCatalogEntry entry = entries[index];
        if (installing.count(entry.name)) return;
        installing.insert(entry.name);
        refreshStatus(index);

        auto aliveFlag = alive;
        const std::string name = entry.name;
        Logger::instance().info("rules", "download rule " + name);
        markStage("animes5: rule-import-download");
        ThreadPool::instance().post([this, aliveFlag, name, index]() {
            Plugin plugin;
            std::string error;
            const bool ok = RulesRepositoryClient::instance().fetchRule(name, plugin, error);
            int updated = 0;
            if (ok) {
                PluginRepository::instance().upsert({plugin}, nullptr, &updated);
            }
            brls::sync([this, aliveFlag, name, index, ok, error, updated]() {
                if (!aliveFlag->load()) return;
                installing.erase(name);
                if (ok) {
                    brls::Application::notify((updated > 0 ? "已更新「" : "已导入「") + name + "」");
                    Logger::instance().info("rules", "imported " + name + " v" + pluginVersion(name));
                } else {
                    Logger::instance().warn("rules", "import " + name + " failed: " + error);
                    brls::Application::notify("导入失败：" + utf8Truncate(error, 110));
                }
                markStage("animes5: rule-import-list");
                // The list may have been re-rendered while the download ran,
                // so find the row again by name rather than trusting the index.
                for (size_t i = 0; i < entries.size(); ++i) {
                    if (entries[i].name == name) {
                        refreshStatus(i);
                        break;
                    }
                }
            });
        });
    }

    std::string pluginVersion(const std::string& name) const {
        Plugin plugin;
        if (PluginRepository::instance().find(name, plugin)) return plugin.version;
        return "";
    }
};

void openRuleCatalogOverlay(Shell* shell, std::function<void()> onClosed) {
    if (shell == nullptr) return;
    auto* overlay = new RuleCatalogOverlay(shell);
    overlay->setCloseCallback([shell, onClosed]() {
        shell->popOverlay();
        if (onClosed) onClosed();
    });
    shell->pushOverlay(overlay);
}

class RuleManagerOverlay : public Overlay {
public:
    ~RuleManagerOverlay() override { alive->store(false); }

    explicit RuleManagerOverlay(Shell* shell) : Overlay("规则管理"), shell_(shell) {
        auto* content = this->content();

        auto* header = new SectionHeader();
        header->setTitle("视频源规则");
        header->setAction("全部更新", [this]() { updateFromRepository(); });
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
        addButton("导入规则", [this]() { openImportPicker(); });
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
            empty->setMessage("按「导入规则」从 Kazumi 规则仓库挑选要安装的规则，或按「全部更新」下载全部规则。");
            empty->setRetry([this]() { openImportPicker(); });
            listBox->addView(empty);
            return;
        }

        auto* scroller = new brls::ScrollingFrame();
        scroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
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

    void openImportPicker() {
        auto aliveFlag = alive;
        openRuleCatalogOverlay(shell_, [this, aliveFlag]() {
            if (!aliveFlag->load()) return;
            pendingFocus = std::min(focusedIndex, static_cast<int>(rules.size()) - 1);
            if (pendingFocus < 0) pendingFocus = 0;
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
    scroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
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

/// A focusable card: text-heavy pages use these so the scrolling frame has
/// something to move the focus (and therefore the scroll offset) between.
brls::Box* makeInfoCard(const std::string& title, const std::string& body, bool accent = false) {
    const Md3Scheme scheme = currentScheme();
    auto* card = new brls::Box(brls::Axis::COLUMN);
    card->setWidthPercentage(100);
    card->setPadding(space::md, space::lg, space::md, space::lg);
    card->setMarginBottom(space::sm);
    card->setCornerRadius(shape::cornerLarge);
    card->setBackgroundColor(nvgColor(accent ? scheme.primaryContainer : scheme.surfaceContainer));
    card->setFocusable(true);
    if (!title.empty()) {
        auto* titleLabel = new brls::Label();
        titleLabel->setText(title);
        titleLabel->setFontSize(type::titleLarge);
        titleLabel->setTextColor(nvgColor(accent ? scheme.onPrimaryContainer : scheme.onSurface));
        card->addView(titleLabel);
    }
    if (!body.empty()) {
        auto* bodyLabel = new brls::Label();
        bodyLabel->setText(body);
        bodyLabel->setFontSize(type::bodyMedium);
        bodyLabel->setTextColor(nvgColor(accent ? scheme.onPrimaryContainer : scheme.onSurfaceVariant));
        bodyLabel->setMarginTop(space::xxs);
        card->addView(bodyLabel);
    }
    return card;
}

/// The settings overlay: a list of sub-pages, selected by id.
class SettingsOverlay : public Overlay {
public:
    ~SettingsOverlay() override { alive->store(false); }

    SettingsOverlay(Shell* shell, const std::string& id)
        : Overlay(titleFor(id)), shell_(shell), id_(id) {
        auto* content = this->content();
        auto* scroller = new brls::ScrollingFrame();
        scroller->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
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
        if (id == "wheel") return "快捷轮盘";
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

            // Interface scale: the logical canvas gets smaller so every text
            // and control is drawn larger on the 4K output.
            {
                std::vector<std::string> scaleLabels;
                std::vector<std::string> scaleValues;
                for (const auto& option : uiScaleOptions()) {
                    scaleLabels.push_back(option.label);
                    scaleValues.push_back(option.id);
                }
                auto* scaleRow = new SettingRow("界面大小", "调整文字与控件的整体大小", []() {});
                scaleRow->setValue(currentUiScale().label);
                scaleRow->registerClickAction([this, scaleRow, scaleLabels, scaleValues](brls::View*) {
                    pickValue("界面大小", scaleLabels, scaleValues, currentUiScale().id,
                              [this, scaleRow](const std::string& value) {
                                  changeUiScale(value);
                                  scaleRow->setValue(currentUiScale().label);
                                  if (shell_ != nullptr) shell_->reloadTheme(id_);
                              });
                    return true;
                });
                list->addView(scaleRow);
            }

            // How lists of anime are drawn everywhere.
            {
                auto* styleRow = new SettingRow("番剧显示样式", "卡片 / 双列 / 三列 / 详细列表", []() {});
                const std::vector<std::string> styleLabels = {"卡片网格", "双列详情", "三列详情", "详细列表"};
                const std::vector<std::string> styleValues = {"card", "double", "triple", "detail"};
                auto styleText = [](const std::string& value) {
                    if (value == "double") return std::string("双列详情");
                    if (value == "triple") return std::string("三列详情");
                    if (value == "detail") return std::string("详细列表");
                    return std::string("卡片网格");
                };
                styleRow->setValue(styleText(
                    Settings::instance().getString(settings::kCardStyle, "card")));
                styleRow->registerClickAction([this, styleRow, styleLabels, styleValues, styleText](
                                                  brls::View*) {
                    const std::string current = Settings::instance().getString(
                        settings::kCardStyle, "card");
                    pickValue("番剧显示样式", styleLabels, styleValues, current,
                              [this, styleRow, styleText](const std::string& value) {
                                  Settings::instance().setString(settings::kCardStyle, value);
                                  Settings::instance().save();
                                  styleRow->setValue(styleText(value));
                                  if (shell_ != nullptr) shell_->reloadTheme(id_);
                              });
                    return true;
                });
                list->addView(styleRow);
            }

            // Background: plain colour, or an anime picture fading into the
            // background colour in the middle of the screen.
            {
                auto* bgRow = new SettingRow("背景样式", "渐变为番剧图片，下半部分保持纯色", []() {});
                const std::vector<std::string> bgLabels = {"渐变背景（番剧图片）", "纯色背景"};
                const std::vector<std::string> bgValues = {"gradient", "plain"};
                auto bgText = [](const std::string& value) {
                    return value == "plain" ? std::string("纯色背景") : std::string("渐变背景");
                };
                bgRow->setValue(bgText(Settings::instance().getString(settings::kBackground, "gradient")));
                bgRow->registerClickAction([this, bgRow, bgLabels, bgValues, bgText](brls::View*) {
                    const std::string current =
                        Settings::instance().getString(settings::kBackground, "gradient");
                    pickValue("背景样式", bgLabels, bgValues, current,
                              [this, bgRow, bgText](const std::string& value) {
                                  Settings::instance().setString(settings::kBackground, value);
                                  Settings::instance().save();
                                  bgRow->setValue(bgText(value));
                                  if (shell_ != nullptr) shell_->reloadTheme(id_);
                              });
                    return true;
                });
                list->addView(bgRow);
            }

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

        if (id_ == "wheel") {
            // The fullscreen quick wheel: four directions, each bound to an
            // action, plus how far "快捷跳过" jumps.
            {
                struct Slot {
                    const char* label;
                    const char* hint;
                    const char* key;
                    const char* fallback;
                };
                const Slot slots[] = {
                    {"快捷轮盘 · 上", "全屏按住 L2 向上推右摇杆", settings::kQuickWheelUp, "danmaku"},
                    {"快捷轮盘 · 下", "全屏按住 L2 向下推右摇杆", settings::kQuickWheelDown, "skip"},
                    {"快捷轮盘 · 左", "全屏按住 L2 向左推右摇杆", settings::kQuickWheelLeft, "prev"},
                    {"快捷轮盘 · 右", "全屏按住 L2 向右推右摇杆", settings::kQuickWheelRight, "next"},
                };
                std::vector<std::string> labels;
                std::vector<std::string> values;
                for (const auto& action : quickWheelActions()) {
                    labels.push_back(action.label);
                    values.push_back(action.id);
                }
                for (const auto& slot : slots) {
                    auto* row = new SettingRow(slot.label, slot.hint, []() {});
                    row->setValue(quickWheelActionLabel(quickWheelSlot(slot.key, slot.fallback)));
                    const std::string key = slot.key;
                    const std::string fallback = slot.fallback;
                    row->registerClickAction([row, key, fallback, labels, values](brls::View*) {
                        pickValue("快捷轮盘动作", labels, values,
                                  quickWheelSlot(key.c_str(), fallback.c_str()),
                                  [row, key](const std::string& value) {
                                      Settings::instance().setString(key, value);
                                      Settings::instance().save();
                                      row->setValue(quickWheelActionLabel(value));
                                  });
                        return true;
                    });
                    list->addView(row);
                }
                auto* skipRow = new SettingRow("快捷跳过时长", "快捷跳过默认向前跳过的秒数", []() {});
                skipRow->setValue(std::to_string(quickSkipSeconds()) + " 秒");
                skipRow->registerClickAction([skipRow](brls::View*) {
                    const std::vector<std::string> labels = {"30 秒", "60 秒", "80 秒",
                                                             "90 秒", "120 秒", "180 秒"};
                    const std::vector<std::string> values = {"30", "60", "80",
                                                             "90", "120", "180"};
                    pickValue("快捷跳过时长", labels, values, std::to_string(quickSkipSeconds()),
                              [skipRow](const std::string& value) {
                                  const int seconds = parseInt(value, 80);
                                  Settings::instance().setInt(settings::kQuickSkipSeconds, seconds);
                                  Settings::instance().save();
                                  skipRow->setValue(std::to_string(seconds) + " 秒");
                              });
                    return true;
                });
                list->addView(skipRow);
            }

            return;
        }

        if (id_ == "player") {
            auto* testRow = new SettingRow("播放测试", "播放内置 6 秒测试视频，验证解码与渲染", []() {});
            testRow->setValue("开始 ›");
            testRow->registerClickAction([this](brls::View*) {
                openPlaybackTestOverlay(shell_);
                return true;
            });
            list->addView(testRow);

            // What fills the video area while the stream is resolved/loaded:
            // a progress animation or the request log (useful for debugging
            // which parser/site failed).
            {
                auto loadingText = [](const std::string& value) {
                    return value == "animation" ? std::string("加载动画")
                                                : std::string("加载过程（调试）");
                };
                auto* loadingRow = new SettingRow("加载显示", "加载时显示动画或请求解析过程", []() {});
                loadingRow->setValue(loadingText(Settings::instance().getString(
                    settings::kPlayerLoadingStyle, "log")));
                loadingRow->registerClickAction([loadingRow, loadingText](brls::View*) {
                    const std::string current = Settings::instance().getString(
                        settings::kPlayerLoadingStyle, "log");
                    pickValue("播放加载显示", {"加载过程（调试）", "加载动画"},
                              {"log", "animation"}, current,
                              [loadingRow, loadingText](const std::string& value) {
                                  Settings::instance().setString(settings::kPlayerLoadingStyle,
                                                                 value);
                                  Settings::instance().save();
                                  loadingRow->setValue(loadingText(value));
                              });
                    return true;
                });
                list->addView(loadingRow);
            }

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

            // Display switch (off by default) and the provider switches (all
            // off by default; enable the sources you want to use).
            addToggle("显示弹幕", "默认关闭；播放时也可用快捷轮盘切换", settings::kDanmakuEnabled, false);
            addToggle("弹幕源 · 腾讯视频", "直连腾讯视频搜索与分段弹幕", settings::kDanmakuSourceTencent, false);
            addToggle("弹幕源 · Bilibili", "WBI 搜索与弹幕 XML", settings::kDanmakuSourceBilibili, false);
            addToggle("弹幕源 · 公共弹幕库", "danmu.zxz.ee 第三方聚合弹幕", settings::kDanmakuSourceZxz, false);
            addToggle("弹幕源 · 弹弹play", "使用下方 AppId / AppSecret 官方接口", settings::kDanmakuSourceDanDan, false);
            addToggle("弹幕源 · 弹弹play 兼容 API", "自定义地址或公共 danmu_api 节点", settings::kDanmakuSourceApi, false);

            auto addText = [list](const std::string& label, const std::string& hint,
                                  const char* key) {
                auto* row = new SettingRow(label, hint, []() {});
                const std::string value = Settings::instance().getString(key);
                row->setValue(value.empty() ? "未设置" : value);
                row->registerClickAction([row, key, label](brls::View*) {
                    promptText(label, Settings::instance().getString(key),
                               [row, key](const std::string& text) {
                                   Settings::instance().setString(key, trim(text));
                                   Settings::instance().save();
                                   row->setValue(trim(text).empty() ? "未设置" : trim(text));
                               });
                    return true;
                });
                list->addView(row);
            };
            addText("弹弹play AppId", "官方开放平台应用 ID（弹弹play 源）", settings::kDanmakuDanDanAppId);
            addText("弹弹play AppSecret", "官方开放平台密钥（弹弹play 源）", settings::kDanmakuDanDanAppSecret);
            addText("弹弹play 兼容 API 地址", "如自建 danmu_api：http://IP:9321 或保留默认节点",
                    settings::kDanmakuApiBase);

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

            auto* testRow = new SettingRow("联网测试", "测试互联网、GitHub、Bangumi 与时间校准", []() {});
            testRow->setValue("开始测试 ›");
            testRow->registerClickAction([this](brls::View*) {
                openNetworkTestOverlay(shell_);
                return true;
            });
            list->addView(testRow);

            addChoice("番剧条目加速", "番剧信息与评论（失败时自动切换）",
                      settings::kBangumiAcceleration, {"镜像", "直连"}, {"mirror", "direct"},
                      "mirror");
            {
                std::vector<std::string> mirrorLabels;
                std::vector<std::string> mirrorValues;
                for (const auto& option : RulesMirror::options()) {
                    mirrorValues.push_back(option.first);
                    mirrorLabels.push_back(option.second);
                }
                addChoice("规则仓库加速", "规则下载与更新（失败时自动切换）", settings::kRulesMirror,
                          mirrorLabels, mirrorValues, RulesMirror::kGhProxy);
            }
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
                              applyNetworkSettings();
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
                        Settings::instance().setString(key, trim(text));
                        Settings::instance().save();
                        row->setValue(trim(text).empty() ? "未设置" : trim(text));
                        applyNetworkSettings();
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
                const std::string sourceLabel =
                    record.pluginName.empty() ? std::string("未知源") : record.pluginName;
                auto* row = new SettingRow(
                    record.displayName(),
                    sourceLabel + " · " + record.episodeName + " · " +
                        formatDateTime(record.watchedAt),
                    []() {});
                row->setValue(std::to_string(static_cast<int>(record.progress() * 100)) + "%");
                row->registerClickAction([this, record](brls::View*) {
                    BangumiItem item;
                    item.id = record.bangumiId;
                    item.name = record.name;
                    item.nameCn = record.nameCn;
                    item.imageUrl = record.imageUrl;
                    DetailResume resume;
                    resume.pluginName = record.pluginName;
                    resume.sourceUrl = record.sourceUrl;
                    resume.episodeUrl = record.episodeUrl;
                    resume.roadName = record.roadName;
                    resume.episodeName = record.episodeName;
                    resume.episodeIndex = record.episodeIndex;
                    resume.position = record.position;
                    openDetail(shell_, item, &resume);
                    return true;
                });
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
            const std::vector<LogEntry> entries = Logger::instance().recent(240);
            list->addView(makeInfoCard("日志文件",
                                       paths::logFile() + "\n共 " + std::to_string(entries.size()) +
                                           " 条，使用上下方向键滚动查看"));
            // Group lines into focusable cards so the scrolling frame can
            // move through a long log without leaving the screen.
            const size_t perCard = 8;
            for (size_t start = 0; start < entries.size(); start += perCard) {
                std::string body;
                for (size_t i = start; i < entries.size() && i < start + perCard; ++i) {
                    if (!body.empty()) body += "\n";
                    body += Logger::format(entries[i]);
                }
                list->addView(makeInfoCard("", body));
            }
            return;
        }

        if (id_ == "about") {
            list->addView(makeInfoCard("AnimeS5",
                                       "版本 1.0.14\nPS5 一站式追番弹幕平台，兼容 Kazumi 规则。",
                                       true));
            list->addView(makeInfoCard("数据来源",
                                       "番剧数据：Bangumi\n弹幕数据：腾讯视频 / Bilibili / 公共弹幕库 / 弹弹play\n"
                                       "规则仓库：KazumiRules（Predidit）"));
            list->addView(makeInfoCard("致谢与许可",
                                       "界面框架：borealis（Apache-2.0）\n"
                                       "播放核心：mpv / FFmpeg（LGPL / GPL）\n"
                                       "超分辨率：Anime4K（MIT，bloc97）\n"
                                       "本项目基于 GPL-3.0 开源"));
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
