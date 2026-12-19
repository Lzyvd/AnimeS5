// AnimeS5 - entry point.
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <borealis.hpp>
#include <borealis/core/assets.hpp>
#include <borealis/core/font.hpp>
#include <nanovg.h>

#include "core/collect.hpp"
#include "core/http.hpp"
#include "core/image_cache.hpp"
#include "core/logger.hpp"
#include "core/store.hpp"
#include "core/util.hpp"
#include "rule/rule_engine.hpp"
#include "ui/pages.hpp"
#include "ui/shell.hpp"
#include "ui/theme.hpp"

#ifdef PS5
// The console unloads a title through its system service.
extern "C" int sceSystemServiceLoadExec(const char* path, const char* argv[]);
// Progress breadcrumb the native title's crash report reads back. Weak: the
// payload build has no title shim linked in.
extern "C" void wiliwili_mark(const char* stage) __attribute__((weak));
// Microsecond sleep, used by the loop that keeps the process alive when the
// application cannot start, so the log stays readable.
extern "C" int sceKernelUsleep(unsigned microseconds);
#endif

namespace {



/// Reads a bundled resource file. The absolute path is tried first, then the
/// path relative to the title image (the title's fopen wrapper routes relative
/// paths under /app0), then a raw open/read; every failure reason is recorded.
bool readBundledResource(const std::string& relative, std::vector<unsigned char>& out,
                         std::string& reason) {
    const std::vector<std::string> candidates = {std::string(BRLS_RESOURCES) + relative, relative};
    for (const std::string& path : candidates) {
        errno = 0;
        FILE* file = std::fopen(path.c_str(), "rb");
        if (file != nullptr) {
            unsigned char buffer[65536];
            size_t count = 0;
            while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
                out.insert(out.end(), buffer, buffer + count);
            }
            const bool failed = std::ferror(file) != 0;
            std::fclose(file);
            if (!failed && !out.empty()) return true;
            out.clear();
            reason += path + ": read failed; ";
        } else {
            reason += path + ": fopen errno " + std::to_string(errno) + "; ";
        }

        // A stdio failure says nothing about the raw syscall; try it too.
        errno = 0;
        const int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) {
            reason += path + ": open errno " + std::to_string(errno) + "; ";
            continue;
        }
        unsigned char buffer[65536];
        ssize_t count = 0;
        while ((count = ::read(fd, buffer, sizeof(buffer))) > 0) {
            out.insert(out.end(), buffer, buffer + count);
        }
        const bool failed = count < 0;
        ::close(fd);
        if (!failed && !out.empty()) return true;
        out.clear();
        reason += path + ": raw read failed; ";
    }
    return false;
}

