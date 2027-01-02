#include "scripted_server.hpp"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <format>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <sstream>
#include <string_view>
#include <strings.h>
#include <sys/socket.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace test_support {
namespace {

struct Socket {
  int fd;
  explicit Socket(int descriptor) : fd{descriptor} {}
  Socket(Socket&& other) noexcept : fd{std::exchange(other.fd, -1)} {}
  ~Socket() {
    if (fd >= 0) {
      ::close(fd);
    }
  }
};

// Keep accept, recv and send interruptible even if the client stops responding.
bool ready(int fd, short events, const std::stop_token& stop) {
  pollfd entry{.fd = fd, .events = events, .revents = 0};
  while (!stop.stop_requested()) {
    const int result = ::poll(&entry, 1, 10);
    if (result > 0) {
      return (entry.revents & events) != 0;
    }
    if (result < 0 && errno != EINTR) {
      break;
    }
  }
  return false;
}

bool send_all(int client, std::string_view bytes, const std::stop_token& stop) {
#ifdef MSG_NOSIGNAL
  constexpr int flags = MSG_DONTWAIT | MSG_NOSIGNAL;
#else
  constexpr int flags = MSG_DONTWAIT; // SO_NOSIGPIPE is set on the socket.
#endif
  while (!bytes.empty() && ready(client, POLLOUT, stop)) {
    const auto sent = ::send(client, bytes.data(), bytes.size(), flags);
    if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (sent <= 0) {
      return false;
    }
    bytes.remove_prefix(static_cast<std::size_t>(sent));
  }
  return bytes.empty();
}

// libcurl sends a Content-Length with each fixed-size JSON request.
std::optional<CapturedRequest> receive_request(int client,
                                               const std::stop_token& stop) {
  CapturedRequest request;
  std::string received;
  std::array<char, 4096> buffer;
  std::size_t length = 0;
  while (ready(client, POLLIN, stop)) {
    const auto count = ::recv(client, buffer.data(), buffer.size(), MSG_DONTWAIT);
    if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (count <= 0) {
      break;
    }
    received.append(buffer.data(), static_cast<std::size_t>(count));
    if (request.headers.empty()) {
      const auto end = received.find("\r\n\r\n");
      if (end == std::string::npos) {
        continue;
      }
      request.headers = received.substr(0, end + 2);
      received.erase(0, end + 4);
      std::istringstream head{request.headers};
      head >> request.method >> request.target;
      constexpr std::string_view prefix = "Content-Length:";
      for (std::string line; std::getline(head, line);) {
        if (::strncasecmp(line.c_str(), prefix.data(), prefix.size()) == 0) {
          std::istringstream{line.substr(prefix.size())} >> length;
        }
      }
    }
    if (received.size() >= length) {
      request.body = std::move(received);
      return request;
    }
  }
  return std::nullopt;
}

} // namespace

ScriptedServer::ScriptedServer() {
  Socket listener{::socket(AF_INET, SOCK_STREAM, 0)};
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  auto* addr = reinterpret_cast<sockaddr*>(&address);
  socklen_t size = sizeof(address);
  if (listener.fd < 0 || ::fcntl(listener.fd, F_SETFL, O_NONBLOCK) < 0 ||
      ::bind(listener.fd, addr, size) != 0 || ::listen(listener.fd, 1) != 0 ||
      ::getsockname(listener.fd, addr, &size) != 0) {
    throw std::system_error(errno, std::generic_category(), "listen on loopback");
  }
  url_ = std::format("http://127.0.0.1:{}", ntohs(address.sin_port));
  worker_ = std::jthread{[this, listener = std::move(listener)](std::stop_token stop) {
    while (ready(listener.fd, POLLIN, stop)) {
      Socket client{::accept(listener.fd, nullptr, nullptr)};
      if (client.fd >= 0) {
        serve(client.fd, stop);
      }
    }
  }};
}

void ScriptedServer::enqueue(std::string body, std::string request_id) {
  enqueue({.request_id = std::move(request_id), .body = std::move(body)});
}

void ScriptedServer::enqueue(ScriptedResponse response) {
  const std::scoped_lock lock{mutex_};
  responses_.push_back(std::move(response));
}

std::vector<CapturedRequest> ScriptedServer::requests() const {
  const std::scoped_lock lock{mutex_};
  return requests_;
}

void ScriptedServer::release() {
  const std::scoped_lock lock{mutex_};
  released_ = true;
  resume_.notify_one();
}

void ScriptedServer::serve(int client, const std::stop_token& stop) {
#ifdef SO_NOSIGPIPE
  constexpr int enabled = 1;
  ::setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
  auto request = receive_request(client, stop);
  if (!request) {
    return;
  }
  ScriptedResponse response;
  {
    const std::scoped_lock lock{mutex_};
    requests_.push_back(std::move(*request));
    if (responses_.empty()) {
      response.status = 404;
    } else {
      response = std::move(responses_.front());
      responses_.pop_front();
    }
  }

  auto head =
      std::format("HTTP/1.1 {} Scripted\r\nContent-Type: {}\r\n", response.status,
                  response.status == 200 ? "text/event-stream" : "application/json");
  if (!response.request_id.empty()) {
    head += "request-id: " + response.request_id + "\r\n";
  }
  head += "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
  if (!send_all(client, head, stop)) {
    return;
  }
  const auto send_chunk = [&](std::string_view chunk) {
    return send_all(client, std::format("{:x}\r\n{}\r\n", chunk.size(), chunk), stop);
  };
  if (response.byte_chunked) {
    for (const char& byte : response.body) {
      if (!send_chunk({&byte, 1})) {
        return;
      }
    }
  } else if (!response.body.empty() && !send_chunk(response.body)) {
    return;
  }
  if (!response.after_release.empty()) {
    std::unique_lock lock{mutex_};
    if (!resume_.wait_for(lock, stop, std::chrono::seconds{5},
                          [this] { return released_; })) {
      return;
    }
    released_ = false;
    lock.unlock();
    if (!send_chunk(response.after_release)) {
      return;
    }
  }
  if (!response.disconnect) {
    send_all(client, "0\r\n\r\n", stop);
  }
}

} // namespace test_support
