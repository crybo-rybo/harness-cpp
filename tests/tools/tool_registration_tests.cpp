#include "runtime/tool_registry_impl.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <memory>
#include <optional>
#include <scry/tool_registry.hpp>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// Registration reflects over these declarations by name, so they live in named
// namespaces rather than in an anonymous one.
namespace registration {

struct Position {
  std::int32_t x{};
  std::int32_t y{};
};

struct StrideArguments {
  [[= scrydantic::description{"Tiles to move east"}]] std::int32_t tiles{};
};

// Every form a free tool function can take.
namespace grid {

// No parameters: the tool takes {} and nothing else.
[[= scrydantic::tool{"Report the origin"}]] inline Position origin() { return {}; }

// Plain parameters: an argument object is synthesized from them.
[[= scrydantic::tool{"Offset the origin"}]] inline Position
    offset(std::int32_t dx, const std::int32_t& dy) {
  return {.x = dx, .y = dy};
}

// The context, then one aggregate: exactly like add<StrideArguments>(), and named
// by annotation rather than by the function.
[[
  = scrydantic::tool{"Stride east"},
  = scrydantic::name{"stride_east"}
]] inline Position stride(const scry::ToolCallContext& context,
                          StrideArguments arguments) {
  return {.x = arguments.tiles, .y = static_cast<std::int32_t>(context.round)};
}

// Not a tool: namespace registration skips it.
inline Position unannotated() { return {}; }

} // namespace grid

// Plain parameters carry the annotations a member carries, and a default
// argument makes one optional.
namespace garden {

[[= scrydantic::tool{"Water one bed"}]] inline double water(
    [[
      = scrydantic::description{"Bed number"}, = scrydantic::range{.min = 1, .max = 3}
    ]] std::int32_t bed,
    double liters = 1.5) {
  return bed * 10 + liters;
}

} // namespace garden

// A C++ call can leave out only its last arguments, so each defaulted parameter
// after the first requires the one before it.
namespace planting {

[[= scrydantic::tool{"Plant seeds"}]] inline std::int32_t
    plant(std::int32_t rows = 1, std::int32_t per_row = 4) {
  return rows * per_row;
}

} // namespace planting

class Counter {
public:
  [[= scrydantic::tool{"Add to the counter"}]] std::int32_t increment(std::int32_t by) {
    value_ += by;
    return value_;
  }

  [[= scrydantic::tool{"Read the counter"}]] std::int32_t read() const {
    return value_;
  }

  [[= scrydantic::tool{"Reset the counter"}]] void reset() { value_ = 0; }

  [[= scrydantic::tool{"Name the call being serviced"}]] std::string
      whoami(const scry::ToolCallContext& context) const {
    return std::string{context.tool_name};
  }

  [[= scrydantic::tool{"Count one tool call"}]] static std::int32_t one() { return 1; }

  // Not a tool, and callable by the host.
  [[nodiscard]] std::int32_t value() const noexcept { return value_; }

private:
  std::int32_t value_{};
};

// Only const tools, so it registers as a const toolbox too.
struct Reader {
  std::int32_t fixed{};

  [[= scrydantic::tool{"Read the fixed value"}]] std::int32_t peek() const {
    return fixed;
  }
};

// Its third tool is named like one of Counter's.
struct Colliding {
  [[= scrydantic::tool{"First"}]] std::int32_t alpha() const { return 1; }
  [[= scrydantic::tool{"Second"}]] std::int32_t beta() const { return 2; }
  [[ = scrydantic::tool{"Third"},
     = scrydantic::name{"reset"} ]] std::int32_t gamma() const {
    return 3;
  }
};

// Explicit object parameters: member-call syntax binds the toolbox to them, so
// only the parameters after them are arguments.
struct Box {
  std::int32_t value{7};

  [[= scrydantic::tool{"Get value"}]] std::int32_t read(this const Box& self) {
    return self.value;
  }

  [[= scrydantic::tool{"Get the value of a copy"}]] std::int32_t copy(this Box self) {
    return self.value;
  }

  [[= scrydantic::tool{"Add to the value without keeping it"}]] std::int32_t
      add_to(this const Box& self, std::int32_t amount) {
    return self.value + amount;
  }

