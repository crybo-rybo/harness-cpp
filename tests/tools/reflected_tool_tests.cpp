#include "runtime/tool_dispatch.hpp"
#include "runtime/tool_registry_impl.hpp"
#include "support/harness_test_support.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <harnesscpp/config.hpp>
#include <harnesscpp/harness.hpp>
#include <harnesscpp/response_format.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <schemacpp/codec.hpp>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// What harness-cpp does with a reflected tool or a typed answer: how a schemacpp
// handler lowers into the registry, how its results and failures reach the model
// and the host, and which category harness-cpp gives its errors. The codec itself, its
// schemas, and its decode rules are tested in schemacpp's repository.
namespace {

struct PresenceArguments {
  [[= schemacpp::description{"C++ default"}]] std::string defaulted{"fallback"};
  std::optional<std::int16_t> nullable;
  std::optional<std::int16_t> optional_nullable = std::nullopt;
  [[= schemacpp::description{"Annotation text"}]] std::string required;
};

struct NestedResult {
  std::string label{};
};

struct Batch {
  schemacpp::JsonObject metadata;
  schemacpp::JsonArray records;
  schemacpp::Json extra;
};

struct RatioResult {
  double ratio{};
};

[[nodiscard]] schemacpp::Status check_even_score(const std::int32_t& score) {
  if (score % 2 == 0) {
    return {};
  }
  return schemacpp::fail("must be even");
}

struct CoercedAnswer {
  [[
    = schemacpp::range{.min = 1, .max = 5}, = schemacpp::check<&check_even_score>
  ]] std::int32_t score{};
  bool ok{};
  std::vector<std::int32_t> tags{};
};

[[nodiscard]] schemacpp::Status small_attachment(const std::vector<std::byte>& data) {
  if (data.size() > 3) {
    return schemacpp::fail("must fit in three bytes", "private storage limit");
  }
  return {};
}

struct Attachment {
  [[= schemacpp::check<&small_attachment>]] std::vector<std::byte> data;
};

struct DirectHandler {
  NestedResult operator()(PresenceArguments) const { return {}; }
};

// A const-qualified value is supported, so a Result of one is too, just as a
// handler returning a const value directly is.
struct ConstExpectedHandler {
  schemacpp::Result<const std::int32_t> operator()(PresenceArguments) const {
    return 7;
  }
};

// A reflected handler in the registry's shape, as ToolRegistry::add<Args>() builds
// it.
template <typename Args, typename Handler>
[[nodiscard]] harnesscpp::detail::DispatchedToolHandler
make_tool_handler(Handler&& handler) {
  return harnesscpp::detail::adapt_handler(
      schemacpp::bind_handler<Args, harnesscpp::ToolCallContext>(
          std::forward<Handler>(handler)));
}

// A dispatchable snapshot holding one reflected handler under the given name.
[[nodiscard]] harnesscpp::detail::ToolSnapshot
snapshot_of(std::string name, harnesscpp::detail::DispatchedToolHandler handler) {
  return {std::make_shared<const harnesscpp::detail::RegisteredTool>(
      harnesscpp::detail::RegisteredTool{
          .definition =
              {
                  .name = std::move(name),
                  .description = "Reflected test tool",
                  .input_schema = {.text = "{}"},
              },
          .handler = std::move(handler),
      })};
}

} // namespace

TEST_CASE("a reflected tool's decode failure keeps schemacpp's texts and issues") {
  auto handler = make_tool_handler<PresenceArguments>([](PresenceArguments) {});
  auto missing = handler({}, schemacpp::Json{.text = R"({"required":"Detroit"})"});
  REQUIRE_FALSE(missing);
  // schemacpp words the failure; harness-cpp files it under its tool category and
  // carries the issues to the host.
  CHECK(missing.error().category == harnesscpp::ErrorCategory::tool);
  CHECK(missing.error().model_message == "$.nullable is a required member");
  REQUIRE(missing.error().issues.size() == 1);
  CHECK(missing.error().issues[0].kind == schemacpp::IssueKind::missing_member);
  CHECK(schemacpp::json_path(missing.error().issues[0].path) == "$.nullable");
}

