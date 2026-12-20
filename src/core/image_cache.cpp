// AnimeS5 - image cache implementation.
#include "image_cache.hpp"

#include <algorithm>
#include <map>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "http.hpp"
#include "logger.hpp"
#include "offline.hpp"
#include "store.hpp"
#include "util.hpp"

namespace animes5 {
namespace {

/// The default cap. Covers are small, and the console's internal storage is
/// shared with games, so the cache stays modest.
constexpr size_t kDefaultLimit = 256u * 1024u * 1024u;

/// How many images stay in memory. A grid shows a few dozen at a time.
constexpr size_t kMemoryEntries = 160;

}  // namespace

struct ImageCache::Impl {
    mutable std::mutex mutex;
    /// url hash -> bytes, most recently used last.
    std::vector<std::pair<std::string, std::string>> memory;
    size_t limit = kDefaultLimit;

    std::string pathFor(const std::string& url) const {
        return paths::imageCacheDirectory() + "/" + hashHex(url) + ".img";
    }

    void remember(const std::string& key, const std::string& bytes) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& entry : memory) {
            if (entry.first == key) {
                entry.second = bytes;
                return;
            }
        }
        memory.emplace_back(key, bytes);
        while (memory.size() > kMemoryEntries) memory.erase(memory.begin());
    }

    bool recall(const std::string& key, std::string& bytes) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = memory.begin(); it != memory.end(); ++it) {
            if (it->first == key) {
                bytes = it->second;
                // Move to the back so the eviction above drops the coldest.
                memory.erase(it);
                memory.emplace_back(key, bytes);
                return true;
            }
        }
        return false;
    }
};

ImageCache::ImageCache() : impl_(new Impl) {
    fsutil::ensureDirectory(paths::imageCacheDirectory());
}

ImageCache::~ImageCache() = default;

ImageCache& ImageCache::instance() {
    static ImageCache cache;
    return cache;
}

void ImageCache::load(const std::string& url, std::function<void(const std::string&)> onReady) {
    if (url.empty() || !onReady) return;

    const std::string key = hashHex(url);
    std::string bytes;
    if (impl_->recall(key, bytes)) {
        onReady(bytes);
        return;
    }

    const std::string path = impl_->pathFor(url);
    ThreadPool::instance().post([this, url, key, path, onReady = std::move(onReady)]() {
        std::string content;

        // A bundled cover from the offline snapshot.
        if (startsWith(url, "offline:")) {
            if (OfflineData::readCover(url, content)) {
                impl_->remember(key, content);
                onReady(content);
            } else {
                onReady(std::string());
            }
            return;
        }

        // Disk first: a cover that was fetched once stays available offline.
        if (fsutil::readFile(path, content) && !content.empty()) {
            impl_->remember(key, content);
            onReady(content);
            return;
        }

        std::string why;
        auto download = [&why](const std::string& candidate) -> std::string {
            HttpRequest request;
            request.method = "GET";
            request.url = candidate;
            request.timeoutMs = 8000;
            request.connectTimeoutMs = 3500;
            const HttpResponse response = HttpClient::instance().send(request);
            if (!response.ok() || response.body.empty()) {
                why = response.errorSummary().empty()
                          ? ("HTTP " + std::to_string(response.status))
                          : response.errorSummary();
                return "";
            }
            return response.body;
        };

        std::string body = download(url);
        if (body.empty() && url.find("wsrv.nl") == std::string::npos &&
            url.find("weserv.nl") == std::string::npos &&
            url.find("bgm.tv") != std::string::npos) {
            // The direct image host is blocked on some networks; the same
            // image through an image proxy keeps the covers visible.
            const size_t scheme = url.find("://");
            const std::string withoutScheme =
                scheme == std::string::npos ? url : url.substr(scheme + 3);
            const std::string encoded = urlEncode(withoutScheme);
            body = download("https://wsrv.nl/?url=" + encoded + "&w=400&output=jpg");
            if (body.empty()) {
                body = download("https://images.weserv.nl/?url=" + encoded + "&w=400&output=jpg");
            }
        }
        if (body.empty()) {
            Logger::instance().warn("image", "failed to load " + utf8Truncate(url, 100) + "（" +
                                               utf8Truncate(why, 140) + "）");
            onReady(std::string());
            return;
        }

        impl_->remember(key, body);
        fsutil::ensureDirectory(paths::imageCacheDirectory());
        fsutil::writeFileAtomic(path, body);
        onReady(body);
    });
}

bool ImageCache::peek(const std::string& url, std::string& bytes) {
    if (url.empty()) return false;
    const std::string key = hashHex(url);
    if (impl_->recall(key, bytes)) return true;
    if (fsutil::readFile(impl_->pathFor(url), bytes) && !bytes.empty()) {
        impl_->remember(key, bytes);
        return true;
    }
    return false;
}

size_t ImageCache::clear() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const size_t before = fsutil::directorySize(paths::imageCacheDirectory());
    impl_->memory.clear();
    for (const auto& name : fsutil::listDirectory(paths::imageCacheDirectory())) {
        fsutil::remove(paths::imageCacheDirectory() + "/" + name);
    }
    return before;
}

size_t ImageCache::size() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return fsutil::directorySize(paths::imageCacheDirectory());
}

void ImageCache::setLimit(size_t bytes) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->limit = bytes;
}

size_t ImageCache::limit() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->limit;
}

}  // namespace animes5
