#include "fixture_support.hpp"
#include "provider/answer_schema.hpp"

#include <catch2/catch_test_macros.hpp>
#include <map>
#include <optional>
#include <schemacpp/schemacpp.hpp>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace harnesscpp;
using namespace harnesscpp::detail;
using namespace harnesscpp::test_fixtures;

// The schema Claude is sent, compared as bytes, since the order of an object's
// properties matters to the model.
[[nodiscard]] std::string reduced(const std::string_view schema) {
  const auto result = claude_answer_schema({.text = std::string{schema}});
  if (!result) {
    return result.error().message;
  }
  return result->text;
}

// The same for one property `p` of an otherwise plain object.
[[nodiscard]] std::string reduced_property(const std::string_view property) {
  constexpr std::string_view before = R"({"type":"object","properties":{"p":)";
  constexpr std::string_view after = R"(},"additionalProperties":false})";
  const auto text =
      reduced(R"({"type":"object","properties":{"p":)" + std::string{property} +
              R"(},"additionalProperties":false})");
  const auto start = text.find(before);
  if (start == std::string::npos) {
    return text;
  }
  const auto from = start + before.size();
  return text.substr(from, text.size() - after.size() - from);
}

[[nodiscard]] bool strict(const std::string_view schema) {
  return openai_accepts_strict({.text = std::string{schema}});
}

} // namespace

TEST_CASE("Claude's schema keeps what the API accepts") {
  for (const std::string_view property : {
           R"({"type":"string","description":"Why"})",
           R"({"type":["string","null"]})",
           R"({"enum":["a","b",null,1]})",
           R"({"const":"a"})",
           R"({"format":"date-time","type":"string"})",
           R"({"minItems":1,"type":"array","items":{"type":"integer"}})",
       }) {
    CHECK(reduced_property(property) == property);
  }
}

TEST_CASE("a constraint the API refuses becomes a sentence in the description") {
  struct Case {
    std::string_view property;
    std::string_view expected;
  };
  for (
      const auto& item : {
          Case{
              R"({"type":"integer","description":"Units ordered","minimum":0})",
              R"({"type":"integer","description":"Units ordered. Must be at least 0."})"},
          Case{
              R"({"type":"integer","maximum":5,"minimum":1})",
              R"({"type":"integer","description":"Must be at most 5. Must be at least 1."})"},
          Case{
              R"({"type":"string","description":"Really?","maxLength":9})",
              R"({"type":"string","description":"Really? The number of characters must be at most 9."})"},
          Case{
              R"({"type":"string","pattern":"^a\"b$"})",
              R"({"type":"string","description":"Must match the regular expression \"^a\\\"b$\"."})"},
          Case{R"({"type":"string","format":"color"})",
               R"({"type":"string","description":"The format is \"color\"."})"},
          Case{R"({"type":"string","contentEncoding":"base64"})",
               R"({"type":"string","description":"The encoding is \"base64\"."})"},
          Case{R"({"type":"boolean","default":false})",
               R"({"type":"boolean","description":"The default is false."})"},
          Case{
              R"({"type":"array","items":{"type":"string"},"maxItems":3,"uniqueItems":true})",
              R"({"type":"array","items":{"type":"string"},"description":"The number of items must be at most 3. No two items may be equal."})"},
          Case{R"({"type":"array","items":{"type":"string"},"uniqueItems":false})",
               R"({"type":"array","items":{"type":"string"}})"},
          Case{
              R"({"type":"string","x-unit":"kg"})",
              R"({"type":"string","description":"The schema also says \"x-unit\": \"kg\"."})"},
      }) {
    CHECK(reduced_property(item.property) == item.expected);
  }
}

TEST_CASE("Claude's schema closes every object and lists required properties first") {
  CHECK(
      reduced(
          R"({"type":"object","properties":{"note":{"type":"string"},"who":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}},"required":["who"]})") ==
      R"({"required":["who"],"type":"object","properties":{"who":{"required":["name"],"type":"object","properties":{"name":{"type":"string"}},"additionalProperties":false},"note":{"type":"string"}},"additionalProperties":false})");
}

TEST_CASE("Claude's schema keeps the author's order within each group of properties") {
  // Neither group is in alphabetical order.
  struct Finding {
    std::string reason;
    std::optional<std::string> source{};
    bool confirmed;
    std::optional<std::string> note{};
  };
  const auto text = reduced(schemacpp::input_schema_v<Finding>);
  const auto at = [&text](const std::string_view name) {
    const auto found = text.find("\"" + std::string{name} + "\":{");
    REQUIRE(found != std::string::npos);
    return found;
  };
  CHECK(at("reason") < at("confirmed"));
  CHECK(at("confirmed") < at("source"));
  CHECK(at("source") < at("note"));
}

