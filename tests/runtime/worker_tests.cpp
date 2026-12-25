#include "core/provider.hpp"
#include "kernel/transport/curl_transport.hpp"
#include "runtime/queue.hpp"
#include "runtime/worker.hpp"

#include <catch2/catch_test_macros.hpp>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace harnesscpp::detail;

namespace {

constexpr std::string_view throwing_prompt = "throw";

// Fails every request before it reaches the network: one kind by throwing, as a bug or
// a lack of memory would, and any other with an ordinary error.
class FailingAdapter final : public ProviderAdapter {
public:
  [[nodiscard]] harnesscpp::Result<AnswerFormat> answer_format(const schemacpp::Json&,
                                                               bool) const override {
    return std::unexpected(harnesscpp::Error{});
  }

  [[nodiscard]] harnesscpp::Result<TransportRequest>
  make_request(const harnesscpp::Config&, const ModelRequest& request) const override {
    if (request.system_prompt == throwing_prompt) {
      throw std::runtime_error{"adapter"};
    }
    return std::unexpected(
        harnesscpp::Error{.category = harnesscpp::ErrorCategory::protocol});
  }

  [[nodiscard]] harnesscpp::Status
  parse_stream_event(std::string_view, std::string_view, ProviderDecodeState&,
                     std::vector<ProviderEvent>&) const override {
    return {};
  }
};

} // namespace

TEST_CASE("an exception while the worker handles a turn ends that turn only") {
  const auto transport = std::make_shared<CurlTransport>();
  REQUIRE(transport->status());
  const auto commands = std::make_shared<CommandQueue>(transport);
  const auto events = std::make_shared<EventQueue>();
  constexpr harnesscpp::TurnId throwing{1};
  constexpr harnesscpp::TurnId ordinary{2};
  commands->push(SendTurnCommand{
      .turn_id = throwing, .request = {.system_prompt = std::string{throwing_prompt}}});
  commands->push(SendTurnCommand{.turn_id = ordinary});

  WorkerActor actor{{}, std::make_shared<FailingAdapter>(), transport, commands, events,
                    0};
  const std::jthread worker{
      [&actor](const std::stop_token& stopped) { actor.run(stopped); }};

  std::vector<harnesscpp::Error> errors;
  while (errors.size() < 2) {
    events->wait_for_data();
    auto event = events->try_pop();
    REQUIRE(event);
    REQUIRE(std::holds_alternative<ErrorEvent>(*event));
    errors.push_back(std::move(std::get<ErrorEvent>(*event).error));
  }
  CHECK(errors[0].turn_id == throwing);
  CHECK(errors[0].category == harnesscpp::ErrorCategory::invalid_state);
  CHECK(errors[1].turn_id == ordinary);
  CHECK(errors[1].category == harnesscpp::ErrorCategory::protocol);
}