/// Makes sure the fonts the interface draws with exist. The platform loader
/// can miss them when the console refuses permission probes on the title
/// image, so a missing font is loaded here straight from the bundled files.
void ensureFonts() {
    using namespace animes5;
    struct FontEntry {
        std::string name;
        const char* relative;
    };
    // The console's own pads are drawn with the PS5 (DualSense) glyph font;
    // the bundled switch_icons.ttf was an empty placeholder.
#ifdef PS5
    const char* iconFont = "font/keymap_ps5.ttf";
#else
    const char* iconFont = "font/keymap_xbox.ttf";
#endif
    const std::vector<FontEntry> entries = {
        {brls::FONT_REGULAR, "font/switch_font.ttf"},
        {brls::FONT_SWITCH_ICONS, iconFont},
        {brls::FONT_EMOJI, "font/emoji.ttf"},
        {brls::FONT_MATERIAL_ICONS, "material/MaterialIcons-Regular.ttf"},
    };

    bool loadedAny = false;
    for (const auto& entry : entries) {
        if (brls::Application::getFont(entry.name) != brls::FONT_INVALID) continue;
        std::vector<unsigned char> bytes;
        std::string reason;
        if (!readBundledResource(entry.relative, bytes, reason)) {
            Logger::instance().error("fonts", "cannot read " + std::string(entry.relative) + " (" +
                                                   reason + ")");
            continue;
        }
        auto* memory = static_cast<unsigned char*>(std::malloc(bytes.size()));
        if (memory == nullptr) {
            Logger::instance().error("fonts", "out of memory reading " + std::string(entry.relative));
            continue;
        }
        std::memcpy(memory, bytes.data(), bytes.size());
        if (!brls::Application::loadFontFromMemory(entry.name, memory, bytes.size(), true)) {
            Logger::instance().error("fonts", "cannot parse " + std::string(entry.relative));
            std::free(memory);
            continue;
        }
        loadedAny = true;
    }

    const int regular = brls::Application::getFont(brls::FONT_REGULAR);
    const int icons = brls::Application::getFont(brls::FONT_SWITCH_ICONS);
    const int emoji = brls::Application::getFont(brls::FONT_EMOJI);
    const int material = brls::Application::getFont(brls::FONT_MATERIAL_ICONS);
    NVGcontext* vg = brls::Application::getNVGContext();
    if (vg != nullptr && loadedAny) {
        if (regular != brls::FONT_INVALID && emoji != brls::FONT_INVALID) {
            nvgAddFallbackFontId(vg, regular, emoji);
        }
        if (regular != brls::FONT_INVALID && icons != brls::FONT_INVALID) {
            nvgAddFallbackFontId(vg, regular, icons);
        }
        if (icons != brls::FONT_INVALID && regular != brls::FONT_INVALID) {
            nvgAddFallbackFontId(vg, icons, regular);
        }
    }
    Logger::instance().info("fonts", "regular=" + std::to_string(regular) + " icons=" +
                                         std::to_string(icons) + " emoji=" + std::to_string(emoji) +
                                         " material=" + std::to_string(material));
}

/// Applies the network settings the user chose, so every request from the
/// first frame onwards already honours them.
void applyNetworkSettings() {
    using namespace animes5;
    Settings& settings = Settings::instance();

    ProxyConfig proxy;
    const std::string type = settings.getString(settings::kProxyType, "none");
    if (type == "http") proxy.type = ProxyConfig::Type::Http;
    if (type == "socks5") proxy.type = ProxyConfig::Type::Socks5;
    proxy.host = settings.getString(settings::kProxyHost);
    proxy.port = settings.getInt(settings::kProxyPort, 0);
    proxy.username = settings.getString(settings::kProxyUsername);
    proxy.password = settings.getString(settings::kProxyPassword);
    HttpClient::instance().setProxy(proxy);

    HttpClient::instance().setCookieJarPath(paths::cacheDirectory() + "/cookies.txt");
}

}  // namespace

