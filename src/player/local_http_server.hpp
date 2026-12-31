// AnimeS5 - a tiny loopback HTTP server for built-in media.
//
// The console's mpv plays network streams reliably, while handing it a local
// file from the title sandbox proved fragile (and crashed). Serving the small
// playback-test clip over http://127.0.0.1 lets the test take the exact same
// streaming path as a normal episode.
#pragma once

#include <atomic>
#include <cstddef>
#include <string>
#include <thread>

namespace animes5 {

class LocalHttpServer {
public:
    LocalHttpServer() = default;
    ~LocalHttpServer();

    LocalHttpServer(const LocalHttpServer&) = delete;
    LocalHttpServer& operator=(const LocalHttpServer&) = delete;

    /// Starts serving `data` at `path` on 127.0.0.1 with an ephemeral port.
    bool start(std::string data, const std::string& path);
    void stop();

    /// The full URL, empty while not running.
    std::string url() const
    {
        if (port_ <= 0) return "";
        return "http://127.0.0.1:" + std::to_string(port_) + path_;
    }

private:
    void serve();
    void handleClient(int client);

    int listenFd_ = -1;
    int port_ = 0;
    std::string data_;
    std::string path_;
    std::atomic<bool> running_{false};
    std::thread thread_;
};

}  // namespace animes5