TEST_CASE("raw JSON fields have the same open shapes in tool and answer schemas") {
  using schemacpp::SchemaMode::compact;
  harnesscpp::ToolRegistry registry;
  const auto echo = [](Batch batch) { return batch; };
  REQUIRE(registry.add<Batch>({.name = "standard"}, echo));
  REQUIRE(registry.add<Batch, compact>({.name = "compact"}, echo));
  const auto manifest = registry.to_json();
  REQUIRE(manifest);
  const auto root = schemacpp::JsonView::parse(*manifest);
  REQUIRE(root);
  constexpr std::string_view schema =
      R"({"additionalProperties":false,"properties":{"extra":{},"metadata":{"type":"object"},"records":{"type":"array"}},"required":["extra","metadata","records"],"type":"object"})";
  for (const auto path : {"/tools/0/input_schema", "/tools/1/input_schema"}) {
    const auto input = root->at_pointer(path);
    REQUIRE(input);
    CHECK(input->source() == schema);
  }
  CHECK(harnesscpp::response_format<Batch>().schema.text == schema);
  CHECK(harnesscpp::response_format<Batch, compact>().schema.text == schema);
}

TEST_CASE(
    "raw JSON members distinguish absent fields from wrong kinds before dispatch") {
  using enum schemacpp::IssueKind;
  const struct {
    const char* json;
    const char* path;
    schemacpp::IssueKind kind;
  } cases[]{
      {R"({"records":[],"extra":null})", "$.metadata", missing_member},
      {R"({"metadata":{},"extra":null})", "$.records", missing_member},
      {R"({"metadata":{},"records":[]})", "$.extra", missing_member},
      {R"({"metadata":[],"records":[],"extra":0})", "$.metadata", wrong_type},
      {R"({"metadata":{},"records":{},"extra":0})", "$.records", wrong_type},
      {R"({"metadata":"private","records":[],"extra":0})", "$.metadata", wrong_type},
      {R"({"metadata":{},"records":42,"extra":0})", "$.records", wrong_type},
      {R"({"metadata":null,"records":[],"extra":0})", "$.metadata", wrong_type},
      {R"({"metadata":{},"records":null,"extra":0})", "$.records", wrong_type},
  };
  int calls = 0;
  auto handler = make_tool_handler<Batch>([&](Batch) { ++calls; });
  auto format = harnesscpp::response_format<Batch>();
  for (const auto& item : cases) {
    CAPTURE(item.json);
    const schemacpp::Json input{.text = item.json};
    auto tool = handler({}, input);
    auto answer = format.validate(input);
    REQUIRE_FALSE(tool);
    REQUIRE_FALSE(answer);
    CHECK(tool.error().category == harnesscpp::ErrorCategory::tool);
    CHECK(tool.error().tool_stage == schemacpp::ErrorStage::arguments);
    CHECK(answer.error().category == harnesscpp::ErrorCategory::invalid_argument);
    for (const auto* error : {&tool.error(), &answer.error()}) {
      REQUIRE(error->issues.size() == 1);
      CHECK(error->issues.front().kind == item.kind);
      CHECK(schemacpp::json_path(error->issues.front().path) == item.path);
      CHECK(error->model_message.contains(item.path));
      CHECK_FALSE(error->model_message.contains("private"));
    }
  }
  CHECK(calls == 0);
}

TEST_CASE("a reflected handler's private decode failure stays with the host") {
  const auto tools =
      snapshot_of("lookup", make_tool_handler<PresenceArguments>([](PresenceArguments) {
                    return schemacpp::decode<NestedResult>(R"({"label":false})");
                  }));
  std::optional<harnesscpp::Error> observed;
  const auto result = harnesscpp::detail::dispatch_tool(
      tools,
      harnesscpp::ToolCallBlock{
          .id = "call-1",
          .name = "lookup",
          .arguments = {.text = R"({"nullable":null,"required":"ok"})"}},
      {}, 1024, &observed);
  REQUIRE(result);
  CHECK(result->is_error);
  CHECK(result->result.text == R"({"error":"tool handler returned an error"})");
  REQUIRE(observed);
  CHECK(observed->tool_stage == schemacpp::ErrorStage::handler);
  CHECK(observed->model_message.empty());
  REQUIRE(observed->issues.size() == 1);
  CHECK(schemacpp::json_pointer(observed->issues.front().path) == "/label");
}

