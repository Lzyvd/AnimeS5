// AnimeS5 - entry point.
#include <csignal>
#include <cstdio>
#include <cstring>

#include <borealis.hpp>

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
// Microsecond sleep, used by the loop that keeps the process alive when the
// application cannot start, so the log stays readable.
extern "C" int sceKernelUsleep(unsigned microseconds);
#endif

namespace {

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

#ifdef PS5
    // A broken pipe on a socket must not kill the process.
    signal(SIGPIPE, SIG_IGN);
#endif

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-d") == 0) {
            brls::Logger::setLogLevel(brls::LogLevel::LOG_DEBUG);
        }
    }

    // The data directory has to exist before anything writes to it.
    fsutil::ensureDirectory(paths::dataRoot());
    fsutil::ensureDirectory(paths::cacheDirectory());
    fsutil::ensureDirectory(paths::imageCacheDirectory());
    fsutil::ensureDirectory(paths::rulesDirectory());
    fsutil::ensureDirectory(paths::downloadsDirectory());

    Logger::instance().setFile(paths::logFile());
    Logger::instance().setLevel(LogLevel::Info);
    Logger::instance().info("app", "AnimeS5 starting");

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

    brls::Application::createWindow("AnimeS5");
    Logger::instance().info("app", "window created");

    refreshTheme();

    auto* activity = new brls::Activity();
    auto* shell = new Shell();
    shell->initialize();
    activity->setContentView(shell);

    // A completion queue is drained on the UI thread, so network results are
    // applied without locking the frame loop.
    brls::Application::getRunLoopEvent()->subscribe([]() {
        // Nothing to drain for now; the pages apply their own results.
    });

    brls::Application::pushActivity(activity);
    Logger::instance().info("app", "entering main loop");

    while (brls::Application::mainLoop()) {
    }

    Logger::instance().info("app", "main loop finished");
    ThreadPool::instance().stop();
    return 0;
}
