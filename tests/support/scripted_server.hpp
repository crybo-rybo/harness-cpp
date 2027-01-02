#pragma once

#include <condition_variable>
#include <deque>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace test_support {

struct CapturedRequest {
  std::string method;
  std::string target;
  std::string headers;
  std::string body;
};

struct ScriptedResponse {
  int status{200};
  std::string request_id{};
  std::string body{};
  bool byte_chunked{false};
  // Send this final chunk only after the streaming callback calls release().
  std::string after_release{};
  bool disconnect{false};
};

// One loopback worker serves one libcurl POST per connection, in script order.
class ScriptedServer {
public:
  ScriptedServer();
  [[nodiscard]] const std::string& url() const { return url_; }
  void enqueue(std::string body, std::string request_id = {});
  void enqueue(ScriptedResponse response);
  [[nodiscard]] std::vector<CapturedRequest> requests() const;
  void release();

private:
  void serve(int client, const std::stop_token& stop);

  std::string url_;
  mutable std::mutex mutex_;
  std::deque<ScriptedResponse> responses_;
  std::vector<CapturedRequest> requests_;
  std::condition_variable_any resume_;
  bool released_{false};
  // Last so destruction stops and joins the worker before tearing down its state.
  std::jthread worker_;
};

} // namespace test_support