int main(int argc, char* argv[]) {
    using namespace animes5;
    // The interface is laid out on a 1920x1080 canvas; borealis scales it to
    // the real window (1920x1080 = 1x, 3840x2160 = 2x).
    brls::Application::ORIGINAL_WINDOW_WIDTH = 1920;
    brls::Application::ORIGINAL_WINDOW_HEIGHT = 1080;
    markStage("animes5: main");

#ifdef PS5
    // A broken pipe on a socket must not kill the process.
    signal(SIGPIPE, SIG_IGN);
#endif

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-d") == 0) {
            brls::Logger::setLogLevel(brls::LogLevel::LOG_DEBUG);
        }
    }

    // The data directory has to exist before anything writes to it. On the
    // console /data can be unavailable inside a title sandbox; the title's
    // private /download0 area is the fallback the launcher itself uses.
    if (!fsutil::ensureDirectory(paths::dataRoot())) {
        const std::string fallback = "/download0/AnimeS5";
        if (fsutil::ensureDirectory(fallback)) {
            paths::setDataRoot(fallback);
        }
    }
    fsutil::ensureDirectory(paths::dataRoot());
    fsutil::ensureDirectory(paths::cacheDirectory());
    fsutil::ensureDirectory(paths::imageCacheDirectory());
    fsutil::ensureDirectory(paths::rulesDirectory());
    fsutil::ensureDirectory(paths::downloadsDirectory());

    Logger::instance().setFile(paths::logFile());
    Logger::instance().setLevel(LogLevel::Info);
    Logger::instance().info("app", "AnimeS5 starting");
    markStage("animes5: logger");

    // An exception that escapes is reported into the log before the process
    // aborts; on the console an abort leaves no other trace.
    std::set_terminate([]() {
        try {
            std::exception_ptr current = std::current_exception();
            if (current) std::rethrow_exception(current);
            animes5::Logger::instance().error("app", "terminate: no active exception");
        } catch (const std::exception& error) {
            animes5::Logger::instance().error("app", std::string("terminate: ") + error.what());
        } catch (...) {
            animes5::Logger::instance().error("app", "terminate: unknown exception");
        }
        animes5::Logger::instance().flush();
        std::abort();
    });

    Settings::instance().load();
    Logger::instance().info("app", "settings loaded");

    applyNetworkSettings();

    // The stores are read once so every page sees the same data.
    PluginRepository::instance().load();
    CollectStore::instance().load();
    HistoryStore::instance().load();
    DownloadManager::instance().load();
    Logger::instance().info("app", "stores loaded: " +
                                       std::to_string(PluginRepository::instance().count()) +
                                       " rules, " +
                                       std::to_string(CollectStore::instance().count()) +
                                       " collected, " +
                                       std::to_string(HistoryStore::instance().count()) +
                                       " history");

    // The workers the network and parsing work runs on.
    ThreadPool::instance().start(6);

    // Point the hint glyph loader at the console's own controller font.
#ifdef PS5
    brls::FontLoader::USER_ICON_PATH = BRLS_ASSET("font/keymap_ps5.ttf");
#else
    brls::FontLoader::USER_ICON_PATH = BRLS_ASSET("font/keymap_xbox.ttf");
#endif

    markStage("animes5: app init");
    if (!brls::Application::init()) {
        Logger::instance().error("app", "borealis init failed");
#ifdef PS5
        // Returning from main() on the console kills the process before the
        // log is flushed, so spin instead and leave the log readable.
        std::fflush(nullptr);
        for (;;) sceKernelUsleep(100000);
#else
        return 1;
#endif
    }

    markStage("animes5: inited");
    brls::Application::createWindow("AnimeS5");
    Logger::instance().info("app", "window created");
    markStage("animes5: window");

    ensureFonts();

    refreshTheme();

    auto* shell = new Shell();
    shell->initialize();
    // pushActivity() refills the activity from createContentView(), which is
    // the view handed to the constructor; a default-constructed Activity has
    // none and setContentView(nullptr) would dereference a null content view.
    auto* activity = new brls::Activity(shell);

    // Whenever the focused view was destroyed (a rebuilt list, a closed
    // overlay), the focus becomes empty; put it back on the topmost visible
    // layer so input keeps working.
    brls::Application::getRunLoopEvent()->subscribe([shell]() {
        if (brls::Application::getCurrentFocus() == nullptr && shell != nullptr) {
            shell->focusDefault();
        }
    });

    brls::Application::pushActivity(activity);
    Logger::instance().info("app", "entering main loop");
    markStage("animes5: loop");

    while (brls::Application::mainLoop()) {
    }

    Logger::instance().info("app", "main loop finished");
    ThreadPool::instance().stop();
#ifdef PS5
    // Ask the console to return to the home screen the same way wiliwili does;
    // falling off the end of main leaves the title suspended instead.
    const int rc = sceSystemServiceLoadExec("exit", nullptr);
    Logger::instance().error("app", "sceSystemServiceLoadExec exit returned " + std::to_string(rc));
    Logger::instance().flush();
    std::fflush(nullptr);
    for (;;) sceKernelUsleep(100000);
#else
    return 0;
#endif
}