  [[= scrydantic::tool{"Name the call being serviced"}]] std::string
      whoami(this const Box&, const scry::ToolCallContext& context) {
    return std::string{context.tool_name};
  }

  [[= scrydantic::tool{"Add to the value"}]] std::int32_t bump(this Box& self,
                                                               std::int32_t by) {
    self.value += by;
    return self.value;
  }
};

[[nodiscard]] inline scrydantic::Status check_even(const std::int32_t& value) {
  if (value % 2 == 0) {
    return {};
  }
  return scrydantic::fail("must be even");
}

struct CoercedArguments {
  [[ = scrydantic::range{.min = 1, .max = 10},
     = scrydantic::check<&check_even> ]] std::int32_t count{};
  bool enabled{};
  std::vector<std::int32_t> values{};
  Position target{};
};

struct CoercedSummary {
  std::int32_t total{};
  bool enabled{};
};

[[nodiscard]] inline CoercedSummary summarize(const CoercedArguments& arguments) {
  std::int32_t sum = arguments.count + arguments.target.x + arguments.target.y;
  for (const std::int32_t value : arguments.values) {
    sum += value;
  }
  return {.total = sum, .enabled = arguments.enabled};
}

namespace coerced_tools {

[[= scrydantic::tool{"Summarize coerced parameters"}]] inline CoercedSummary
    summarize_params([[
                       = scrydantic::range{.min = 1, .max = 10},
                       = scrydantic::check<&check_even>
                     ]] std::int32_t count,
                     bool enabled, std::vector<std::int32_t> values, Position target) {
  return summarize({
      .count = count,
      .enabled = enabled,
      .values = std::move(values),
      .target = target,
  });
}

} // namespace coerced_tools

struct CoercedToolbox {
  std::int32_t bias{};

  [[= scrydantic::tool{"Summarize with toolbox bias"}]] CoercedSummary
      summarize_member(CoercedArguments arguments) const {
    auto result = summarize(arguments);
    result.total += bias;
    return result;
  }
};

struct Interval {
  std::int32_t low{};
  std::int32_t high{};

  [[= scrydantic::validator]] scrydantic::Status ordered() const {
    if (low <= high) {
      return {};
    }
    return scrydantic::fail("must have low at most high", "inverted interval bounds");
  }
};

namespace ranges {

[[= scrydantic::tool{"Compute the span of an interval"}]] inline std::int32_t
    span(Interval interval) {
  return interval.high - interval.low;
}

} // namespace ranges

struct[[= scrydantic::transparent]] Port {
  [[= scrydantic::range{.min = 1, .max = 65535}]] std::uint16_t value{};
};

struct Endpoint {
  std::string host;
  Port port{.value = 8080};
};

namespace network {

[[= scrydantic::tool{"Connect to an endpoint"}]] inline Port
    connect(Endpoint endpoint) {
  if (endpoint.host == "invalid-return") {
    return Port{.value = 0};
  }
  return endpoint.port;
}

} // namespace network

// Context-supplied parameters via scrydantic::supplier<Param, scry::ToolCallContext>.
struct CallBadge {
  std::string label;
};

struct FirstRoundOnly {
  std::uint32_t round{};
};

} // namespace registration

template <>
struct scrydantic::supplier<registration::CallBadge, scry::ToolCallContext> {
  static registration::CallBadge supply(const scry::ToolCallContext& context) {
    return {.label =
                std::string{context.call_id} + ":" + std::to_string(context.round)};
  }
};

template <>
struct scrydantic::supplier<registration::FirstRoundOnly, scry::ToolCallContext> {
  static scrydantic::Result<registration::FirstRoundOnly>
  supply(const scry::ToolCallContext& context) {
    if (context.round > 1) {
      return scrydantic::fail("tool is only allowed in round 1",
                              "refused call in round " + std::to_string(context.round));
    }
    return registration::FirstRoundOnly{.round = context.round};
  }
};

namespace registration::supplied {

[[= scrydantic::tool{"Tag a message with the call badge"}]] inline std::string
    stamp(std::string note, const CallBadge& badge) {
  return badge.label + ":" + note;
}

[[= scrydantic::tool{"Run only on the first round"}]] inline std::uint32_t
    first_only(const FirstRoundOnly guard, std::string note) {
  static_cast<void>(note);
  return guard.round;
}

} // namespace registration::supplied

