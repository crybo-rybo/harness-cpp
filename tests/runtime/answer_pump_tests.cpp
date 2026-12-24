#include "runtime_test_support.hpp"

#include <catch2/generators/catch_generators.hpp>
#include <cstddef>
#include <expected>
#include <harnesscpp/response_format.hpp>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>

using namespace harnesscpp::test_support;

// The host side of a typed turn: the route validates a candidate answer on the
// update() thread and posts its verdict.
namespace {

// The rejection in the next command the pump posted, which has to be a verdict. An
// accepted answer has none.
[[nodiscard]] std::optional<std::string> pop_rejection(PumpFixture& fixture) {
  auto command = fixture.commands->try_pop();
  REQUIRE(command);
  auto* const verdict =
      std::get_if<harnesscpp::detail::AnswerVerdictCommand>(&*command);
  REQUIRE(verdict);
  return std::move(verdict->rejection);
}

[[nodiscard]] harnesscpp::AnswerValidator rejecting(std::string model_message) {
  return [model_message =
              std::move(model_message)](const schemacpp::Json&) -> harnesscpp::Status {
    return std::unexpected(harnesscpp::Error{
        .category = harnesscpp::ErrorCategory::invalid_argument,
        .message = "host-only diagnostic",
        .model_message = model_message,
    });
  };
}

} // namespace

TEST_CASE("the answer validator runs on the update thread and accepts the answer") {
  PumpFixture fixture;
  std::thread::id validator_thread{};
  std::string validated;
  const auto route = fixture.add(
      401,
      {.validate_answer = [&](const schemacpp::Json& answer) -> harnesscpp::Status {
        validator_thread = std::this_thread::get_id();
        validated = answer.text;
        return {};
      }});

  CHECK(fixture.push_and_update(answer_event(route->id())).callbacks_delivered == 1);

  CHECK(validator_thread == std::this_thread::get_id());
  CHECK(validated == R"({"supported":true})");
  CHECK_FALSE(pop_rejection(fixture));
  CHECK_FALSE(fixture.commands->try_pop());
}

TEST_CASE("an empty validator accepts any answer") {
  PumpFixture fixture;
  const auto route = fixture.add(402);
  static_cast<void>(fixture.push_and_update(answer_event(route->id())));

  CHECK_FALSE(pop_rejection(fixture));
}

TEST_CASE("only the validator's model_message is the reason the model is given") {
  struct Answer {
    schemacpp::JsonArray records;
  };
  PumpFixture fixture;
  auto answer = std::string{R"({"supported":true})"};
  harnesscpp::AnswerValidator validator;
  std::string expected{"the answer failed validation"};

  SECTION("its text") {
    validator = rejecting("$.supported is a required member");
    expected = "$.supported is a required member";
  }
  SECTION("a decoder's text, without the value at fault") {
    validator = harnesscpp::response_format<Answer>().validate;
    answer = R"({"records":{"private":1}})";
    expected = "$.records must be an array";
  }
  SECTION("no text") { validator = rejecting(""); }
  SECTION("text that is not UTF-8") { validator = rejecting("caf\xFF"); }
  SECTION("an exception") {
    validator = [](const schemacpp::Json&) -> harnesscpp::Status {
      throw std::runtime_error{"secret detail"};
    };
  }

  const auto route = fixture.add(403, {.validate_answer = std::move(validator)});
  static_cast<void>(
      fixture.push_and_update(answer_event(route->id(), std::move(answer))));

  CHECK(pop_rejection(fixture) == expected);
}

TEST_CASE("an oversized answer validator message is capped on a UTF-8 boundary") {
  PumpFixture fixture;
  // "aaa" (3 bytes) + "é" (2 bytes, 0xC3 0xA9) + "bbb": capping at 4 bytes cuts
  // before the multi-byte sequence so the message stays valid UTF-8.
  const auto route = fixture.add(404, {.max_tool_result_bytes = 4,
                                       .validate_answer = rejecting("aaa\xC3\xA9"
                                                                    "bbb")});
  static_cast<void>(fixture.push_and_update(answer_event(route->id())));

  const auto rejection = pop_rejection(fixture);
  REQUIRE(rejection);
  CHECK(*rejection == "aaa");
  CHECK(schemacpp::is_valid_utf8(*rejection));
}

// Whether the cancel comes from the validator or before it, no verdict follows the
// cancel command.
TEST_CASE("a cancelled turn posts no verdict on its answer") {
  const bool from_validator = GENERATE(false, true);
  PumpFixture fixture;
  std::shared_ptr<harnesscpp::detail::TurnRoute> route;
  std::size_t validations = 0;
  route = fixture.add(
      407, {.validate_answer = [&](const schemacpp::Json&) -> harnesscpp::Status {
        ++validations;
        static_cast<void>(route->cancel());
        return {};
      }});
  if (!from_validator) {
    REQUIRE(route->cancel());
  }
  static_cast<void>(fixture.push_and_update(answer_event(route->id())));

  CHECK(validations == (from_validator ? 1 : 0));
  auto command = fixture.commands->try_pop();
  REQUIRE(command);
  CHECK(std::holds_alternative<harnesscpp::detail::CancelTurnCommand>(*command));
  CHECK_FALSE(fixture.commands->try_pop());
}

// Disconnecting stops delivery, not the turn.
TEST_CASE("a disconnected turn still validates its answer and posts the verdict") {
  const bool from_validator = GENERATE(false, true);
  PumpFixture fixture;
  std::shared_ptr<harnesscpp::detail::TurnRoute> route;
  std::size_t validations = 0;
  route = fixture.add(
      409, {.validate_answer = [&](const schemacpp::Json&) -> harnesscpp::Status {
        ++validations;
        static_cast<void>(route->disconnect());
        return {};
      }});
  if (!from_validator) {
    REQUIRE(route->disconnect());
  }
  static_cast<void>(fixture.push_and_update(answer_event(route->id())));

  CHECK(validations == 1);
  CHECK_FALSE(pop_rejection(fixture));
}

TEST_CASE("a typed completion carries its answer in structured and no text") {
  PumpFixture fixture;
  std::optional<harnesscpp::Result<harnesscpp::Completion>> finished;
  const auto route = fixture.add(
      411, {.callbacks = {
                .on_finished =
                    [&finished](harnesscpp::Result<harnesscpp::Completion> result) {
                      finished = std::move(result);
                    }}});
  auto completion = completion_event(route->id(), {.text = R"({"supported":true})"});
  completion.structured = schemacpp::Json{.text = R"({"supported":true})"};
  completion.answer_attempt_count = 2;
  static_cast<void>(fixture.push_and_update(std::move(completion), 4096));

  REQUIRE(finished);
  REQUIRE(*finished);
  const auto& delivered = **finished;
  REQUIRE(delivered.structured);
  CHECK(delivered.structured->text == R"({"supported":true})");
  CHECK(delivered.text.empty());
  CHECK(delivered.answer_attempt_count == 2);
}
