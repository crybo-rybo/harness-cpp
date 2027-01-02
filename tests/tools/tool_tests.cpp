#include "tool_internal.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <harnesscpp/tool.hpp>
#include <schemacpp/codec.hpp>
#include <schemacpp/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace test_tools {

int add_invocations = 0;

[[= schemacpp::tool{"Add two integers"}]] std::int32_t add(std::int32_t a,
                                                           std::int32_t b) {
  ++add_invocations;
  return a + b;
}

[[= schemacpp::tool{"Echo with call context"}]] std::string
    contextual(const harnesscpp::ToolCallContext& ctx, std::string label) {
  return std::string{ctx.call_id} + ":" + std::string{ctx.tool_name} + ":" +
         std::to_string(ctx.round) + ":" + std::to_string(ctx.index) + ":" + label;
}

[[= schemacpp::tool{
    "Always returns a controlled error"}]] schemacpp::Result<std::string>
    refuse_call(std::string reason) {
  return schemacpp::fail("model-visible: " + reason, "host-private-detail");
}

[[= schemacpp::tool{"Throws a std::exception"}]] std::string explode(int code) {
  (void)code;
  throw std::runtime_error("secret stack message");
}

[[= schemacpp::tool{"Throws a non-std exception"}]] std::string explode_raw(int code) {
  (void)code;
  throw 99;
}

[[= schemacpp::tool{"Returns a large string"}]] std::string big_reply(int size) {
  return std::string(static_cast<std::size_t>(size), 'x');
}

} // namespace test_tools

[[= schemacpp::tool{"Duplicate name"}]][[= schemacpp::name{"add"}]] int
    duplicate_add(int value) {
  return value;
}

} // namespace

TEST_CASE("ToolRegistry registers reflected functions and namespaces atomically") {
  harnesscpp::ToolRegistry registry;
  CHECK(registry.empty());
  CHECK(registry.size() == 0);

  REQUIRE(registry.add<^^test_tools>());
  CHECK(registry.size() == 6);
  CHECK(registry.contains("add"));
  CHECK(registry.contains("contextual"));
  CHECK_FALSE(registry.contains("missing"));
  CHECK(registry.names() == std::vector<std::string>{"add", "contextual", "refuse_call",
                                                     "explode", "explode_raw",
                                                     "big_reply"});

  // Duplicate name is rejected without mutating the registry.
  const auto dup = registry.add<^^duplicate_add>();
  REQUIRE_FALSE(dup);
  CHECK(dup.error().category == harnesscpp::ErrorCategory::invalid_argument);
  CHECK(registry.size() == 6);

  // Strict mode marks registered entries strict.
  harnesscpp::ToolRegistry strict_registry;
  REQUIRE(strict_registry.add<^^test_tools::add, schemacpp::SchemaMode::strict>());
  const auto entries = harnesscpp::detail::registered_tools(strict_registry);
  REQUIRE(entries.size() == 1);
  CHECK(entries[0].strict);

  // Manifest exports valid JSON with version 1.
  const auto manifest = strict_registry.to_json();
  REQUIRE(manifest);
  const auto parsed = schemacpp::JsonView::parse(*manifest);
  REQUIRE(parsed);
  CHECK(parsed->at_pointer("/version")->number() == 1);
  CHECK(parsed->at_pointer("/tools/0/name")->string() == "add");
  CHECK(parsed->at_pointer("/tools/0/input_schema/properties/a/type")->string() ==
        "integer");
}

TEST_CASE("dispatch_tool invokes reflected functions, passes context, and isolates "
          "errors and exceptions") {
  harnesscpp::ToolRegistry registry;
  REQUIRE(registry.add<^^test_tools>());
  const auto tools = harnesscpp::detail::registered_tools(registry);

  SECTION("successful invocation and ToolCallContext") {
    const harnesscpp::ToolCallBlock call{
        .id = "c1",
        .name = "contextual",
        .arguments = {.text = R"({"label":"hi"})"},
    };
    const harnesscpp::ToolCallContext ctx{
        .call_id = call.id, .tool_name = call.name, .round = 2, .index = 1};
    const auto result = harnesscpp::detail::dispatch_tool(tools, call, ctx, 4096);
    REQUIRE(result);
    CHECK_FALSE(result->is_error);
    CHECK(result->tool_call_id == "c1");
    CHECK(result->result.text == R"("c1:contextual:2:1:hi")");
  }

  SECTION("schema decode failure reports tool error without invoking function") {
    test_tools::add_invocations = 0;
    const harnesscpp::ToolCallBlock call{
        .id = "c2",
        .name = "add",
        .arguments = {.text = R"({"a":"wrong","b":2})"},
    };
    const auto result = harnesscpp::detail::dispatch_tool(tools, call, {}, 4096);
    REQUIRE(result);
    CHECK(result->is_error);
    CHECK(result->result.text.contains("$.a"));
    CHECK(test_tools::add_invocations == 0);
  }

  SECTION("controlled failure forwards only model_message and hides private detail") {
    const harnesscpp::ToolCallBlock call{
        .id = "c3",
        .name = "refuse_call",
        .arguments = {.text = R"({"reason":"blocked"})"},
    };
    const auto result = harnesscpp::detail::dispatch_tool(tools, call, {}, 4096);
    REQUIRE(result);
    CHECK(result->is_error);
    CHECK(result->result.text.contains("model-visible: blocked"));
    CHECK_FALSE(result->result.text.contains("host-private-detail"));
  }

  SECTION("exceptions never leak text to the model") {
    const harnesscpp::ToolCallBlock std_call{
        .id = "c4", .name = "explode", .arguments = {.text = R"({"code":1})"}};
    const auto r1 = harnesscpp::detail::dispatch_tool(tools, std_call, {}, 4096);
    REQUIRE(r1);
    CHECK(r1->is_error);
    CHECK_FALSE(r1->result.text.contains("secret stack message"));
    CHECK(r1->result.text.contains("tool handler returned an error"));

    const harnesscpp::ToolCallBlock raw_call{
        .id = "c5", .name = "explode_raw", .arguments = {.text = R"({"code":1})"}};
    const auto r2 = harnesscpp::detail::dispatch_tool(tools, raw_call, {}, 4096);
    REQUIRE(r2);
    CHECK(r2->is_error);
    CHECK(r2->result.text.contains("tool handler returned an error"));
  }

  SECTION("unknown tool lists registered names sorted") {
    const harnesscpp::ToolCallBlock call{
        .id = "c6", .name = "unknown_tool", .arguments = {.text = "{}"}};
    const auto result = harnesscpp::detail::dispatch_tool(tools, call, {}, 4096);
    REQUIRE(result);
    CHECK(result->is_error);
    CHECK(result->result.text.contains("add"));
    CHECK(result->result.text.contains("contextual"));
  }

  SECTION("oversized result fails with resource_limit") {
    const harnesscpp::ToolCallBlock call{
        .id = "c7", .name = "big_reply", .arguments = {.text = R"({"size":200})"}};
    const auto result = harnesscpp::detail::dispatch_tool(tools, call, {}, 64);
    REQUIRE_FALSE(result);
    CHECK(result.error().category == harnesscpp::ErrorCategory::resource_limit);
  }
}
