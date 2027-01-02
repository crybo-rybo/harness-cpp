#pragma once

#include "providers/provider.hpp"
#include "providers/shared.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <fstream>
#include <harnesscpp/config.hpp>
#include <iterator>
#include <memory>
#include <optional>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Provider golden fixtures and the helpers the provider suites share.
// HARNESSCPP_ANTHROPIC_FIXTURE_DIR and HARNESSCPP_OPENAI_FIXTURE_DIR are set by
// tests/provider/CMakeLists.txt. The payloads are hand-made from the public API
// references, not captures from a live service, and hold no credential. Before
// replacing one with a capture, redact its keys, cookies, and request, account,
// and message ids.
namespace harnesscpp::test_fixtures {

[[nodiscard]] inline std::string fixture(const std::string_view directory,
                                         const std::string_view name) {
  std::ifstream input{std::string{directory} + "/" + std::string{name}};
  REQUIRE(input.good());
  return {std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}

[[nodiscard]] inline std::string anthropic_fixture(const std::string_view name) {
  return fixture(HARNESSCPP_ANTHROPIC_FIXTURE_DIR, name);
}

[[nodiscard]] inline std::string openai_fixture(const std::string_view name) {
  return fixture(HARNESSCPP_OPENAI_FIXTURE_DIR, name);
}

[[nodiscard]] inline AgentConfig anthropic_config() {
  return AgentConfig{
      .base_url = "https://api.anthropic.test/",
      .api_key = "sanitized-test-key",
      .model = "claude-test",
      .dialect = ProviderDialect::anthropic,
  };
}

[[nodiscard]] inline AgentConfig
openai_config(std::string base_url = "https://api.openai.test/v1") {
  return AgentConfig{
      .base_url = std::move(base_url),
      .api_key = "sanitized-key",
      .model = "chat-model",
      .dialect = ProviderDialect::openai_compatible,
  };
}

[[nodiscard]] inline schemacpp::JsonView json_view(const std::string_view text) {
  auto view = schemacpp::JsonView::parse(schemacpp::Json{.text = std::string{text}});
  REQUIRE(view);
  return *view;
}

// Request fixtures assert JSON meaning. They deliberately do not promise
// byte-for-byte wire spelling or member order.
[[nodiscard]] inline std::string canonical(const std::string_view json) {
  return json_view(json).to_json().text;
}

// The string members named `field` of each element of the array at `name`.
[[nodiscard]] inline std::vector<std::string>
member_strings(const schemacpp::JsonView& owner, const std::string_view name,
               const std::string_view field) {
  const auto array = owner.find(name);
  REQUIRE(array);
  std::vector<std::string> values{};
  for (std::size_t index = 0; index < array->size(); ++index) {
    const auto value = array->at(index)->find(field);
    REQUIRE(value);
    REQUIRE(value->string());
    values.emplace_back(*value->string());
  }
  return values;
}

[[nodiscard]] inline std::unique_ptr<detail::ProviderAdapter> anthropic_adapter() {
  return detail::make_provider_adapter(ProviderDialect::anthropic);
}

[[nodiscard]] inline std::unique_ptr<detail::ProviderAdapter> openai_adapter() {
  return detail::make_provider_adapter(ProviderDialect::openai_compatible);
}

[[nodiscard]] inline std::string header(const detail::HttpRequest& request,
                                        const std::string_view name) {
  for (const auto& value : request.headers) {
    if (value.name == name) {
      return value.value;
    }
  }
  return {};
}

using StreamResult = Result<std::vector<detail::ProviderEvent>>;

// One stream event decoded into a fresh sink.
[[nodiscard]] inline StreamResult decode(const detail::ProviderAdapter& adapter,
                                         const std::string_view name,
                                         const std::string_view data,
                                         detail::ProviderDecodeState& state) {
  std::vector<detail::ProviderEvent> events{};
  if (auto status = adapter.parse_stream_event(name, data, state, events); !status) {
    return std::unexpected(std::move(status.error()));
  }
  return events;
}

inline void require_protocol(const StreamResult& result) {
  REQUIRE_FALSE(result);
  CHECK(result.error().category == ErrorCategory::protocol);
}

inline constexpr std::string_view anthropic_message_start =
    R"({"type":"message_start","message":{"type":"message","content":[],"stop_reason":null}})";

inline void start_anthropic_message(const detail::ProviderAdapter& adapter,
                                    detail::ProviderDecodeState& state) {
  REQUIRE(decode(adapter, "message_start", anthropic_message_start, state));
}

// Decodes one Anthropic content block through the ProviderAdapter stream seam,
// matching either an initial message_start block (`streaming_start = false`) or
// a content_block_start block (`streaming_start = true`).
[[nodiscard]] inline Result<std::optional<ContentBlock>>
anthropic_content_via_stream(const detail::ProviderAdapter& adapter,
                             const std::string_view block_json,
                             const bool streaming_start) {
  detail::ProviderDecodeState state;
  std::string event_name;
  std::string payload;
  if (streaming_start) {
    start_anthropic_message(adapter, state);
    event_name = "content_block_start";
    payload =
        std::string{R"({"type":"content_block_start","index":0,"content_block":)"} +
        std::string{block_json} + "}";
  } else {
    event_name = "message_start";
    payload =
        std::string{
            R"({"type":"message_start","message":{"type":"message","content":[)"} +
        std::string{block_json} + R"(],"stop_reason":null}})";
  }
  auto decoded = decode(adapter, event_name, payload, state);
  if (!decoded) {
    return std::unexpected(std::move(decoded.error()));
  }
  if (state.response.content.empty()) {
    return std::optional<ContentBlock>{};
  }
  return std::optional<ContentBlock>{std::move(state.response.content.front())};
}

} // namespace harnesscpp::test_fixtures
