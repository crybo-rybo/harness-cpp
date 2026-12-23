#include "runtime_test_support.hpp"

#include <optional>
#include <stdexcept>
#include <string_view>

using namespace harnesscpp::test_support;

TEST_CASE("tool dispatch canonicalizes successful handler results") {
  const harnesscpp::detail::ToolSnapshot tools{registered_tool(
      "forecast", [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        return schemacpp::Json{.text =
                                   R"( { "z": [2, 1], "a": {"y":true,"x":null} } )"};
      })};

  const auto result = harnesscpp::detail::dispatch_tool(tools, tool_call(), {}, 1024);

  REQUIRE(result);
  CHECK(result->tool_call_id == "call-1");
  CHECK_FALSE(result->is_error);
  CHECK(result->result.text == R"({"a":{"x":null,"y":true},"z":[2,1]})");
}

TEST_CASE("tool dispatch turns an unknown tool into a model-visible error") {
  const auto result =
      harnesscpp::detail::dispatch_tool({}, tool_call("missing"), {}, 1024);

  REQUIRE(result);
  CHECK(result->tool_call_id == "call-1");
  CHECK(result->is_error);
  CHECK(result->result.text ==
        R"({"error":"unknown tool \"missing\"; there are no tools"})");
}

TEST_CASE(
    "tool dispatch names the registered tools in registration-independent order") {
  const auto stub = [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
    return schemacpp::Json{.text = "{}"};
  };
  const harnesscpp::detail::ToolSnapshot tools{
      registered_tool("move", stub),
      registered_tool("eat", stub),
      registered_tool("look", stub),
  };

  const auto result =
      harnesscpp::detail::dispatch_tool(tools, tool_call("jump"), {}, 1024);

  REQUIRE(result);
  CHECK(result->is_error);
  CHECK(result->result.text ==
        R"({"error":"unknown tool \"jump\"; known tools: eat, look, move"})");
}

TEST_CASE("tool dispatch lists a registered name that is not one word as one name") {
  const harnesscpp::detail::ToolSnapshot tools{registered_tool(
      "list, delete", [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        return schemacpp::Json{.text = "{}"};
      })};

  const auto result =
      harnesscpp::detail::dispatch_tool(tools, tool_call("jump"), {}, 1024);

  REQUIRE(result);
  CHECK(result->result.text ==
        R"({"error":"unknown tool \"jump\"; known tools: \"list, delete\""})");
}

TEST_CASE("tool dispatch does not disclose handler-returned Error details") {
  const harnesscpp::detail::ToolSnapshot tools{registered_tool(
      "forecast", [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        return std::unexpected(harnesscpp::Error{
            .category = harnesscpp::ErrorCategory::tool,
            .message = "secret application message",
            .provider_detail = "secret provider detail",
        });
      })};

  const auto result = harnesscpp::detail::dispatch_tool(tools, tool_call(), {}, 1024);

  REQUIRE(result);
  CHECK(result->is_error);
  CHECK(result->result.text == R"({"error":"tool handler returned an error"})");
  CHECK(result->result.text.find("secret") == std::string::npos);
}

TEST_CASE("tool dispatch forwards a handler's model_message unchanged") {
  const harnesscpp::detail::ToolSnapshot tools{registered_tool(
      "forecast", [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        return std::unexpected(harnesscpp::tool_error(
            "north, south, east, or west only", "secret application message"));
      })};

  const auto result = harnesscpp::detail::dispatch_tool(tools, tool_call(), {}, 1024);

  REQUIRE(result);
  CHECK(result->is_error);
  CHECK(result->result.text == R"({"error":"north, south, east, or west only"})");
  CHECK(result->result.text.find("secret") == std::string::npos);
}

TEST_CASE("tool dispatch drops an oversized model_message for the fixed diagnostic") {
  const harnesscpp::detail::ToolSnapshot tools{registered_tool(
      "forecast", [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        return std::unexpected(harnesscpp::tool_error(std::string(4096, 'x')));
      })};

  const auto result = harnesscpp::detail::dispatch_tool(tools, tool_call(), {}, 1024);

  REQUIRE(result);
  CHECK(result->is_error);
  CHECK(result->result.text == R"({"error":"tool execution failed"})");
}

