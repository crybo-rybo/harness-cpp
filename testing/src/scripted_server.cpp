#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <harnesscpp/config.hpp>
#include <harnesscpp/error.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <stop_token>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace harnesscpp::testing {
namespace {

// How long a blocking step waits before it checks for shutdown or for a client
// that went away.
constexpr auto poll_period = std::chrono::milliseconds{10};

constexpr std::string_view last_chunk = "0\r\n\r\n";

// Linux reports a write to a closed peer through MSG_NOSIGNAL; macOS has no such
// flag and uses the SO_NOSIGPIPE socket option instead (see configure_client).
#ifdef MSG_NOSIGNAL
constexpr int send_flags = MSG_NOSIGNAL;
#else
constexpr int send_flags = 0;
#endif

class Socket final {
public:
  explicit Socket(const int descriptor = -1) noexcept : descriptor_{descriptor} {}
  ~Socket() {
    if (descriptor_ >= 0) {
      ::close(descriptor_);
    }
  }

  Socket(Socket&& other) noexcept : descriptor_{std::exchange(other.descriptor_, -1)} {}
  Socket& operator=(Socket&&) = delete;
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  [[nodiscard]] int get() const noexcept { return descriptor_; }

private:
  int descriptor_;
};

[[nodiscard]] Error listener_error(const std::string_view step) {
  return {
      .category = ErrorCategory::network,
      .message = "scripted server could not " + std::string{step},
  };
}

[[nodiscard]] Result<Socket> open_listener(std::uint16_t& port) {
  Socket listener{::socket(AF_INET, SOCK_STREAM, 0)};
  if (listener.get() < 0) {
    return std::unexpected(listener_error("create a socket"));
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = 0;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  constexpr int backlog = 16;
  if (::bind(listener.get(), reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) != 0 ||
      ::listen(listener.get(), backlog) != 0) {
    return std::unexpected(listener_error("listen on 127.0.0.1"));
  }
  socklen_t size = sizeof(address);
  if (::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &size) !=
      0) {
    return std::unexpected(listener_error("read its port"));
  }
  port = ntohs(address.sin_port);
  return listener;
}

void configure_client(const int client) {
  constexpr int enabled = 1;
  // Each body chunk goes out when it is written, not when Nagle allows it.
  static_cast<void>(
      ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)));
#ifdef SO_NOSIGPIPE
  static_cast<void>(
      ::setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)));
#endif
}

// While a kept connection is idle, also watch the listener. A new client
// takes the slot if the current one has no more data ready. During a request
// or response, only the active connection and stop token matter.
[[nodiscard]] bool wait_ready(const int descriptor, const short events,
                              const std::stop_token& stop, const int listener = -1) {
  pollfd entries[]{
      {.fd = descriptor, .events = events, .revents = 0},
      {.fd = listener, .events = POLLIN, .revents = 0},
  };
  while (!stop.stop_requested()) {
    const auto ready =
        ::poll(entries, listener < 0 ? 1U : 2U, static_cast<int>(poll_period.count()));
    if (ready > 0) {
      return entries[0].revents != 0;
    }
    if (ready < 0 && errno != EINTR) {
      return false;
    }
  }
  return false;
}

// The client sends nothing after its request, so a readable socket means that
// it closed the connection or reset it.
[[nodiscard]] bool peer_closed(const int client) {
  pollfd entry{.fd = client, .events = POLLIN, .revents = 0};
  return ::poll(&entry, 1, 0) != 0;
}

// Never blocks in send, so a client that stops reading cannot keep the server
// from stopping. False if the client left or the server stops first.
[[nodiscard]] bool send_all(const int client, std::string_view bytes,
                            const std::stop_token& stop) {
  while (!bytes.empty()) {
    if (!wait_ready(client, POLLOUT, stop)) {
      return false;
    }
    const auto sent =
        ::send(client, bytes.data(), bytes.size(), send_flags | MSG_DONTWAIT);
    if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (sent <= 0) {
      return false;
    }
    bytes.remove_prefix(static_cast<std::size_t>(sent));
  }
  return true;
}

[[nodiscard]] bool equal_ignoring_case(const std::string_view left,
                                       const std::string_view right) {
  return std::ranges::equal(left, right, [](const char lhs, const char rhs) {
    return std::tolower(static_cast<unsigned char>(lhs)) ==
           std::tolower(static_cast<unsigned char>(rhs));
  });
}

[[nodiscard]] std::string_view trim(std::string_view value) {
  const auto first = value.find_first_not_of(" \t");
  if (first == std::string_view::npos) {
    return {};
  }
  value.remove_prefix(first);
  return value.substr(0, value.find_last_not_of(" \t") + 1);
}