namespace {

// Invokes a registered tool the way dispatch does, naming the call it stands in
// for. The snapshot is released on return, so it never extends a toolbox's life.
[[nodiscard]] scry::Result<scrydantic::Json> call(scry::ToolRegistry& registry,
                                                  const std::string_view name,
                                                  std::string arguments,
                                                  const std::uint32_t round = 2) {
  const auto snapshot = scry::detail::ToolRegistryAccess::snapshot(registry).entries;
  const auto* tool = scry::detail::find_tool(*snapshot, name);
  REQUIRE(tool != nullptr);
  return tool->handler(
      scry::ToolCallContext{
          .call_id = "call-1",
          .tool_name = tool->definition.name,
          .round = round,
      },
      scrydantic::Json{.text = std::move(arguments)});
}

[[nodiscard]] std::string schema_of(scry::ToolRegistry& registry,
                                    const std::string_view name) {
  const auto snapshot = scry::detail::ToolRegistryAccess::snapshot(registry).entries;
  const auto* tool = scry::detail::find_tool(*snapshot, name);
  REQUIRE(tool != nullptr);
  return tool->definition.input_schema.text;
}

void check_call(scry::ToolRegistry& registry, const std::string_view name,
                std::string arguments, const std::string_view expected,
                const std::uint32_t round = 2) {
  INFO(name << ' ' << arguments);
  const auto result = call(registry, name, std::move(arguments), round);
  REQUIRE(result);
  CHECK(result->text == expected);
}

[[nodiscard]] scrydantic::Result<scrydantic::Json>
noop_tool(const scrydantic::JsonView&) {
  return scrydantic::Json{.text = "{}"};
}

template <typename Context = void>
[[nodiscard]] scrydantic::BoundTool<Context>
make_bound_tool(std::string name, std::string schema = R"({"type":"object"})") {
  if constexpr (std::is_void_v<Context>) {
    return {
        .name = std::move(name),
        .description = "Test tool",
        .input_schema = scrydantic::Json{.text = std::move(schema)},
        .invoke = noop_tool,
    };
  } else {
    return {
        .name = std::move(name),
        .description = "Test tool",
        .input_schema = scrydantic::Json{.text = std::move(schema)},
    };
  }
}

constexpr std::string_view empty_object_schema =
    R"({"additionalProperties":false,"properties":{},"required":[],"type":"object"})";
// Scrydantic leaves out the bounds a type's width implies.
constexpr std::string_view int32_schema = R"({"type":"integer"})";

} // namespace

TEST_CASE("plain parameters are synthesized into one required argument object") {
  scry::ToolRegistry registry;
  REQUIRE(registry.add<^^registration::grid::offset>());
  CHECK(schema_of(registry, "offset") ==
        std::string{R"({"additionalProperties":false,"properties":{"dx":)"} +
            std::string{int32_schema} + R"(,"dy":)" + std::string{int32_schema} +
            R"(},"required":["dx","dy"],"type":"object"})");

  check_call(registry, "offset", R"({"dx":3,"dy":-4})", R"({"x":3,"y":-4})");

  const auto missing = call(registry, "offset", R"({"dx":3})");
  REQUIRE_FALSE(missing);
  CHECK(missing.error().model_message == "$.dy is a required member");
}

TEST_CASE("a namespace registers every annotated function in declaration order") {
  scry::ToolRegistry registry;
  REQUIRE(registry.add<^^registration::grid>());
  CHECK(registry.names() ==
        std::vector<std::string>{"origin", "offset", "stride_east"});
  CHECK_FALSE(registry.contains("unannotated"));

  // stride takes the call context before its aggregate arguments.
  check_call(registry, "stride_east", R"({"tiles":5})", R"({"x":5,"y":2})");
}

TEST_CASE("a tool with several defaulted parameters states their order in its schema") {
  scry::ToolRegistry registry;
  REQUIRE(registry.add<^^registration::planting::plant>());
  CHECK(
      schema_of(registry, "plant") ==
      std::string{
          R"({"additionalProperties":false,"dependentRequired":{"per_row":["rows"]},"properties":{"per_row":)"} +
          std::string{int32_schema} + R"(,"rows":)" + std::string{int32_schema} +
          R"(},"required":[],"type":"object"})");
  check_call(registry, "plant", "{}", "4");
  check_call(registry, "plant", R"({"rows":2})", "8");
  check_call(registry, "plant", R"({"per_row":3,"rows":2})", "6");
  CHECK_FALSE(call(registry, "plant", R"({"per_row":3})"));
}

