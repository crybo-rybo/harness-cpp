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

TEST_CASE("Claude's schema closes every object and preserves declared property order") {
  CHECK(
      reduced(
          R"({"type":"object","properties":{"note":{"type":"string"},"who":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}},"required":["who"]})") ==
      R"({"required":["who"],"type":"object","properties":{"note":{"type":"string"},"who":{"required":["name"],"type":"object","properties":{"name":{"type":"string"}},"additionalProperties":false}},"additionalProperties":false})");

  // Optional fields declared before required ones keep their author order.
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
  CHECK(at("reason") < at("source"));
  CHECK(at("source") < at("confirmed"));
  CHECK(at("confirmed") < at("note"));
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
  // Non-false trailing `items` schema is included alongside `prefixItems`.
  CHECK(
      reduced_property(
          R"({"type":"array","prefixItems":[{"type":"integer"},{"type":"string"}],"items":{"type":"boolean"}})") ==
      R"({"type":"array","items":{"anyOf":[{"type":"integer"},{"type":"string"},{"type":"boolean"}]},"description":"The schema also says \"items\": {\"type\":\"boolean\"}. The schema also says \"prefixItems\": [{\"type\":\"integer\"},{\"type\":\"string\"}]."})");
  // `items: true` beside `prefixItems` allows any trailing type and is refused.
  CHECK(reduced_property(
            R"({"type":"array","prefixItems":[{"type":"integer"}],"items":true})")
            .starts_with("response format schema at $.p[*] has no type"));
}

TEST_CASE("definitions are reduced once, unescaped per RFC 6901, and dropped when "
          "unused") {
  CHECK(
      reduced(
          R"({"type":"object","properties":{"a":{"$ref":"#/$defs/Size"},"b":{"$ref":"#/$defs/Size"}},"additionalProperties":false,"$defs":{"Size":{"type":"integer","minimum":1},"Unused":{}}})") ==
      R"({"type":"object","properties":{"a":{"$ref":"#/$defs/Size"},"b":{"$ref":"#/$defs/Size"}},"additionalProperties":false,"$defs":{"Size":{"type":"integer","description":"Must be at least 1."}}})");
  // RFC 6901 unescaping: ~1 -> /, ~0 -> ~, ~01 -> ~1.
  CHECK(
      reduced(
          R"({"type":"object","properties":{"a":{"$ref":"#/$defs/a~1b"},"b":{"$ref":"#/$defs/c~0d"},"c":{"$ref":"#/$defs/e~01f"}},"additionalProperties":false,"$defs":{"a/b":{"type":"integer"},"c~d":{"type":"string"},"e~1f":{"type":"boolean"}}})") ==
      R"({"type":"object","properties":{"a":{"$ref":"#/$defs/a~1b"},"b":{"$ref":"#/$defs/c~0d"},"c":{"$ref":"#/$defs/e~01f"}},"additionalProperties":false,"$defs":{"a/b":{"type":"integer"},"c~d":{"type":"string"},"e~1f":{"type":"boolean"}}})");
  // Metadata beside $ref is kept cleanly without emitting conflicting keywords.
  CHECK(
      reduced(
          R"({"type":"object","properties":{"a":{"$ref":"#/$defs/Size","description":"Count","default":2}},"additionalProperties":false,"$defs":{"Size":{"type":"integer"}}})") ==
      R"({"type":"object","properties":{"a":{"$ref":"#/$defs/Size","description":"Count. The default is 2."}},"additionalProperties":false,"$defs":{"Size":{"type":"integer"}}})");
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
  CHECK(reduced_property(R"({"$ref":"#/$defs/"})") ==
        at("$.p", " has a $ref with an empty definition name"));
  CHECK(reduced_property(R"({"$ref":"#/$defs/bad~2"})") ==
        at("$.p", " has an invalid $ref JSON Pointer escape"));

  // Non-object root schemas are refused; object-producing unions are accepted.
  for (
      const std::string_view root : {
          R"({"type":"string"})",
          R"({"type":["object","null"]})",
          R"({"anyOf":[{"type":"object","properties":{"a":{"type":"string"}},"additionalProperties":false},{"type":"string"}]})",
          R"({})",
      }) {
    CHECK(reduced(root) == at("$", " must describe a JSON object"));
  }
  CHECK(claude_answer_schema(
      {.text =
           R"({"oneOf":[{"type":"object","properties":{"a":{"type":"string"}},"additionalProperties":false},{"type":"object","properties":{"b":{"type":"integer"}},"additionalProperties":false}]})"}));

  // Empty and non-array anyOf / oneOf / prefixItems are refused cleanly.
  for (const std::string_view bad_choices : {
           R"({"anyOf":[]})",
           R"({"anyOf":{}})",
           R"({"oneOf":[]})",
           R"({"oneOf":"integer"})",
           R"({"type":"array","prefixItems":[]})",
           R"({"type":"array","prefixItems":{"type":"integer"}})",
       }) {
    const auto result = claude_answer_schema(
        {.text = R"({"type":"object","properties":{"p":)" + std::string{bad_choices} +
                 R"(},"additionalProperties":false})"});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ErrorCategory::invalid_argument);
  }

  // Conflicting structural keywords beside $ref are refused.
  for (const std::string_view sibling : {
           R"({"$ref":"#/$defs/S","type":"integer"})",
           R"({"$ref":"#/$defs/S","required":["a"]})",
           R"({"$ref":"#/$defs/S","enum":[1]})",
           R"({"$ref":"#/$defs/S","const":1})",
           R"({"$ref":"#/$defs/S","properties":{"a":{"type":"integer"}}})",
           R"({"$ref":"#/$defs/S","anyOf":[{"type":"integer"}]})",
       }) {
    const auto schema =
        R"({"type":"object","properties":{"p":)" + std::string{sibling} +
        R"(},"additionalProperties":false,"$defs":{"S":{"type":"integer"}}})";
    CHECK(reduced(schema) ==
          at("$.p", " combines $ref with conflicting schema keywords"));
  }

  // Deeply nested prefixItems exceeding the reduced depth limit is refused.
  std::string deep = R"({"type":"integer"})";
  for (int i = 0; i < 85; ++i) {
    deep = R"({"type":"array","prefixItems":[)" + deep + R"(],"items":false})";
  }
  const auto deep_result =
      claude_answer_schema({.text = R"({"type":"object","properties":{"p":)" + deep +
                                    R"(},"additionalProperties":false})"});
  REQUIRE_FALSE(deep_result);
  CHECK(deep_result.error().category == ErrorCategory::invalid_argument);
  CHECK(deep_result.error().message.contains("too deeply"));

  const auto refused = claude_answer_schema({.text = R"({"type":"object"})"});
  REQUIRE_FALSE(refused);
  CHECK(refused.error().category == ErrorCategory::invalid_argument);
}
