#include "local_http_server.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <memory>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace animes5 {
namespace {

struct SharedPayload {
    std::string data;
    std::string path;
};

std::string lowerCopy(std::string value)
{
    for (char& c : value) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

std::string trim(const std::string& value)
{
    size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    size_t end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

bool sendAll(int fd, const char* data, size_t size)
{
    size_t sent = 0;
    while (sent < size) {
        ssize_t n = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

void handleConnection(int client, const std::shared_ptr<SharedPayload>& payload)
{
    timeval timeout{5, 0};
    ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    std::string request;
    char buffer[4096];
    while (request.find("\r\n\r\n") == std::string::npos && request.size() < 32768) {
        ssize_t n = ::recv(client, buffer, sizeof(buffer), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        request.append(buffer, static_cast<size_t>(n));
    }
    if (request.empty()) {
        ::close(client);
        return;
    }

    size_t lineEnd = request.find("\r\n");
    std::string requestLine = lineEnd == std::string::npos ? request : request.substr(0, lineEnd);
    // "METHOD TARGET VERSION"
    std::string method;
    std::string target;
    {
        size_t first = requestLine.find(' ');
        if (first != std::string::npos) {
            method = requestLine.substr(0, first);
            size_t second = requestLine.find(' ', first + 1);
            target = second == std::string::npos ? requestLine.substr(first + 1)
                                                 : requestLine.substr(first + 1, second - first - 1);
        }
    }

    size_t query = target.find('?');
    if (query != std::string::npos) target.resize(query);
    bool headOnly = (method == "HEAD");

    if (method != "GET" && !headOnly) {
        const std::string response = "HTTP/1.1 405 Method Not Allowed\r\n"
                                     "Content-Length: 0\r\nConnection: close\r\n\r\n";
        sendAll(client, response.data(), response.size());
        ::close(client);
        return;
    }
    if (target != payload->path) {
        const std::string body = "not found";
        const std::string response = "HTTP/1.1 404 Not Found\r\n"
                                     "Content-Type: text/plain\r\nContent-Length: " +
                                     std::to_string(body.size()) +
                                     "\r\nConnection: close\r\n\r\n" + body;
        sendAll(client, response.data(), response.size());
        ::close(client);
        return;
    }

    const uint64_t total = payload->data.size();
    uint64_t begin = 0;
    uint64_t end = total > 0 ? total - 1 : 0;
    bool rangeRequest = false;
    bool unsatisfiable = false;

    // Find a Range header.
    size_t pos = lineEnd == std::string::npos ? std::string::npos : lineEnd + 2;
    while (pos != std::string::npos && pos < request.size()) {
        size_t next = request.find("\r\n", pos);
        if (next == std::string::npos || next == pos) break;
        std::string line = request.substr(pos, next - pos);
        size_t colon = line.find(':');
        if (colon != std::string::npos &&
            lowerCopy(trim(line.substr(0, colon))) == "range") {
            std::string value = trim(line.substr(colon + 1));
            if (value.rfind("bytes=", 0) == 0) {
                value = value.substr(6);
                size_t comma = value.find(',');
                if (comma != std::string::npos) value.resize(comma);
                size_t dash = value.find('-');
                if (dash != std::string::npos) {
                    std::string first = trim(value.substr(0, dash));
                    std::string second = value.substr(dash + 1);
                    rangeRequest = true;
                    try {
                        if (first.empty()) {
                            // suffix-byte-range-spec
                            uint64_t suffix = second.empty() ? 0 : std::stoull(second);
                            if (suffix == 0 || total == 0) {
                                unsatisfiable = true;
                            } else {
                                begin = suffix >= total ? 0 : total - suffix;
                                end = total - 1;
                            }
                        } else {
                            begin = std::stoull(first);
                            if (!second.empty()) end = std::stoull(second);
                            if (begin >= total) {
                                unsatisfiable = true;
                            } else if (end >= total) {
                                end = total - 1;
                            }
                            if (end < begin) unsatisfiable = true;
                        }
                    } catch (...) {
                        rangeRequest = false;
                    }
                }
            }
            break;
        }
        if (next == std::string::npos) break;
        pos = next + 2;
    }

    if (unsatisfiable) {
        const std::string response =
            "HTTP/1.1 416 Range Not Satisfiable\r\n"
            "Content-Range: bytes */" + std::to_string(total) +
            "\r\nContent-Length: 0\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n";
        sendAll(client, response.data(), response.size());
        ::close(client);
        return;
    }

    uint64_t length = total == 0 ? 0 : end - begin + 1;
    std::string header;
    if (rangeRequest) {
        header = "HTTP/1.1 206 Partial Content\r\n";
    } else {
        header = "HTTP/1.1 200 OK\r\n";
    }
    header += "Content-Type: video/mp4\r\n";
    header += "Accept-Ranges: bytes\r\n";
    if (rangeRequest) {
        header += "Content-Range: bytes " + std::to_string(begin) + "-" +
                  std::to_string(end) + "/" + std::to_string(total) + "\r\n";
    }
    header += "Content-Length: " + std::to_string(length) + "\r\n";
    header += "Connection: close\r\n\r\n";

    bool ok = sendAll(client, header.data(), header.size());
    if (ok && !headOnly && length > 0) {
        ok = sendAll(client, payload->data.data() + begin, static_cast<size_t>(length));
    }
    if (ok) ::shutdown(client, SHUT_WR);
    ::close(client);
}

}  // namespace

LocalHttpServer::~LocalHttpServer()
{
    stop();
}

bool LocalHttpServer::start(std::string data, const std::string& path)
{
    stop();

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }
    if (::listen(fd, 16) != 0) {
        ::close(fd);
        return false;
    }

    socklen_t addrLen = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &addrLen) != 0) {
        ::close(fd);
        return false;
    }

    data_ = std::move(data);
    path_ = path.empty() || path[0] != '/' ? "/" + path : path;
    listenFd_ = fd;
    port_ = ntohs(addr.sin_port);
    running_.store(true);
    thread_ = std::thread(&LocalHttpServer::serve, this);
    return true;
}

void LocalHttpServer::stop()
{
    running_.store(false);
    if (listenFd_ >= 0) {
        ::shutdown(listenFd_, SHUT_RDWR);
        ::close(listenFd_);
        listenFd_ = -1;
    }
    if (thread_.joinable()) {
        if (thread_.get_id() != std::this_thread::get_id()) {
            thread_.join();
        } else {
            thread_.detach();
        }
    }
    port_ = 0;
}

void LocalHttpServer::serve()
{
    const int listenFd = listenFd_;
    auto payload = std::make_shared<SharedPayload>();
    payload->data = data_;
    payload->path = path_;

    while (running_.load()) {
        sockaddr_in peer{};
        socklen_t peerLen = sizeof(peer);
        int client = ::accept(listenFd, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (client < 0) {
            if (errno == EINTR) continue;
            // The listening socket was closed by stop().
            break;
        }
        std::thread([client, payload]() { handleConnection(client, payload); }).detach();
    }
}

}  // namespace animes5