TEST_CASE("a shared toolbox binds every tool to the object the host still holds") {
  auto counter = std::make_shared<registration::Counter>();
  std::weak_ptr<registration::Counter> observer = counter;
  {
    scry::ToolRegistry registry;
    REQUIRE(registry.add(counter));
    CHECK(registry.names() ==
          std::vector<std::string>{"increment", "read", "reset", "whoami", "one"});

    REQUIRE(call(registry, "increment", R"({"by":2})"));
    check_call(registry, "increment", R"({"by":3})", "5");
    CHECK(counter->value() == 5);

    check_call(registry, "whoami", "{}", R"("whoami")");
    check_call(registry, "one", "{}", "1");
    check_call(registry, "reset", "{}", "{}");
    CHECK(counter->value() == 0);

    // The registrations share ownership: the toolbox outlives the host's handle.
    counter.reset();
    CHECK_FALSE(observer.expired());
    REQUIRE(call(registry, "increment", R"({"by":4})"));
    check_call(registry, "read", "{}", "4");
  }
  CHECK(observer.expired());
}

TEST_CASE("an owned toolbox is moved in and keeps its state across its tools") {
  registration::Counter counter;
  static_cast<void>(counter.increment(10));

  scry::ToolRegistry registry;
  REQUIRE(registry.add(std::move(counter)));
  REQUIRE(call(registry, "increment", R"({"by":1})"));
  check_call(registry, "read", "{}", "11");
}

TEST_CASE("a const toolbox registers its const tools") {
  scry::ToolRegistry registry;
  REQUIRE(registry.add(
      std::make_shared<const registration::Reader>(registration::Reader{.fixed = 7})));
  check_call(registry, "peek", "{}", "7");
}

TEST_CASE("a null toolbox is rejected") {
  scry::ToolRegistry registry;
  const auto status = registry.add(std::shared_ptr<registration::Counter>{});
  REQUIRE_FALSE(status);
  CHECK(status.error().category == scry::ErrorCategory::invalid_argument);
  CHECK(registry.empty());
}

TEST_CASE("a toolbox that collides on its third tool registers none of them") {
  scry::ToolRegistry registry;
  REQUIRE(registry.add(std::make_shared<registration::Counter>()));
  const auto before = registry.names();

  const auto status = registry.add(registration::Colliding{});
  REQUIRE_FALSE(status);
  CHECK(status.error().category == scry::ErrorCategory::invalid_argument);
  CHECK(status.error().message == R"(a tool named "reset" is already registered)");
  CHECK(registry.names() == before);
  CHECK_FALSE(registry.contains("alpha"));
  CHECK_FALSE(registry.contains("beta"));
}

TEST_CASE("the manifest shows the schemas generated for every registration form") {
  scry::ToolRegistry registry;
  REQUIRE(registry.add<^^registration::grid>());
  REQUIRE(registry.add(registration::Reader{}));

  const auto manifest = registry.to_json();
  REQUIRE(manifest);
  CHECK(
      manifest->text ==
      std::string{R"({"tools":[)"} +
          R"({"description":"Report the origin","input_schema":)" +
          std::string{empty_object_schema} + R"(,"name":"origin"},)" +
          R"({"description":"Offset the origin","input_schema":{"additionalProperties":false,"properties":{"dx":)" +
          std::string{int32_schema} + R"(,"dy":)" + std::string{int32_schema} +
          R"(},"required":["dx","dy"],"type":"object"},"name":"offset"},)" +
          R"({"description":"Stride east","input_schema":{"additionalProperties":false,"properties":{"tiles":{"default":0,"description":"Tiles to move east",)" +
          std::string{int32_schema}.substr(1) +
          R"(},"required":[],"type":"object"},"name":"stride_east"},)" +
          R"({"description":"Read the fixed value","input_schema":)" +
          std::string{empty_object_schema} + R"(,"name":"peek"}],"version":1})");
}

