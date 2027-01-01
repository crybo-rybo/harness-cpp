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
#include <variant>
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

// Checks one entry on its own and compacts its schema in place.
[[nodiscard]] Status validate_entry(detail::RegisteredTool& entry) {
  if (entry.definition.name.empty()) {
    return invalid("tool name must not be empty");
  }
  if (!entry.handler && !entry.deferred_handler) {
    return invalid("tool handler must not be empty");
  }
  return detail::compact_schema(entry.definition.input_schema.text, "tool input schema")
      .transform([&entry](schemacpp::Json schema) {
        entry.definition.input_schema = std::move(schema);
      });
}

// Lowers one pre-bound schemacpp tool into a RegisteredTool.
template <typename Context>
[[nodiscard]] detail::RegisteredTool
to_registered_tool(schemacpp::BoundTool<Context> tool, const bool strict) {
  return detail::RegisteredTool{
      .definition =
          ToolDefinition{
              .name = std::move(tool.name),
              .description = std::move(tool.description),
              .input_schema = std::move(tool.input_schema),
              .strict = strict,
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

Status ToolRegistry::add_deferred_dynamic(ToolDefinition definition,
                                          DeferredToolHandler handler) {
  detail::DispatchedDeferredHandler adapted{};
  if (handler) {
    adapted = [inner = std::move(handler)](
                  const ToolCallContext&, const schemacpp::Json& input,
                  detail::DeferredReplySource& source) mutable -> std::optional<Error> {
      inner(input, ToolReply<schemacpp::Json>{source.make_handle()});
      return std::nullopt;
    };
  }
  return add_deferred_entry(std::move(definition), std::move(adapted));
}

Status ToolRegistry::add_deferred_dynamic(ToolDefinition definition,
                                          ContextualDeferredToolHandler handler) {
  detail::DispatchedDeferredHandler adapted{};
  if (handler) {
    adapted = [inner = std::move(handler)](
                  const ToolCallContext& context, const schemacpp::Json& input,
                  detail::DeferredReplySource& source) mutable -> std::optional<Error> {
      inner(context, input, ToolReply<schemacpp::Json>{source.make_handle()});
      return std::nullopt;
    };
  }
  return add_deferred_entry(std::move(definition), std::move(adapted));
}

Status ToolRegistry::add_deferred_entry(ToolDefinition definition,
                                        detail::DispatchedDeferredHandler handler) {
  detail::RegisteredTool entry{
      .definition = std::move(definition),
      .deferred_handler = std::move(handler),
  };
  return add_entries(impl_.get(), std::span{&entry, 1});
}

Status ToolRegistry::add_batch(std::vector<detail::PreBoundTool> batch,
                               const bool strict) {
  std::vector<detail::RegisteredTool> entries;
  entries.reserve(batch.size());
  for (auto& source : batch) {
    entries.push_back(std::visit(
        [strict](auto& tool) { return to_registered_tool(std::move(tool), strict); },
        source));
  }
  return add_entries(impl_.get(), entries);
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
  // validate_entry compacts every schema before registration. Verbatim still
  // checks JSON syntax and depth inside the manifest.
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

bool ToolRegistryAccess::active(const ToolRegistry& tools) noexcept {
  return tools.impl_ != nullptr;
}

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
