// AnimeS5 - image cache.
//
// Downloads covers on the thread pool, keeps them on disk under the data
// directory and hands the bytes to the UI, so a grid of covers never blocks
// the frame loop.
#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace animes5 {

class ImageCache {
public:
    static ImageCache& instance();

    /// Returns the bytes for `url`, from memory, from disk, or by downloading.
    /// `onReady` runs on the UI thread with the bytes; it is not called when
    /// the image could not be loaded. An empty `bytes` means "failed".
    void load(const std::string& url, std::function<void(const std::string& bytes)> onReady);

    /// The same, but never downloads: only memory and disk are consulted.
    bool peek(const std::string& url, std::string& bytes);

    /// Deletes every cached file. Returns the number of bytes freed.
    size_t clear();

    /// Current cache size in bytes.
    size_t size() const;

    /// The cache is trimmed to this many bytes, oldest files first.
    void setLimit(size_t bytes);
    size_t limit() const;

private:
    ImageCache();
    ~ImageCache();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace animes5