TEST_CASE("explicit object parameters bind the toolbox, not an argument") {
  auto box = std::make_shared<registration::Box>();
  scry::ToolRegistry registry;
  REQUIRE(registry.add(box));
  CHECK(registry.names() ==
        std::vector<std::string>{"read", "copy", "add_to", "whoami", "bump"});
  CHECK(schema_of(registry, "read") == empty_object_schema);
  CHECK(schema_of(registry, "add_to") ==
        std::string{R"({"additionalProperties":false,"properties":{"amount":)"} +
            std::string{int32_schema} + R"(},"required":["amount"],"type":"object"})");

  check_call(registry, "read", "{}", "7");
  check_call(registry, "copy", "{}", "7");
  check_call(registry, "add_to", R"({"amount":3})", "10");
  CHECK(box->value == 7);
  check_call(registry, "whoami", "{}", R"("whoami")");

  // A non-const reference reaches the object the host holds.
  check_call(registry, "bump", R"({"by":4})", "11");
  CHECK(box->value == 11);
  check_call(registry, "read", "{}", "11");
}

TEST_CASE("reflected ToolRegistry::add overloads honor DecodeOptions without changing "
          "schemas") {
  constexpr std::string_view stringified_scalars_json =
      R"({"count":"4","enabled":"true","values":[1,2],"target":{"x":3,"y":5}})";
  constexpr std::string_view stringified_structures_json =
      R"({"count":4,"enabled":true,"values":"[1,2]","target":"{\"x\":3,\"y\":5}"})";
  constexpr std::string_view stringified_both_json =
      R"({"count":"4","enabled":"true","values":"[1,2]","target":"{\"x\":3,\"y\":5}"})";
  constexpr std::string_view out_of_range_coerced_json =
      R"({"count":"11","enabled":"true","values":"[1,2]","target":"{\"x\":3,\"y\":5}"})";
  constexpr std::string_view failed_check_coerced_json =
      R"({"count":"3","enabled":"true","values":"[1,2]","target":"{\"x\":3,\"y\":5}"})";

  const auto verify_overload = [&](const std::string_view tool_name,
                                   const std::string_view expected_output,
                                   auto&& register_with) {
    scry::ToolRegistry strict_registry;
    REQUIRE(register_with(strict_registry, std::optional<scrydantic::DecodeOptions>{}));
    const std::string strict_schema = schema_of(strict_registry, tool_name);

    const auto strict_rejected =
        call(strict_registry, tool_name, std::string{stringified_both_json});
    REQUIRE_FALSE(strict_rejected);
    CHECK(strict_rejected.error().category == scry::ErrorCategory::tool);

    // Either option must work without implicitly enabling the other.
    for (const bool scalars : {true, false}) {
      CAPTURE(tool_name, scalars);
      scry::ToolRegistry registry;
      REQUIRE(register_with(registry,
                            scrydantic::DecodeOptions{.coerce_scalars = scalars,
                                                      .coerce_structures = !scalars}));
      const auto allowed =
          scalars ? stringified_scalars_json : stringified_structures_json;
      const auto refused =
          scalars ? stringified_structures_json : stringified_scalars_json;
      check_call(registry, tool_name, std::string{allowed}, expected_output);
      CHECK_FALSE(call(registry, tool_name, std::string{refused}));
    }

    scry::ToolRegistry coerced_registry;
    REQUIRE(register_with(
        coerced_registry,
        scrydantic::DecodeOptions{.coerce_scalars = true, .coerce_structures = true}));
    CHECK(schema_of(coerced_registry, tool_name) == strict_schema);
    const auto coerced_ok =
        call(coerced_registry, tool_name, std::string{stringified_both_json});
    REQUIRE(coerced_ok);
    CHECK(coerced_ok->text == expected_output);

    // Constraints and check validators still run on coerced values.
    const auto range_err =
        call(coerced_registry, tool_name, std::string{out_of_range_coerced_json});
    REQUIRE_FALSE(range_err);
    CHECK(range_err.error().category == scry::ErrorCategory::tool);
    CHECK(range_err.error().model_message == "$.count must be at most 10");

    const auto check_err =
        call(coerced_registry, tool_name, std::string{failed_check_coerced_json});
    REQUIRE_FALSE(check_err);
    CHECK(check_err.error().category == scry::ErrorCategory::tool);
    CHECK(check_err.error().model_message == "$.count must be even");
  };

  SECTION("add<Args>(metadata, handler, options)") {
    verify_overload("summarize_handler", R"({"enabled":true,"total":15})",
                    [](scry::ToolRegistry& registry,
                       const std::optional<scrydantic::DecodeOptions> options) {
                      scry::ToolMetadata metadata{
                          .name = "summarize_handler",
                          .description = "Summarize coerced arguments",
                      };
                      auto handler = [](registration::CoercedArguments arguments) {
                        return registration::summarize(arguments);
                      };
                      return options ? registry.add<registration::CoercedArguments>(
                                           std::move(metadata), std::move(handler),
                                           *options)
                                     : registry.add<registration::CoercedArguments>(
                                           std::move(metadata), std::move(handler));
                    });
  }

  SECTION("add<^^Entity>(options)") {
    verify_overload("summarize_params", R"({"enabled":true,"total":15})",
                    [](scry::ToolRegistry& registry,
                       const std::optional<scrydantic::DecodeOptions> options) {
                      return options
                                 ? registry.add<^^registration::coerced_tools>(*options)
                                 : registry.add<^^registration::coerced_tools>();
                    });
  }

  SECTION("add(std::shared_ptr<Toolbox>, options)") {
    verify_overload("summarize_member", R"({"enabled":true,"total":25})",
                    [](scry::ToolRegistry& registry,
                       const std::optional<scrydantic::DecodeOptions> options) {
                      auto toolbox = std::make_shared<registration::CoercedToolbox>(
                          registration::CoercedToolbox{.bias = 10});
                      return options ? registry.add(std::move(toolbox), *options)
                                     : registry.add(std::move(toolbox));
                    });
  }

  SECTION("add(Toolbox&&, options)") {
    verify_overload("summarize_member", R"({"enabled":true,"total":35})",
                    [](scry::ToolRegistry& registry,
                       const std::optional<scrydantic::DecodeOptions> options) {
                      registration::CoercedToolbox toolbox{.bias = 20};
                      return options ? registry.add(std::move(toolbox), *options)
                                     : registry.add(std::move(toolbox));
                    });
  }
}

