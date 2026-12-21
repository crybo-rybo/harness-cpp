#include "core/schemacpp.hpp"
#include "kernel/error.hpp"
#include "kernel/json_text.hpp"
#include "runtime/tool_registry_impl.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <schemacpp/codec.hpp>
#include <schemacpp/json.hpp>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace harnesscpp::detail {

const RegisteredTool* find_tool(const ToolSnapshot& tools,
                                const std::string_view name) noexcept {
  const auto found = std::ranges::find_if(
      tools, [name](const auto& entry) { return entry->definition.name == name; });
  return found == tools.end() ? nullptr : found->get();
}

} // namespace harnesscpp::detail

namespace harnesscpp {
namespace {

// The ToolRegistry::to_json() document, borrowed from the registered definitions.
struct ToolManifestEntry {
  std::string_view name;
  std::string_view description;
  const schemacpp::Json& input_schema;
};

struct ToolManifest {
  std::vector<ToolManifestEntry> tools;
  schemacpp::literal<1> version{};
};

[[nodiscard]] Error inactive_registry() {
  return detail::make_error(ErrorCategory::invalid_state, "ToolRegistry is not active");
}

[[nodiscard]] std::unexpected<Error> invalid(std::string message) {
  return std::unexpected(
      detail::make_error(ErrorCategory::invalid_argument, std::move(message)));
}

// The OpenAI request nests each tool schema four levels down
// (tools[].function.parameters), one level deeper than ToolRegistry::to_json()
// and Anthropic requests. Enforcing the strictest bound here rejects schemas
// that no request could encode while the caller can still fix them.
constexpr std::size_t max_tool_schema_depth = schemacpp::max_json_depth - 4;

// Checks one entry on its own and canonicalizes its schema in place.
[[nodiscard]] Status validate_entry(detail::RegisteredTool& entry) {
  if (entry.definition.name.empty()) {
    return invalid("tool name must not be empty");
  }
  if (!entry.handler) {
    return invalid("tool handler must not be empty");
  }
  auto schema = detail::parse_json_object(
      entry.definition.input_schema.text, ErrorCategory::invalid_argument,
      "tool input schema must be a valid JSON object");
  if (!schema) {
    return std::unexpected(std::move(schema.error()));
  }
  if (schema->depth() > max_tool_schema_depth) {
    return invalid("tool input schema nests arrays and objects too deeply");
  }
  entry.definition.input_schema = schema->to_json();
  return {};
}

// Lowers one pre-bound schemacpp tool into a RegisteredTool.
template <typename Context>
[[nodiscard]] detail::RegisteredTool
to_registered_tool(schemacpp::BoundTool<Context> tool) {
  return detail::RegisteredTool{
      .definition =
          ToolDefinition{
              .name = std::move(tool.name),
              .description = std::move(tool.description),
              .input_schema = std::move(tool.input_schema),
          },
      .handler = detail::adapt_handler(std::move(tool.invoke)),
  };
}

[[nodiscard]] Status add_entries(auto* const impl,
                                 std::span<detail::RegisteredTool> entries) {
  if (impl == nullptr) {
    return std::unexpected(inactive_registry());
  }
  return impl->add(entries);
}

template <typename Context>
[[nodiscard]] Status add_bound_tool(auto* const impl,
                                    schemacpp::BoundTool<Context> tool) {
  auto entry = to_registered_tool(std::move(tool));
  return add_entries(impl, std::span{&entry, 1});
}

template <typename Context>
[[nodiscard]] Status add_bound_tools(auto* const impl,
                                     std::vector<schemacpp::BoundTool<Context>> tools) {
  std::vector<detail::RegisteredTool> entries{};
  entries.reserve(tools.size());
  for (auto& tool : tools) {
    entries.push_back(to_registered_tool(std::move(tool)));
  }
  return add_entries(impl, entries);
}

} // namespace

Status ToolRegistry::Impl::add(std::span<detail::RegisteredTool> entries) {
  for (auto entry = entries.begin(); entry != entries.end(); ++entry) {
    if (auto valid = validate_entry(*entry); !valid) {
      return valid;
    }
    const auto& name = entry->definition.name;
    if (detail::find_tool(entries_, name) != nullptr) {
      return invalid("a tool named \"" + name + "\" is already registered");
    }
    if (std::any_of(entries.begin(), entry,
                    [&name](const detail::RegisteredTool& earlier) {
                      return earlier.definition.name == name;
                    })) {
      return invalid("a tool named \"" + name + "\" appears twice in one registration");
    }
  }

  // Everything that can allocate happens before the registry changes, so even an
  // allocation failure leaves no part of the batch registered.
  detail::ToolSnapshot added{};
  added.reserve(entries.size());
  for (auto& entry : entries) {
    added.push_back(std::make_shared<const detail::RegisteredTool>(std::move(entry)));
  }
  entries_.reserve(entries_.size() + added.size());
  std::ranges::move(added, std::back_inserter(entries_));
  return {};
}

detail::FrozenToolSnapshot ToolRegistry::Impl::snapshot() {
  // Tools are only ever added, and only from the app thread, so a frozen
  // snapshot with as many entries as the working list is still current. Any
  // rebuild is shared by every turn until the next registration.
  if (frozen_.entries && frozen_.entries->size() == entries_.size()) {
    return frozen_;
  }
  auto entries = std::make_shared<detail::ToolSnapshot>(entries_);
  auto schemas = std::make_shared<std::vector<ToolDefinition>>();
  schemas->reserve(entries->size());
  for (const auto& registration : *entries) {
    schemas->push_back(registration->definition);
  }
  frozen_ = detail::FrozenToolSnapshot{
      .entries = std::move(entries),
      .schemas = std::move(schemas),
  };
  return frozen_;
}

ToolRegistry::ToolRegistry() : impl_(std::make_unique<Impl>()) {}

ToolRegistry::~ToolRegistry() = default;
ToolRegistry::ToolRegistry(ToolRegistry&&) noexcept = default;
ToolRegistry& ToolRegistry::operator=(ToolRegistry&&) noexcept = default;

Status ToolRegistry::add_dynamic(ToolDefinition definition, ToolHandler handler) {
  detail::RegisteredTool entry{
      .definition = std::move(definition),
      .handler = detail::adapt_handler(std::move(handler)),
  };
  return add_entries(impl_.get(), std::span{&entry, 1});
}

Status ToolRegistry::add_dynamic(ToolDefinition definition,
                                 ContextualToolHandler handler) {
  detail::RegisteredTool entry{
      .definition = std::move(definition),
      .handler = detail::adapt_handler(std::move(handler)),
  };
  return add_entries(impl_.get(), std::span{&entry, 1});
}

Status ToolRegistry::add(schemacpp::BoundTool<>&& tool) {
  return add_bound_tool(impl_.get(), std::move(tool));
}

Status ToolRegistry::add(std::vector<schemacpp::BoundTool<>>&& tools) {
  return add_bound_tools(impl_.get(), std::move(tools));
}

Status ToolRegistry::add(schemacpp::ToolSet<>&& set) { return add(set.release()); }

Status ToolRegistry::add(schemacpp::BoundTool<ToolCallContext>&& tool) {
  return add_bound_tool(impl_.get(), std::move(tool));
}

Status ToolRegistry::add(std::vector<schemacpp::BoundTool<ToolCallContext>>&& tools) {
  return add_bound_tools(impl_.get(), std::move(tools));
}

Status ToolRegistry::add(schemacpp::ToolSet<ToolCallContext>&& set) {
  return add(set.release());
}

std::size_t ToolRegistry::size() const noexcept {
  return impl_ == nullptr ? 0 : impl_->entries().size();
}

bool ToolRegistry::empty() const noexcept { return size() == 0; }

bool ToolRegistry::contains(const std::string_view name) const noexcept {
  return impl_ != nullptr && detail::find_tool(impl_->entries(), name) != nullptr;
}

std::vector<std::string> ToolRegistry::names() const {
  std::vector<std::string> registered{};
  if (impl_ == nullptr) {
    return registered;
  }
  registered.reserve(impl_->entries().size());
  for (const auto& entry : impl_->entries()) {
    registered.push_back(entry->definition.name);
  }
  return registered;
}

Result<schemacpp::Json> ToolRegistry::to_json() const {
  if (impl_ == nullptr) {
    return std::unexpected(inactive_registry());
  }

  ToolManifest manifest{};
  manifest.tools.reserve(impl_->entries().size());
  for (const auto& entry : impl_->entries()) {
    const auto& definition = entry->definition;
    manifest.tools.push_back(ToolManifestEntry{
        .name = definition.name,
        .description = definition.description,
        .input_schema = definition.input_schema,
    });
  }
  // validate_entry canonicalizes every schema before registration. Verbatim
  // still checks JSON syntax and depth inside the manifest.
  auto encoded =
      schemacpp::encode(manifest, {.json = schemacpp::JsonSpelling::verbatim});
  if (!encoded) {
    return std::unexpected(detail::make_error(
        ErrorCategory::invalid_state,
        detail::describe_codec_failure("Tool manifest", encoded.error())));
  }
  return std::move(*encoded);
}

} // namespace harnesscpp

namespace harnesscpp::detail {

void ToolRegistryAccess::ensure_active(ToolRegistry& tools) {
  if (tools.impl_ == nullptr) {
    tools.impl_ = std::make_unique<ToolRegistry::Impl>();
  }
}

FrozenToolSnapshot ToolRegistryAccess::snapshot(ToolRegistry& tools) {
  ensure_active(tools);
  return tools.impl_->snapshot();
}

} // namespace harnesscpp::detail