TEST_CASE("reflected result-encoding failures reach the model as the fixed text") {
  auto handler = make_tool_handler<PresenceArguments>([](PresenceArguments) {
    return RatioResult{.ratio = std::numeric_limits<double>::infinity()};
  });
  const auto tools = snapshot_of("private_calculation", std::move(handler));

  const auto result = harnesscpp::detail::dispatch_tool(
      tools,
      harnesscpp::ToolCallBlock{
          .id = "call-1",
          .name = "private_calculation",
          .arguments = {.text = R"({"nullable":null,"required":"value"})"},
      },
      {}, 1024);

  REQUIRE(result);
  CHECK(result->is_error);
  CHECK(result->result.text == R"({"error":"tool handler returned an error"})");
  CHECK(result->result.text.find("ratio") == std::string::npos);
}

TEST_CASE("reflected erased handlers encode a Result of a const-qualified value") {
  // Instantiating the handler is the check: the const value type has to be
  // stripped before it reaches encode_value, or this fails to compile inside the
  // library.
  auto handler = make_tool_handler<PresenceArguments>(ConstExpectedHandler{});

  const auto result =
      handler({}, schemacpp::Json{.text = R"({"nullable":null,"required":"ok"})"});

  REQUIRE(result);
  CHECK(result->text == "7");
}

TEST_CASE("reflected erased handlers retain move-only captures and typed errors") {
  auto handler = make_tool_handler<PresenceArguments>(
      [owned = std::make_unique<std::string>("handled")](
          PresenceArguments arguments) -> schemacpp::Result<NestedResult> {
        if (arguments.required == "reject") {
          return std::unexpected(schemacpp::Error{
              .message = "application rejected arguments",
          });
        }
        return NestedResult{.label = *owned + ":" + arguments.required};
      });

  auto result =
      handler({}, schemacpp::Json{.text = R"({"nullable":null,"required":"ok"})"});
  REQUIRE(result);
  CHECK(result->text == R"({"label":"handled:ok"})");

  result =
      handler({}, schemacpp::Json{.text = R"({"nullable":null,"required":"reject"})"});
  REQUIRE_FALSE(result);
  CHECK(result.error().message == "application rejected arguments");

  result = handler({}, schemacpp::Json{.text = R"({"required":"missing nullable"})"});
  REQUIRE_FALSE(result);
  CHECK(result.error().category == harnesscpp::ErrorCategory::tool);
}

TEST_CASE("tool manifests include reflected and explicit contracts together") {
  auto harness = harnesscpp::Harness::create(harnesscpp::test_support::test_config());
  REQUIRE(harness);
  REQUIRE(harness->tools().add<PresenceArguments>(
      {.name = "presence", .description = "Reflected arguments"}, DirectHandler{}));
  REQUIRE(harness->tools().add_dynamic(
      {.name = "explicit",
       .description = "Explicit arguments",
       .input_schema = {.text = R"({"type":"object"})"}},
      [](schemacpp::Json input) -> harnesscpp::Result<schemacpp::Json> {
        return input;
      }));

  const auto manifest = harness->tools().to_json();
  REQUIRE(manifest);
  CHECK(
      manifest->text ==
      std::string{R"({"tools":[{"description":"Reflected arguments","input_schema":)"} +
          std::string{schemacpp::input_schema_v<PresenceArguments>} +
          R"(,"name":"presence"},{"description":"Explicit arguments","input_schema":{"type":"object"},"name":"explicit"}],"version":1})");
}