TEST_CASE("member validators with fail report model, host, and issue diagnostics") {
  scry::ToolRegistry registry;
  REQUIRE(registry.add<^^registration::ranges>());

  check_call(registry, "span", R"({"low":2,"high":7})", "5");

  const auto rejected = call(registry, "span", R"({"low":8,"high":3})");
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().category == scry::ErrorCategory::tool);
  CHECK(rejected.error().model_message == "$ must have low at most high");
  CHECK(rejected.error().message == "$ inverted interval bounds");
  REQUIRE(rejected.error().issues.size() == 1);
  CHECK(rejected.error().issues[0].kind == scrydantic::IssueKind::failed_check);
  CHECK(scrydantic::json_path(rejected.error().issues[0].path) == "$");
  CHECK(rejected.error().issues[0].reason == "must have low at most high");
}

TEST_CASE("return-value constraint violations report host-only tool errors") {
  scry::ToolRegistry registry;
  REQUIRE(registry.add<^^registration::network>());

  check_call(registry, "connect", R"({"host":"localhost"})", "8080");

  // Return-value constraint violation is a host-only tool error.
  const auto invalid_return = call(registry, "connect", R"({"host":"invalid-return"})");
  REQUIRE_FALSE(invalid_return);
  CHECK(invalid_return.error().category == scry::ErrorCategory::tool);
  CHECK(invalid_return.error().message == "result $ must be at least 1");
  CHECK(invalid_return.error().model_message.empty());
  CHECK(invalid_return.error().issues.empty());
}

