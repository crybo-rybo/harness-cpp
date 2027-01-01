#pragma once

#include <harnesscpp/error.hpp>
#include <harnesscpp/events.hpp>
#include <memory>
#include <optional>
#include <schemacpp/codec.hpp>
#include <schemacpp/decode_options.hpp>
#include <schemacpp/diagnostics.hpp>
#include <schemacpp/json.hpp>
#include <string>
#include <string_view>
#include <utility>

namespace harnesscpp {

namespace detail {

/// Reports a decode failure of a typed answer as harness-cpp reports a rejected answer:
/// ErrorCategory::invalid_argument, with schemacpp's host and model texts and
/// its structured issues.
[[nodiscard]] inline Error answer_error(schemacpp::Error error) {
  auto reported = tool_error(std::move(error));
  reported.category = ErrorCategory::invalid_argument;
  return reported;
}

} // namespace detail

/// Builds the response format a typed turn asks for: the model answers with an
/// `Answer`.
///
/// The response tool is named `respond` and carries harness-cpp's default description,
/// its input schema is schemacpp::input_schema_v<Answer, Mode>, and its validator
/// decodes each candidate answer with schemacpp::decode<Answer>() under
/// `options` (strict by default; `options` never changes the generated schema). A
/// rejected answer is an ErrorCategory::invalid_argument error whose
/// model_message names each JSON path at fault and what the schema, a constraint,
/// or a validator (schemacpp::check or schemacpp::validator) required there,
/// exactly as a reflected tool-argument failure does, so the model can correct
/// itself. Its `issues` list
/// the same problems as data. Harness::send<Answer>() and Harness::ask<Answer>() use
/// this; call it directly to rename the response tool or reword its description before
/// passing it to Harness::send_structured(). Completion::structured is the answer as
/// the model sent it, so a host that decodes it itself under coercing options must
/// decode with the same options.
///
/// The template is unconstrained so that a rejected type fails with a diagnostic
/// naming the offending member and the reason; schemacpp::ToolArguments is the
/// SFINAE-friendly form of the same check.
/// @tparam Answer Complete reflected answer aggregate satisfying
/// schemacpp::ToolArguments, since a provider's tool input is always a JSON
/// object.
/// @tparam Mode Use compact to share repeated object schemas in local $defs, or strict
/// to set ResponseFormat::strict and have Claude or OpenAI enforce the schema.
/// @param options What answer decoding accepts beyond strict rules; strict by
/// default. Does not change the generated schema.
/// @return The response format.
template <typename Answer, schemacpp::SchemaMode Mode = schemacpp::SchemaMode::standard>
[[nodiscard]] ResponseFormat response_format(schemacpp::DecodeOptions options = {});

namespace detail {

/// The answer a typed turn's validator accepted, beside the JSON it was decoded
/// from. Harness::ask<Answer>() and Harness::send<Answer>() report it rather than
/// decoding the answer again: a second decode would run the Answer's
/// schemacpp::check and schemacpp::validator checks a second time, and one that
/// reads host state could refuse an answer the turn has already committed.
template <typename Answer> struct AcceptedAnswer {
  schemacpp::Json json;
  Answer value;
};

/// response_format<Answer>(), keeping each answer its validator accepts in
/// `accepted` when that is not null. The validator runs on the host thread that
/// pumps the turn, so the slot needs no lock.
template <typename Answer, schemacpp::SchemaMode Mode>
[[nodiscard]] ResponseFormat
keeping_response_format(std::shared_ptr<std::optional<AcceptedAnswer<Answer>>> accepted,
                        schemacpp::DecodeOptions options = {}) {
  return ResponseFormat{
      .schema =
          schemacpp::Json{.text = std::string{schemacpp::input_schema_v<Answer, Mode>}},
      .validate = [accepted = std::move(accepted),
                   options](const schemacpp::Json& answer) -> Status {
        auto decoded = schemacpp::decode<Answer>(answer, options);
        if (!decoded) {
          return std::unexpected(answer_error(std::move(decoded.error())));
        }
        if (accepted != nullptr) {
          accepted->emplace(
              AcceptedAnswer<Answer>{.json = answer, .value = std::move(*decoded)});
        }
        return {};
      },
      .strict = Mode == schemacpp::SchemaMode::strict,
  };
}

/// What a typed turn reports to the host: the answer beside its completion.
///
/// `accepted` is the slot that keeping_response_format<Answer>() filled for this
/// turn. Its value is used when it is the answer the completion carries, which it
/// always is for a turn that completed; otherwise the answer is decoded from
/// Completion::structured under `options`.
template <typename Answer>
[[nodiscard]] Result<Answered<Answer>>
answered(Result<Completion> completion, std::optional<AcceptedAnswer<Answer>>& accepted,
         schemacpp::DecodeOptions options = {}) {
  if (!completion) {
    return std::unexpected(std::move(completion.error()));
  }
  if (!completion->structured) {
    return std::unexpected(Error{
        .category = ErrorCategory::invalid_state,
        .message = "a typed turn completed without an answer",
    });
  }
  if (accepted && accepted->json.text == completion->structured->text) {
    return Answered<Answer>{
        .value = std::move(accepted->value),
        .completion = std::move(*completion),
    };
  }
  auto value = schemacpp::decode<Answer>(*completion->structured, options);
  if (!value) {
    return std::unexpected(answer_error(std::move(value.error())));
  }
  return Answered<Answer>{
      .value = std::move(*value),
      .completion = std::move(*completion),
  };
}

} // namespace detail

template <typename Answer, schemacpp::SchemaMode Mode>
ResponseFormat response_format(schemacpp::DecodeOptions options) {
  constexpr std::string_view problem = schemacpp::tool_arguments_diagnostic<Answer>();
  static_assert(problem.empty(), problem);
  if constexpr (!problem.empty()) {
    return {};
  } else {
    return detail::keeping_response_format<Answer, Mode>(nullptr, options);
  }
}

} // namespace harnesscpp