TEST_CASE("reflected handlers may take the call context as a leading parameter") {
  auto created = harnesscpp::Harness::create(harnesscpp::test_support::test_config());
  REQUIRE(created);
  auto harness = std::move(*created);

  std::string observed_call_id;
  std::string observed_tool_name;
  REQUIRE(harness.tools().add<PresenceArguments>(
      {
          .name = "contextual",
          .description = "Record the call it was invoked for",
      },
      [&](const harnesscpp::ToolCallContext& context, PresenceArguments arguments) {
        // The views borrow from the live call block, so the test owns copies.
        observed_call_id = std::string{context.call_id};
        observed_tool_name = std::string{context.tool_name};
        return NestedResult{.label = std::move(arguments.required)};
      }));
  REQUIRE(harness.tools().add<PresenceArguments>(
      {
          .name = "plain",
          .description = "Ignore the call",
      },
      DirectHandler{}));
  CHECK(harness.tools().size() == 2);

  const auto snapshot =
      harnesscpp::detail::ToolRegistryAccess::snapshot(harness.tools()).entries;
  REQUIRE(snapshot);
  const auto arguments =
      schemacpp::Json{.text = R"({"nullable":null,"required":"value"})"};

  const auto contextual = harnesscpp::detail::dispatch_tool(
      *snapshot,
      harnesscpp::ToolCallBlock{
          .id = "call-9", .name = "contextual", .arguments = arguments},
      harnesscpp::ToolCallContext{
          .turn_id = harnesscpp::TurnId{.value = 3},
          .call_id = "call-9",
          .tool_name = "contextual",
          .round = 1,
          .index = 0,
      },
      1024);
  REQUIRE(contextual);
  CHECK(contextual->result.text == R"({"label":"value"})");
  CHECK(observed_call_id == "call-9");
  CHECK(observed_tool_name == "contextual");

  const auto plain = harnesscpp::detail::dispatch_tool(
      *snapshot,
      harnesscpp::ToolCallBlock{
          .id = "call-10", .name = "plain", .arguments = arguments},
      {}, 1024);
  REQUIRE(plain);
  CHECK(plain->result.text == R"({"label":""})");
}

TEST_CASE("a dynamic tool forwards a schemacpp decode failure with tool_error") {
  // A dynamic handler returns harnesscpp::Result, and schemacpp's errors have no
  // category. harnesscpp::tool_error() files one as a tool error and keeps its texts
  // and issues, so the model and the host get what a reflected tool gives them.
  const auto tools = snapshot_of(
      "presence",
      [](const harnesscpp::ToolCallContext&,
         const schemacpp::Json& arguments) -> harnesscpp::Result<schemacpp::Json> {
        auto decoded = schemacpp::decode<PresenceArguments>(arguments);
        if (!decoded) {
          return std::unexpected(harnesscpp::tool_error(std::move(decoded.error())));
        }
        return schemacpp::Json{.text = "{}"};
      });

  std::optional<harnesscpp::Error> handler_error;
  const auto result =
      harnesscpp::detail::dispatch_tool(tools,
                                        harnesscpp::ToolCallBlock{
                                            .id = "call-1",
                                            .name = "presence",
                                            .arguments = {.text = R"({"required":7})"},
                                        },
                                        {}, 1024, &handler_error);

  REQUIRE(result);
  CHECK(result->is_error);
  CHECK(result->result.text ==
        R"({"error":"$.nullable is a required member\n$.required must be a string"})");
  REQUIRE(handler_error);
  CHECK(handler_error->category == harnesscpp::ErrorCategory::tool);
  CHECK(handler_error->issues.size() == 2);
}

