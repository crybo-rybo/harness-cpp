// The text-level entry points in kernel/json_text.hpp are thin layers over
// schemacpp's public JSON core, whose own tests hold it to the golden fixtures. So
// each entry point must give the core's verdict and canonical text, and report a
// rejection as a harness-cpp Error under the caller's category and message, followed by
// the core's reason when the text is not JSON. The helpers harness-cpp spells itself
// are checked against literal text.

#include "kernel/json_text.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <harnesscpp/error.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>

namespace {

constexpr auto category = harnesscpp::ErrorCategory::protocol;
constexpr std::string_view failure = "test JSON is not valid";

void check_rejection(const harnesscpp::Error& error, const std::string_view message) {
  CHECK(error.category == category);
  CHECK(error.message == message);
  CHECK_FALSE(error.retryable);
  CHECK(error.model_message.empty());
}

} // namespace

TEST_CASE("the JSON text helpers give the core's verdict under the caller's "
          "category") {
  for (const std::string_view input : {
           R"( { "b" : 1 , "a" : [ 2 , { "d" : 3 , "c" : 4 } ] } )",
           "[1.0,-0,1e2]",
           R"("text")",
           "{",
           "",
           R"({"a":1} x)",
           " \n\t[]",
       }) {
    INFO(input);
    const schemacpp::Json text{.text = std::string{input}};
    const auto view = schemacpp::JsonView::parse(text);
    const bool valid = schemacpp::is_valid_json(input);
    REQUIRE(view.has_value() == valid);
    const bool object = valid && view->kind() == schemacpp::JsonKind::object;

    const auto validated = harnesscpp::detail::validate_json(input, category, failure);
    REQUIRE(validated.has_value() == valid);
    const auto validated_object =
        harnesscpp::detail::validate_json_object(input, category, failure);
    REQUIRE(validated_object.has_value() == object);
    const auto parsed = harnesscpp::detail::parse_json_object(input, category, failure);
    REQUIRE(parsed.has_value() == object);

    std::string message{failure};
    if (!valid) {
      message.append(": ").append(view.error().message);
      check_rejection(validated.error(), message);
    }
    if (object) {
      CHECK(parsed->to_json().text == view->to_json().text);
    } else {
      check_rejection(parsed.error(), message);
      check_rejection(validated_object.error(), message);
    }
  }
}

TEST_CASE("compact_schema drops whitespace and keeps the author's order and spelling") {
  using harnesscpp::detail::compact_schema;
  const auto schema = compact_schema(
      R"({ "type" : "object", "properties": { "z": {"maximum": 1.50}, "a": {} } })",
      "test schema");
  REQUIRE(schema);
  CHECK(schema->text ==
        R"({"type":"object","properties":{"z":{"maximum":1.50},"a":{}}})");

  const auto array = compact_schema("[]", "test schema");
  REQUIRE_FALSE(array);
  CHECK(array.error().category == harnesscpp::ErrorCategory::invalid_argument);
  CHECK(array.error().message == "test schema must be a valid JSON object");

  const auto nested = [](const std::size_t depth) {
    return R"({"example":)" + std::string(depth, '[') + std::string(depth, ']') + "}";
  };
  constexpr auto limit = schemacpp::max_json_depth - 5;
  CHECK(compact_schema(nested(limit), "test schema"));
  const auto deep = compact_schema(nested(limit + 1), "test schema");
  REQUIRE_FALSE(deep);
  CHECK(deep.error().message == "test schema nests arrays and objects too deeply");
}

TEST_CASE("shared schema references respect the depth limit on every path") {
  // Fifteen levels of four repeated alternatives describe over a billion paths
  // to the same object. Visit the leaf directly first, then via the long path.
  std::string definitions = R"("0":{"type":"object"})";
  for (int level = 1; level <= 15; ++level) {
    const auto ref = R"({"$ref":"#/$defs/)" + std::to_string(level - 1) + R"("})";
    definitions += ",\"" + std::to_string(level) + R"(":{"anyOf":[)" + ref + "," + ref +
                   "," + ref + "," + ref + "]}";
  }
  const auto describes_object = [&](const std::string& branches) {
    const auto schema =
        schemacpp::JsonView::parse(R"({"anyOf":[{"$ref":"#/$defs/0"},)" + branches +
                                   R"(],"$defs":{)" + definitions + "}}");
    REQUIRE(schema);
    return harnesscpp::detail::schema_describes_object(*schema);
  };
  // The leaf is exactly 32 steps from the root. One extra choice is too deep.
  CHECK(describes_object(R"({"$ref":"#/$defs/15"})"));
  CHECK_FALSE(describes_object(R"({"oneOf":[{"$ref":"#/$defs/15"}]})"));
  CHECK_FALSE(
      describes_object(R"({"$ref":"#/$defs/15"},{"oneOf":[{"$ref":"#/$defs/15"}]})"));
  CHECK_FALSE(describes_object(R"({"$ref":"#/anyOf/1"})"));
  CHECK_FALSE(describes_object(R"({"$ref":"#/anyOf/2"},{"$ref":"#/anyOf/1"})"));
  CHECK_FALSE(describes_object(R"({"$ref":"#/$defs/missing"})"));
  CHECK_FALSE(describes_object(R"({"type":"string"})"));
}

TEST_CASE("a JSON text rejection locates the fault and repeats none of the text") {
  const auto rejected =
      harnesscpp::detail::validate_json("{\"secret\":1,\n \"b\" 2}", category, failure);
  REQUIRE_FALSE(rejected);
  REQUIRE(rejected.error().json_location);
  CHECK(rejected.error().json_location->line == 2);
  CHECK(rejected.error().json_location->column == 6);
  check_rejection(rejected.error(), "test JSON is not valid: JSON text is not valid: "
                                    "expected ':' at line 2, column 6");
}

TEST_CASE("validate_json_object omits json_location for valid non-objects and keeps it "
          "for malformed JSON") {
  // Pins the diagnostic contract rather than parser allocation count.
  const auto wrong_root =
      harnesscpp::detail::validate_json_object("[0,1,2]", category, failure);
  REQUIRE_FALSE(wrong_root);
  check_rejection(wrong_root.error(), failure);
  CHECK_FALSE(wrong_root.error().json_location);

  const auto malformed =
      harnesscpp::detail::validate_json_object("[1,\n]", category, failure);
  REQUIRE_FALSE(malformed);
  CHECK(malformed.error().category == category);
  REQUIRE(malformed.error().json_location);
  CHECK(malformed.error().json_location->line == 2);
  CHECK(malformed.error().json_location->column == 1);
}

TEST_CASE("json_root_is_object reads only the first byte after whitespace") {
  CHECK(harnesscpp::detail::json_root_is_object("{"));
  CHECK(harnesscpp::detail::json_root_is_object(" \t\n\r{\"a\":1}"));
  CHECK_FALSE(harnesscpp::detail::json_root_is_object(""));
  CHECK_FALSE(harnesscpp::detail::json_root_is_object(" \t\n\r"));
  CHECK_FALSE(harnesscpp::detail::json_root_is_object("[{}]"));
  CHECK_FALSE(harnesscpp::detail::json_root_is_object("\f{}"));
}

TEST_CASE("make_json_error_object quotes the message as canonical JSON") {
  CHECK(harnesscpp::detail::make_json_error_object("").text == R"({"error":""})");
  CHECK(harnesscpp::detail::make_json_error_object("bad \"quote\"\n\t\\\x01").text ==
        R"({"error":"bad \"quote\"\n\t\\\u0001"})");
}