// Parses the request line and the header lines, without the blank line.
[[nodiscard]] CapturedRequest parse_head(std::string_view head) {
  CapturedRequest request;
  auto line_end = head.find("\r\n");
  const auto request_line = head.substr(0, line_end);
  const auto method_end = request_line.find(' ');
  request.method = request_line.substr(0, method_end);
  if (method_end != std::string_view::npos) {
    const auto target = request_line.substr(method_end + 1);
    request.target = target.substr(0, target.find(' '));
  }
  while (line_end != std::string_view::npos) {
    head.remove_prefix(line_end + 2);
    line_end = head.find("\r\n");
    const auto line = head.substr(0, line_end);
    const auto separator = line.find(':');
    if (separator != std::string_view::npos) {
      request.headers.push_back({
          .name = std::string{trim(line.substr(0, separator))},
          .value = std::string{trim(line.substr(separator + 1))},
      });
    }
  }
  return request;
}

[[nodiscard]] std::size_t content_length(const CapturedRequest& request) {
  const auto header = std::ranges::find_if(request.headers, [](const auto& entry) {
    return equal_ignoring_case(entry.name, "content-length");
  });
  std::size_t length = 0;
  if (header != request.headers.end()) {
    const auto& value = header->value;
    static_cast<void>(
        std::from_chars(value.data(), value.data() + value.size(), length));
  }
  return length;
}

// Reads one request: the head up to the blank line, then Content-Length body
// bytes. Empty if the client leaves or the server stops first.
[[nodiscard]] std::optional<CapturedRequest>
receive_request(const int client, const std::stop_token& stop) {
  std::string received;
  std::array<char, 4096> buffer{};
  std::optional<CapturedRequest> request;
  std::size_t body_start = 0;
  std::size_t body_size = 0;
  while (true) {
    if (!request) {
      const auto head_end = received.find("\r\n\r\n");
      if (head_end != std::string::npos) {
        request = parse_head(std::string_view{received}.substr(0, head_end));
        body_start = head_end + 4;
        body_size = content_length(*request);
      }
    }
    if (request && received.size() >= body_start + body_size) {
      request->body = received.substr(body_start, body_size);
      return request;
    }
    if (!wait_ready(client, POLLIN, stop)) {
      return std::nullopt;
    }
    const auto count = ::recv(client, buffer.data(), buffer.size(), 0);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return std::nullopt;
    }
    received.append(buffer.data(), static_cast<std::size_t>(count));
  }
}

[[nodiscard]] std::string response_head(const ScriptedResponse& response) {
  auto head = std::format("HTTP/1.1 {} Scripted\r\n", response.status);
  const auto typed = std::ranges::any_of(response.headers, [](const auto& header) {
    return equal_ignoring_case(header.name, "content-type");
  });
  if (!typed) {
    head += response.status >= 200 && response.status < 300
                ? "Content-Type: text/event-stream\r\n"
                : "Content-Type: application/json\r\n";
  }
  for (const auto& header : response.headers) {
    head += std::format("{}: {}\r\n", header.name, header.value);
  }
  head += "Transfer-Encoding: chunked\r\n";
  if (!response.keep_alive) {
    head += "Connection: close\r\n";
  }
  head += "\r\n";
  return head;
}

// One HTTP chunk. An empty chunk would read as the last chunk, so it sends
// nothing.
[[nodiscard]] std::string chunk_frame(const std::string_view chunk) {
  if (chunk.empty()) {
    return {};
  }
  return std::format("{:x}\r\n{}\r\n", chunk.size(), chunk);
}

// The body has the error shape of both dialects, so the provider_detail of the
// failure names the cause.
[[nodiscard]] ScriptedResponse unscripted_response() {
  return {
      .status = 404,
      .body_chunks = {R"({"type":"error","error":{"type":"unscripted_request",)"
                      R"("message":"the scripted server has no response left"}})"},
  };
}

} // namespace

// The server thread and the test threads share the script, the received
// requests, the release count, and the accepted connection count, so one lock
// covers them. The sockets belong to the server thread alone.
struct ScriptedServer::Impl final {
  Impl(Socket listener_socket, const std::uint16_t listen_port)
      : listener{std::move(listener_socket)}, port{listen_port},
        thread{[this](const std::stop_token& stop) { serve(stop); }} {}

  void serve(const std::stop_token& stop) {
    while (wait_ready(listener.get(), POLLIN, stop)) {
      const Socket client{::accept(listener.get(), nullptr, nullptr)};
      if (client.get() >= 0) {
        {
          const std::scoped_lock lock{mutex};
          ++accepted_connections;
        }
        configure_client(client.get());
        serve_connection(client.get(), stop);
      }
    }
  }

