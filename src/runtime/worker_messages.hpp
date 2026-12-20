#pragma once

#include "core/turn_events.hpp"

#include <atomic>
#include <cstddef>
#include <harnesscpp/error.hpp>
#include <harnesscpp/turn_id.hpp>
#include <limits>
#include <memory>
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

// The host accepted a typed turn's answer. A rejected one is posted as an
// ordinary ToolResultCommand carrying the error the model is given.
struct AnswerAcceptedCommand {
  TurnId turn_id{};
  std::string call_id{};
};

using WorkerCommand = std::variant<SendTurnCommand, CancelTurnCommand,
                                   ToolResultCommand, AnswerAcceptedCommand>;

} // namespace harnesscpp::detail