TEST_CASE("tool dispatch contains standard and non-standard handler exceptions") {
  std::optional<harnesscpp::Error> reported;
  const auto check_exception = [&reported](harnesscpp::ToolHandler handler) {
    const harnesscpp::detail::ToolSnapshot tools{
        registered_tool("forecast", std::move(handler))};
    const auto result =
        harnesscpp::detail::dispatch_tool(tools, tool_call(), {}, 1024, &reported);
    REQUIRE(result);
    CHECK(result->is_error);
    CHECK(result->result.text == R"({"error":"tool handler returned an error"})");
  };

  SECTION("standard exception") {
    check_exception([](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
      throw std::runtime_error{"secret exception message"};
    });
    // The host learns what was thrown; the model never does.
    REQUIRE(reported);
    CHECK(reported->category == harnesscpp::ErrorCategory::tool);
    CHECK(reported->tool_stage == schemacpp::ErrorStage::exception);
    CHECK(reported->message == "uncaught exception: secret exception message");
    CHECK(reported->model_message.empty());
  }
  SECTION("non-standard exception") {
    check_exception(
        [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> { throw 7; });
    CHECK_FALSE(reported);
  }
}

TEST_CASE("tool dispatch turns invalid handler JSON into a bounded tool error") {
  const harnesscpp::detail::ToolSnapshot tools{registered_tool(
      "forecast", [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        return schemacpp::Json{.text = "{"};
      })};

  const auto result = harnesscpp::detail::dispatch_tool(tools, tool_call(), {}, 1024);

  REQUIRE(result);
  CHECK(result->is_error);
  CHECK(result->result.text == R"({"error":"tool handler returned invalid JSON"})");
}

TEST_CASE("tool dispatch bounds result nesting so committed history can be saved") {
  constexpr auto limit = schemacpp::max_json_depth - 5;
  const auto nested = [](const std::size_t depth) {
    return std::string(depth, '[') + std::string(depth, ']');
  };
  const harnesscpp::detail::ToolSnapshot tools{
      registered_tool("fits",
                      [&](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                        return schemacpp::Json{.text = nested(limit)};
                      }),
      registered_tool("deep",
                      [&](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
                        return schemacpp::Json{.text = nested(limit + 1)};
                      }),
  };

  const auto fits =
      harnesscpp::detail::dispatch_tool(tools, tool_call("fits"), {}, 2048);
  REQUIRE(fits);
  CHECK_FALSE(fits->is_error);
  CHECK(fits->result.text == nested(limit));

  const auto deep =
      harnesscpp::detail::dispatch_tool(tools, tool_call("deep"), {}, 2048);
  REQUIRE(deep);
  CHECK(deep->is_error);
  CHECK(deep->result.text ==
        R"({"error":"tool handler returned JSON nested too deeply"})");
}

TEST_CASE("tool dispatch enforces the canonical result byte limit exactly") {
  constexpr std::string_view canonical = R"({"a":1})";
  const harnesscpp::detail::ToolSnapshot tools{registered_tool(
      "forecast", [](schemacpp::Json) -> harnesscpp::Result<schemacpp::Json> {
        return schemacpp::Json{.text = R"({"a":1})"};
      })};

  const auto exact =
      harnesscpp::detail::dispatch_tool(tools, tool_call(), {}, canonical.size());
  REQUIRE(exact);
  CHECK(exact->result.text == canonical);

  const auto over =
      harnesscpp::detail::dispatch_tool(tools, tool_call(), {}, canonical.size() - 1);
  REQUIRE_FALSE(over);
  CHECK(over.error().category == harnesscpp::ErrorCategory::resource_limit);
}

TEST_CASE("tool dispatch fails when even its generic error exceeds the limit") {
  constexpr std::string_view generic_error = R"({"error":"tool execution failed"})";

  const auto result = harnesscpp::detail::dispatch_tool({}, tool_call("missing"), {},
                                                        generic_error.size() - 1);

  REQUIRE_FALSE(result);
  CHECK(result.error().category == harnesscpp::ErrorCategory::resource_limit);
}

TEST_CASE("a plain handler is adapted without disturbing its arguments") {
  schemacpp::Json seen{};
  const harnesscpp::detail::ToolSnapshot tools{
      registered_tool("forecast", [&seen](schemacpp::Json arguments) {
        seen = arguments;
        return harnesscpp::Result<schemacpp::Json>{std::move(arguments)};
      })};

  const auto result = harnesscpp::detail::dispatch_tool(tools, tool_call(), {}, 1024);

  REQUIRE(result);
  CHECK(seen.text == R"({"z":2,"a":1})");
  CHECK(result->result.text == R"({"a":1,"z":2})");
}