TEST_CASE("scrydantic::supplier fills parameters from ToolCallContext and forwards "
          "refusals") {
  scry::ToolRegistry registry;
  REQUIRE(registry.add<^^registration::supplied>());

  // Supplied parameters are omitted from the generated JSON schema.
  CHECK(
      schema_of(registry, "stamp") ==
      R"({"additionalProperties":false,"properties":{"note":{"type":"string"}},"required":["note"],"type":"object"})");
  CHECK(
      schema_of(registry, "first_only") ==
      R"({"additionalProperties":false,"properties":{"note":{"type":"string"}},"required":["note"],"type":"object"})");

  check_call(registry, "stamp", R"({"note":"hello"})", R"("call-1:2:hello")");

  // Fallible supplier admits round 1 and refuses round 2 before the tool runs.
  check_call(registry, "first_only", R"({"note":"early"})", "1", 1);

  const auto refused = call(registry, "first_only", R"({"note":"late"})", 2);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().category == scry::ErrorCategory::tool);
  CHECK(refused.error().model_message == "tool is only allowed in round 1");
  CHECK(refused.error().message == "refused call in round 2");
}

TEST_CASE("ToolRegistry::add accepts pre-bound Scrydantic tools and batches") {
  scry::ToolRegistry registry;

  // Context-free batch from scrydantic::bind<Entity>().
  REQUIRE(registry.add(scrydantic::bind<^^registration::garden>()));
  CHECK(registry.size() == 1);
  check_call(registry, "water", R"({"bed":2,"liters":3})", "23");

  // Single context-free BoundTool built around a const JsonView& ToolFunction,
  // with a non-canonical schema that registration canonicalizes.
  auto inspect = make_bound_tool(
      "inspect", R"({"type":"object","properties":{"n":{"type":"integer"}}})");
  inspect.description = "Double a non-negative integer argument";
  inspect.invoke =
      [](const scrydantic::JsonView& args) -> scrydantic::Result<scrydantic::Json> {
    const auto value = args.size() == 1 ? args.find("n") : std::nullopt;
    const auto parsed = value ? value->unsigned_integer() : std::nullopt;
    if (!parsed) {
      return scrydantic::fail("n must be a non-negative integer",
                              "host diagnostic: invalid n");
    }
    return scrydantic::encode(*parsed * 2);
  };
  REQUIRE(registry.add(std::move(inspect)));
  CHECK(schema_of(registry, "inspect") ==
        R"({"properties":{"n":{"type":"integer"}},"type":"object"})");
  check_call(registry, "inspect", R"({"n":7})", "14");
  const auto bad_inspect = call(registry, "inspect", R"({"n":"oops"})");
  REQUIRE_FALSE(bad_inspect);
  CHECK(bad_inspect.error().category == scry::ErrorCategory::tool);
  CHECK(bad_inspect.error().model_message == "n must be a non-negative integer");
  CHECK(bad_inspect.error().message == "host diagnostic: invalid n");

  // Context-bearing batch released from a scrydantic::ToolSet<ToolCallContext>.
  auto set = scrydantic::ToolSet<scry::ToolCallContext>::make(
      scrydantic::bind<^^registration::supplied, scry::ToolCallContext>());
  REQUIRE(set);
  REQUIRE(registry.add(set->release()));
  check_call(registry, "stamp", R"({"note":"via-toolset"})",
             R"("call-1:2:via-toolset")");

  // Single context-bearing BoundTool.
  auto who = make_bound_tool<scry::ToolCallContext>("who");
  who.invoke = [](const scry::ToolCallContext& ctx,
                  const scrydantic::JsonView&) -> scrydantic::Result<scrydantic::Json> {
    return scrydantic::encode(ctx.call_id);
  };
  REQUIRE(registry.add(std::move(who)));
  check_call(registry, "who", R"({})", R"("call-1")");

  // Empty batch is a no-op on an active registry.
  const auto before = registry.size();
  REQUIRE(registry.add(std::vector<scrydantic::BoundTool<>>{}));
  REQUIRE(registry.add(std::vector<scrydantic::BoundTool<scry::ToolCallContext>>{}));
  CHECK(registry.size() == before);

  // Validation failures: empty handler (both context shapes), empty name,
  // malformed or non-object schema, existing duplicate, and intra-batch duplicate.
  auto unhandled_void = make_bound_tool("unhandled_void");
  unhandled_void.invoke = {};
  const auto missing_void_handler = registry.add(std::move(unhandled_void));
  REQUIRE_FALSE(missing_void_handler);
  CHECK(missing_void_handler.error().category == scry::ErrorCategory::invalid_argument);

  const auto missing_ctx_handler =
      registry.add(make_bound_tool<scry::ToolCallContext>("unhandled_ctx"));
  REQUIRE_FALSE(missing_ctx_handler);
  CHECK(missing_ctx_handler.error().category == scry::ErrorCategory::invalid_argument);

  const auto empty_name = registry.add(make_bound_tool(""));
  REQUIRE_FALSE(empty_name);
  CHECK(empty_name.error().category == scry::ErrorCategory::invalid_argument);

  for (const std::string_view bad_schema : {"{", "[]"}) {
    const auto invalid_schema =
        registry.add(make_bound_tool("bad_schema", std::string{bad_schema}));
    REQUIRE_FALSE(invalid_schema);
    CHECK(invalid_schema.error().category == scry::ErrorCategory::invalid_argument);
  }

  std::vector<scrydantic::BoundTool<>> existing_dup_batch{};
  existing_dup_batch.push_back(make_bound_tool("fresh"));
  existing_dup_batch.push_back(make_bound_tool("water"));
  const auto existing_dup = registry.add(std::move(existing_dup_batch));
  REQUIRE_FALSE(existing_dup);
  CHECK(existing_dup.error().category == scry::ErrorCategory::invalid_argument);
  CHECK(registry.size() == before);
  CHECK_FALSE(registry.contains("fresh"));

  std::vector<scrydantic::BoundTool<>> intra_dup_batch{};
  intra_dup_batch.push_back(make_bound_tool("twin"));
  intra_dup_batch.push_back(make_bound_tool("twin"));
  const auto intra_dup = registry.add(std::move(intra_dup_batch));
  REQUIRE_FALSE(intra_dup);
  CHECK(intra_dup.error().category == scry::ErrorCategory::invalid_argument);
  CHECK(registry.size() == before);
  CHECK_FALSE(registry.contains("twin"));

  // A moved-from (inactive) registry rejects even an empty batch.
  scry::ToolRegistry moved_into = std::move(registry);
  const auto inactive = registry.add(std::vector<scrydantic::BoundTool<>>{});
  REQUIRE_FALSE(inactive);
  CHECK(inactive.error().category == scry::ErrorCategory::invalid_state);
  CHECK(moved_into.size() == before);
}