TEST_CASE("alternatives and tuples become anyOf") {
  // The API takes no other constraint in the same node.
  CHECK(
      reduced_property(
          R"({"type":"object","oneOf":[{"type":"integer"},{"type":"null"}],"title":"T"})") ==
      R"({"title":"T","anyOf":[{"type":"integer"},{"type":"null"}]})");
  CHECK(
      reduced_property(
          R"({"type":"array","prefixItems":[{"type":"integer"},{"type":"string"}],"items":false})") ==
      R"({"type":"array","items":{"anyOf":[{"type":"integer"},{"type":"string"}]},"description":"The schema also says \"prefixItems\": [{\"type\":\"integer\"},{\"type\":\"string\"}]."})");
}

TEST_CASE("definitions are reduced once and dropped when nothing refers to them") {
  CHECK(
      reduced(
          R"({"type":"object","properties":{"a":{"$ref":"#/$defs/Size"},"b":{"$ref":"#/$defs/Size"}},"additionalProperties":false,"$defs":{"Size":{"type":"integer","minimum":1},"Unused":{}}})") ==
      R"({"type":"object","properties":{"a":{"$ref":"#/$defs/Size"},"b":{"$ref":"#/$defs/Size"}},"additionalProperties":false,"$defs":{"Size":{"type":"integer","description":"Must be at least 1."}}})");
}

TEST_CASE("a schema Claude cannot answer is refused with the path at fault") {
  constexpr std::string_view any_key =
      " allows any key, which Claude's structured outputs cannot express; name the "
      "keys, or use an array of objects that each hold a key and a value";
  constexpr std::string_view untyped =
      " has no type, and Claude's structured outputs cannot express a value of any "
      "type; give it one";
  const auto at = [](const std::string_view path, const std::string_view problem) {
    return "response format schema at " + std::string{path} + std::string{problem};
  };

  struct FreeForm {
    std::vector<std::map<std::string, int>> counts;
  };
  CHECK(reduced(schemacpp::input_schema_v<FreeForm>) == at("$.counts[*]", any_key));
  CHECK(reduced(R"({"type":"object"})") == at("$", any_key));
  CHECK(
      reduced_property(
          R"({"type":"object","properties":{"a":{"type":"null"}},"additionalProperties":true})") ==
      at("$.p", any_key));
  CHECK(reduced_property("{}") == at("$.p", untyped));
  CHECK(reduced_property("true") == at("$.p", untyped));
  CHECK(reduced_property(R"({"type":"array"})")
            .starts_with(at("$.p[*]", " has no schema")));
  CHECK(
      reduced(
          R"({"$defs":{"Node":{"type":"object","properties":{"next":{"$ref":"#/$defs/Node"}}}},"type":"object","properties":{"head":{"$ref":"#/$defs/Node"}}})")
          .starts_with(at("$.head.next", " contains itself")));
  CHECK(reduced_property(R"({"$ref":"#/$defs/Gone"})") ==
        at("$.p", " has a $ref to a definition that does not exist"));
  CHECK(reduced_property(R"({"$ref":"https://example.test/s"})") ==
        at("$.p", " has a $ref to something other than one of its definitions"));

  const auto refused = claude_answer_schema({.text = R"({"type":"object"})"});
  REQUIRE_FALSE(refused);
  CHECK(refused.error().category == ErrorCategory::invalid_argument);
}

TEST_CASE("strict is sent only for a schema OpenAI accepts it with") {
  struct Line {
    std::string sku;
    [[= schemacpp::range{.min = 1, .max = 99}]] int quantity;
  };
  struct Order {
    std::vector<Line> lines;
  };
  struct OptionalNote {
    std::string sku;
    std::optional<std::string> note{};
  };
  CHECK(strict(schemacpp::input_schema_v<Order>));
  // OpenAI wants every property required.
  CHECK_FALSE(strict(schemacpp::input_schema_v<OptionalNote>));
  // schemacpp's strict form of the same type requires both.
  CHECK(strict(schemacpp::input_schema_v<OptionalNote, schemacpp::SchemaMode::strict>));

  const auto property = [](const std::string_view schema) {
    return strict(R"({"type":"object","properties":{"p":)" + std::string{schema} +
                  R"(},"required":["p"],"additionalProperties":false})");
  };
  CHECK(property(R"({"anyOf":[{"type":"string","format":"uuid"},{"type":"null"}]})"));
  CHECK(property(R"({"$ref":"#/$defs/P"})"));
  for (
      const std::string_view schema : {
          R"({"type":"object","properties":{"a":{"type":"null"}},"required":["a"]})",
          R"({"type":"object","properties":{"a":{"type":"null"}},"additionalProperties":false})",
          R"({"oneOf":[{"type":"string"},{"type":"null"}]})",
          R"({"anyOf":[{"type":"string"},{}]})",
          R"({"type":"string","format":"uri"})",
          R"({"type":"boolean","default":false})",
          R"({"type":"array"})",
          R"({"type":"array","items":{}})",
          R"({"$ref":"#/$defs/P","description":"beside a reference"})",
      }) {
    INFO(schema);
    CHECK_FALSE(property(schema));
  }
  CHECK_FALSE(strict(R"({"anyOf":[{"type":"null"}]})"));
  CHECK_FALSE(strict(R"({"type":"object"})"));
}
