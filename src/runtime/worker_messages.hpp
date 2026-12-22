#pragma once

#include "core/turn_events.hpp"

#include <atomic>
#include <cstddef>
#include <harnesscpp/error.hpp>
#include <harnesscpp/turn_id.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace harnesscpp::detail {

struct SendTurnCommand {
  TurnId turn_id{};
  ModelRequest request{};
  std::shared_ptr<std::atomic<bool>> cancelled{};
  std::size_t max_exchange_bytes{std::numeric_limits<std::size_t>::max()};
};

struct CancelTurnCommand {
  TurnId turn_id{};
};

struct ToolResultCommand {
  TurnId turn_id{};
  Result<ToolResultBlock> result{};
};

// The host's verdict on a typed turn's candidate answer: empty when it was accepted,
// otherwise what the model is told.
struct AnswerVerdictCommand {
  TurnId turn_id{};
  std::optional<std::string> rejection{};
};

using WorkerCommand = std::variant<SendTurnCommand, CancelTurnCommand,
                                   ToolResultCommand, AnswerVerdictCommand>;

} // namespace harnesscpp::detail