TEST_CASE("ToolRegistry::add empties a scrydantic::ToolSet into the registry") {
  scry::ToolRegistry registry;

  auto plain = scrydantic::ToolSet<>::make(scrydantic::bind<^^registration::garden>());
  REQUIRE(plain);
  REQUIRE(registry.add(std::move(*plain)));
  CHECK(plain->tools().empty());
  CHECK(registry.names() == std::vector<std::string>{"water"});
  check_call(registry, "water", R"({"bed":1})", "11.5");

  auto contextual = scrydantic::ToolSet<scry::ToolCallContext>::make(
      scrydantic::bind<^^registration::supplied, scry::ToolCallContext>());
  REQUIRE(contextual);
  REQUIRE(registry.add(std::move(*contextual)));
  CHECK(contextual->tools().empty());
  check_call(registry, "stamp", R"({"note":"set"})", R"("call-1:2:set")");

  // A set whose tools collide with the registry's registers none of them, and
  // is still left empty.
  const auto before = registry.size();
  auto colliding =
      scrydantic::ToolSet<>::make(scrydantic::bind<^^registration::garden>());
  REQUIRE(colliding);
  const auto duplicate = registry.add(std::move(*colliding));
  REQUIRE_FALSE(duplicate);
  CHECK(duplicate.error().category == scry::ErrorCategory::invalid_argument);
  CHECK(colliding->tools().empty());
  CHECK(registry.size() == before);
}

TEST_CASE("ToolRegistry::add of scrydantic::bind() on a null toolbox is a no-op") {
  scry::ToolRegistry registry;
  const std::shared_ptr<registration::Reader> missing{};

  // bind() binds no tools for a null pointer, so the batch is empty and its
  // registration succeeds without registering anything.
  REQUIRE(registry.add(scrydantic::bind(missing)));
  REQUIRE(registry.add(scrydantic::bind<scry::ToolCallContext>(missing)));
  CHECK(registry.empty());

  // add(std::shared_ptr<Toolbox>) is the form that rejects a null toolbox.
  const auto rejected = registry.add(missing);
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().category == scry::ErrorCategory::invalid_argument);
  CHECK(registry.empty());
}