  void serve_connection(const int client, const std::stop_token& stop) {
    while (!stop.stop_requested()) {
      auto request = receive_request(client, stop);
      if (!request) {
        return;
      }
      const auto response = claim(std::move(*request));
      if (response.hold && !await_release(client, stop)) {
        return;
      }
      if (!send_response(client, response, stop) || !response.keep_alive ||
          !wait_ready(client, POLLIN, stop, listener.get())) {
        return;
      }
    }
  }

  // Each return before the last chunk closes the connection with the body
  // unfinished, which is what close_after_chunks asks for.
  [[nodiscard]] bool send_response(const int client, const ScriptedResponse& response,
                                   const std::stop_token& stop) {
    if (response.raw_response) {
      return send_all(client, *response.raw_response, stop);
    }
    if (!send_all(client, response_head(response), stop)) {
      return false;
    }
    const auto& chunks = response.body_chunks;
    for (std::size_t index = 0; index <= chunks.size(); ++index) {
      if (response.pause_after_chunks == index && !await_release(client, stop)) {
        return false;
      }
      if (response.close_after_chunks == index) {
        return false;
      }
      const auto frame =
          index < chunks.size() ? chunk_frame(chunks[index]) : std::string{last_chunk};
      if (!send_all(client, frame, stop)) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] ScriptedResponse claim(CapturedRequest request) {
    auto response = unscripted_response();
    {
      const std::scoped_lock lock{mutex};
      requests.push_back(std::move(request));
      if (!responses.empty()) {
        response = std::move(responses.front());
        responses.pop_front();
      }
    }
    changed.notify_all();
    return response;
  }

  // Takes one release. False if the client left or the server stops first; the
  // release then stays for the next hold or pause.
  [[nodiscard]] bool await_release(const int client, const std::stop_token& stop) {
    std::unique_lock lock{mutex};
    while (releases == 0) {
      if (stop.stop_requested() || peer_closed(client)) {
        return false;
      }
      static_cast<void>(
          changed.wait_for(lock, poll_period, [this] { return releases > 0; }));
    }
    --releases;
    return true;
  }

  mutable std::mutex mutex{};
  std::condition_variable changed{};
  std::deque<ScriptedResponse> responses{};
  std::vector<CapturedRequest> requests{};
  std::size_t releases{};
  std::size_t accepted_connections{};
  Socket listener;
  std::uint16_t port;
  // Last, so it starts after every other member exists and is stopped and
  // joined before any of them is destroyed.
  std::jthread thread;
};

Result<ScriptedServer> ScriptedServer::create() {
  std::uint16_t port = 0;
  auto listener = open_listener(port);
  if (!listener) {
    return std::unexpected(std::move(listener.error()));
  }
  return ScriptedServer{std::make_unique<Impl>(std::move(*listener), port)};
}

ScriptedServer::ScriptedServer(std::unique_ptr<Impl> impl) noexcept
    : impl_{std::move(impl)} {}

ScriptedServer::~ScriptedServer() = default;

ScriptedServer::ScriptedServer(ScriptedServer&&) noexcept = default;

ScriptedServer& ScriptedServer::operator=(ScriptedServer&&) noexcept = default;

std::string ScriptedServer::url() const {
  return std::format("http://127.0.0.1:{}", impl_->port);
}

void ScriptedServer::enqueue(ScriptedResponse response) {
  const std::scoped_lock lock{impl_->mutex};
  impl_->responses.push_back(std::move(response));
}

std::vector<CapturedRequest> ScriptedServer::requests() const {
  const std::scoped_lock lock{impl_->mutex};
  return impl_->requests;
}

std::size_t ScriptedServer::remaining() const {
  const std::scoped_lock lock{impl_->mutex};
  return impl_->responses.size();
}

bool ScriptedServer::wait_for_request(const std::size_t count,
                                      const std::chrono::milliseconds timeout) {
  std::unique_lock lock{impl_->mutex};
  return impl_->changed.wait_for(
      lock, timeout, [this, count] { return impl_->requests.size() >= count; });
}

void ScriptedServer::release() {
  {
    const std::scoped_lock lock{impl_->mutex};
    ++impl_->releases;
  }
  impl_->changed.notify_all();
}

std::size_t ScriptedServer::accepted_connections() const {
  const std::scoped_lock lock{impl_->mutex};
  return impl_->accepted_connections;
}

} // namespace harnesscpp::testing
