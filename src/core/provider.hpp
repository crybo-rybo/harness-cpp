#pragma once

#include "core/model.hpp"
#include "kernel/transport/transport.hpp"

#include <cstddef>
#include <cstdint>
#include <harnesscpp/error.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace harnesscpp::detail {

struct ProviderTextDelta {
  std::string text{};
};

struct ProviderCompleted {
  ModelResponse response{};
};

// Unknown optional events are ignored without producing an event.
using ProviderEvent = std::variant<ProviderTextDelta, ProviderCompleted>;

// harness-cpp skips thinking blocks: each holds its index, but the response never
// holds the block.
enum class AnthropicSkippedBlock : std::uint8_t { none, thinking, redacted_thinking };

struct AnthropicProviderDecodeState {
  std::optional<std::size_t> active_content_index{};
  std::size_t skipped_blocks{};
  AnthropicSkippedBlock active_skipped{AnthropicSkippedBlock::none};
  bool message_started{false};
  bool finish_observed{false};
};

// An empty id or name is rejected on arrival, so empty means not yet seen.
struct OpenAiToolDecodeState {
  std::size_t index{};
  std::string id{};
  std::string name{};
  std::string arguments{};
  bool typed{false};
};

struct OpenAiProviderDecodeState {
  std::string chunk_id{};
  // Sorted by index and stores only observed calls, so an untrusted sparse
  // index cannot size the allocation.
  std::vector<OpenAiToolDecodeState> tool_calls{};
  bool finish_observed{false};
};

using ProviderDialectDecodeState =
    std::variant<std::monostate, AnthropicProviderDecodeState,
                 OpenAiProviderDecodeState>;

struct ProviderDecodeState {
  ModelResponse response{};
  std::size_t max_tool_arguments_bytes{std::numeric_limits<std::size_t>::max()};
  bool semantic_output_consumed{false};
  bool completed{false};
  ProviderDialectDecodeState dialect{};
};

// Adapters hold no state, so the host thread and the worker share one.
class ProviderAdapter {
public:
  virtual ~ProviderAdapter() = default;

  // How this dialect sends the host's answer schema, a JSON object without whitespace,
  // or why it cannot. A `strict` one follows the dialect's rules already, so it goes
  // out as it is. The caller adds the format's name and description.
  [[nodiscard]] virtual Result<AnswerFormat>
  answer_format(const schemacpp::Json& schema, bool strict) const = 0;

  [[nodiscard]] virtual Result<TransportRequest>
  make_request(const Config& config, const ModelRequest& request) const = 0;

  // Appends this event's decoded events to `out`. The sink is the caller's,
  // so the streaming path keeps one vector for the whole response instead of
  // allocating a fresh one per event; a failed call's partial appends are
  // discarded with the attempt.
  [[nodiscard]] virtual Status
  parse_stream_event(std::string_view event_name, std::string_view data,
                     ProviderDecodeState& state,
                     std::vector<ProviderEvent>& out) const = 0;
};

[[nodiscard]] std::unique_ptr<ProviderAdapter>
make_provider_adapter(ProviderDialect dialect);

} // namespace harnesscpp::detail
