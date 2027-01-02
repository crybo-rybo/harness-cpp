#pragma once

#include <cstddef>
#include <harnesscpp/error.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace harnesscpp::detail {

struct SseEvent {
  std::string name{};
  std::string data{};

  bool operator==(const SseEvent&) const = default;
};

class SseParser {
public:
  explicit SseParser(std::size_t max_event_bytes);

  [[nodiscard]] Status push(std::string_view bytes, std::vector<SseEvent>& events);
  [[nodiscard]] Status finish(std::vector<SseEvent>& events);
  [[nodiscard]] std::size_t buffered_bytes() const noexcept;

private:
  void process_line(std::string_view line, std::vector<SseEvent>& events);
  void dispatch(std::vector<SseEvent>& events);

  std::size_t max_event_bytes_{};
  std::size_t event_bytes_{};
  std::string input_buffer_{};
  std::string event_name_{};
  std::string data_{};
  bool has_data_{false};
  bool after_carriage_return_{false};
};

} // namespace harnesscpp::detail