TEST_CASE(
    "a reflected attachment round-trips Base64 and charges encoded result bytes") {
  using std::byte;
  harnesscpp::ToolRegistry registry;
  std::vector<byte> received;
  REQUIRE(registry.add<Attachment>({.name = "echo"}, [&](Attachment input) {
    received = input.data;
    return input;
  }));
  const auto manifest = registry.to_json();
  REQUIRE(manifest);
  constexpr std::string_view schema =
      R"({"additionalProperties":false,"properties":{"data":{"contentEncoding":"base64","type":"string"}},"required":["data"],"type":"object"})";
  CHECK(manifest->text ==
        std::string{R"({"tools":[{"description":"","input_schema":)"} +
            std::string{schema} + R"(,"name":"echo"}],"version":1})");
  CHECK(harnesscpp::response_format<Attachment>().schema.text == schema);

  const auto tools = harnesscpp::detail::ToolRegistryAccess::snapshot(registry);
  struct Borrowed {
    std::span<const byte> data;
  };
  const struct {
    std::vector<byte> bytes;
    const char* json;
  } cases[]{
      {{}, R"({"data":""})"},
      {{byte{'H'}, byte{'i'}}, R"({"data":"SGk="})"},
      {{byte{0}, byte{0xff}, byte{0x80}}, R"({"data":"AP+A"})"},
  };
  for (const auto& item : cases) {
    CAPTURE(item.json);
    auto input = schemacpp::encode(Borrowed{item.bytes});
    REQUIRE(input);
    REQUIRE(input->text == item.json);
    harnesscpp::ToolCallBlock call{
        .id = "a", .name = "echo", .arguments = std::move(*input)};
    const auto size = call.arguments.text.size();
    const auto exact =
        harnesscpp::detail::dispatch_tool(*tools.entries, call, {}, size);
    REQUIRE(exact);
    CHECK_FALSE(exact->is_error);
    CHECK(received == item.bytes);
    CHECK(exact->result.text == item.json);
    const auto over =
        harnesscpp::detail::dispatch_tool(*tools.entries, call, {}, size - 1);
    REQUIRE_FALSE(over);
    CHECK(over.error().category == harnesscpp::ErrorCategory::resource_limit);
  }
}

TEST_CASE("attachment errors distinguish type, Base64 spelling and decoded size") {
  using enum schemacpp::IssueKind;
  int calls = 0;
  auto handler = make_tool_handler<Attachment>([&](Attachment) { ++calls; });
  auto format = harnesscpp::response_format<Attachment>();
  const struct {
    const char* json;
    schemacpp::IssueKind issue;
  } cases[]{
      {R"({"data":[0]})", wrong_type},
      {R"({"data":"-Gk="})", violated_constraint},
      {R"({"data":"SGk"})", violated_constraint},
      {R"({"data":"SGl="})", violated_constraint}, // Non-zero pad bits.
      {R"({"data":"AQIDBA=="})", failed_check},    // Four decoded bytes.
  };
  for (const auto& item : cases) {
    CAPTURE(item.json);
    const schemacpp::Json input{.text = item.json};
    auto tool = handler({}, input);
    auto answer = format.validate(input);
    REQUIRE_FALSE(tool);
    REQUIRE_FALSE(answer);
    CHECK(tool.error().category == harnesscpp::ErrorCategory::tool);
    CHECK(tool.error().tool_stage == schemacpp::ErrorStage::arguments);
    CHECK(answer.error().category == harnesscpp::ErrorCategory::invalid_argument);
    for (const auto* error : {&tool.error(), &answer.error()}) {
      REQUIRE(error->issues.size() == 1);
      CHECK(error->issues.front().kind == item.issue);
      CHECK(schemacpp::json_pointer(error->issues.front().path) == "/data");
      CHECK(error->model_message.starts_with("$.data "));
      CHECK_FALSE(error->model_message.contains("private"));
      if (item.issue == failed_check) {
        CHECK(error->message.contains("private storage limit"));
        CHECK(error->model_message.contains("must fit in three bytes"));
      }
    }
  }
  CHECK(calls == 0);
}

TEST_CASE("response_format validators report a rejected answer as invalid_argument") {
  // schemacpp's errors carry no category; harness-cpp files a rejected typed answer
  // under invalid_argument, with the decoder's host and model texts.
  auto format = harnesscpp::response_format<PresenceArguments>();
  REQUIRE(format.validate);
  CHECK(format.schema.text == schemacpp::input_schema_v<PresenceArguments>);
  CHECK(
      format.validate(schemacpp::Json{.text = R"({"nullable":null,"required":"ok"})"}));

  const auto missing = format.validate(schemacpp::Json{.text = R"({"required":"ok"})"});
  REQUIRE_FALSE(missing);
  CHECK(missing.error().category == harnesscpp::ErrorCategory::invalid_argument);
  CHECK(missing.error().message == "$.nullable is a required member");
  CHECK(missing.error().model_message == "$.nullable is a required member");

  const auto malformed = format.validate(schemacpp::Json{.text = "{"});
  REQUIRE_FALSE(malformed);
  CHECK(malformed.error().category == harnesscpp::ErrorCategory::invalid_argument);
  constexpr std::string_view text =
      "JSON text is not valid JSON: unexpected end of input at line 1, column 2";
  CHECK(malformed.error().message == text);
  CHECK(malformed.error().model_message == text);
}

TEST_CASE("response_format honors DecodeOptions without changing its schema") {
  constexpr std::string_view expected_schema = schemacpp::input_schema_v<CoercedAnswer>;
  const schemacpp::Json stringified{.text =
                                        R"({"score":"4","ok":"true","tags":"[1,2]"})"};

  auto strict = harnesscpp::response_format<CoercedAnswer>();
  CHECK(strict.schema.text == expected_schema);
  CHECK(strict.validate(
      schemacpp::Json{.text = R"({"score":4,"ok":true,"tags":[1,2]})"}));
  const auto rejected = strict.validate(stringified);
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().category == harnesscpp::ErrorCategory::invalid_argument);

  const schemacpp::Json only_scalars{.text =
                                         R"({"score":"4","ok":"true","tags":[1,2]})"};
  const schemacpp::Json only_structures{.text =
                                            R"({"score":4,"ok":true,"tags":"[1,2]"})"};
  auto scalars = harnesscpp::response_format<CoercedAnswer>({.coerce_scalars = true});
  auto structures =
      harnesscpp::response_format<CoercedAnswer>({.coerce_structures = true});
  CHECK(scalars.validate(only_scalars));
  CHECK_FALSE(scalars.validate(only_structures));
  CHECK(structures.validate(only_structures));
  CHECK_FALSE(structures.validate(only_scalars));

  auto coerced = harnesscpp::response_format<CoercedAnswer>(
      {.coerce_scalars = true, .coerce_structures = true});
  CHECK(coerced.schema.text == expected_schema);
  CHECK(coerced.validate(stringified));

  // Constraints and check validators still run on coerced values.
  const auto out_of_range = coerced.validate(
      schemacpp::Json{.text = R"({"score":"9","ok":"true","tags":"[1,2]"})"});
  REQUIRE_FALSE(out_of_range);
  CHECK(out_of_range.error().category == harnesscpp::ErrorCategory::invalid_argument);
  CHECK(out_of_range.error().model_message == "$.score must be at most 5");

  const auto failed_check = coerced.validate(
      schemacpp::Json{.text = R"({"score":"3","ok":"true","tags":"[1,2]"})"});
  REQUIRE_FALSE(failed_check);
  CHECK(failed_check.error().category == harnesscpp::ErrorCategory::invalid_argument);
  CHECK(failed_check.error().model_message == "$.score must be even");
}

TEST_CASE("detail::answered fallback decode honors DecodeOptions") {
  harnesscpp::Completion completion{
      .structured =
          schemacpp::Json{.text = R"({"score":"4","ok":"true","tags":"[1,2]"})"},
  };

  std::optional<harnesscpp::detail::AcceptedAnswer<CoercedAnswer>> empty_strict;
  const auto rejected =
      harnesscpp::detail::answered<CoercedAnswer>(completion, empty_strict);
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().category == harnesscpp::ErrorCategory::invalid_argument);

  std::optional<harnesscpp::detail::AcceptedAnswer<CoercedAnswer>> empty_coerced;
  const auto decoded = harnesscpp::detail::answered<CoercedAnswer>(
      std::move(completion), empty_coerced,
      {.coerce_scalars = true, .coerce_structures = true});
  REQUIRE(decoded);
  CHECK(decoded->value.score == 4);
  CHECK(decoded->value.ok);
  CHECK(decoded->value.tags == std::vector<std::int32_t>{1, 2});
}
