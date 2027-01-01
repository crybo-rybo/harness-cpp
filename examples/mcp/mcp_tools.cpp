// Opt-in example: discover and bind selected tools from an MCP server into
// harnesscpp::ToolRegistry alongside an ordinary local C++ tool.
//
// Modes:
//   ./harnesscpp_mcp_example            Offline scripted demo (in-process MCP server)
//   ./harnesscpp_mcp_example --stdio    Offline scripted demo (stdio MCP subprocess)
//   ./harnesscpp_mcp_example --schemas  Print the merged ToolRegistry JSON manifest
//   ./harnesscpp_mcp_example --live     Run against a local Ollama server
//   ./harnesscpp_mcp_example --serve    Run the embedded store MCP server over stdio

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <harnesscpp/harnesscpp.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#include <iostream>
#include <map>
#include <mcp/bind_tools.hpp>
#include <mcp/client.hpp>
#include <mcp/server.hpp>
#include <mcp/stdio.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

struct ItemRecord {
  std::string sku;
  std::string name;
  std::int32_t stock;
  double price_usd;
};

// A small MCP server toolbox. Only lookup_item and reserve_item are selected
// by the host's allowlist; purge_catalog stays hidden from the model.
class StoreToolbox {
public:
  StoreToolbox()
      : items_{
            {"LAMP-1", ItemRecord{"LAMP-1", "Brass Lamp", 4, 39.5}},
            {"ROPE-10", ItemRecord{"ROPE-10", "Hemp Rope (10m)", 12, 14.0}},
        } {}

  [[= schemacpp::tool{
      "Look up price and stock for a catalog SKU"}]] schemacpp::Result<ItemRecord>
      lookup_item([[= schemacpp::description{"Catalog SKU"}]] std::string sku) const {
    const std::scoped_lock lock{mutex_};
    const auto found = items_.find(sku);
    if (found == items_.end()) {
      return schemacpp::fail("unknown SKU: " + sku);
    }
    return found->second;
  }

  [[= schemacpp::tool{"Reserve units of a catalog SKU"}]] schemacpp::Result<std::string>
      reserve_item([[= schemacpp::description{"Catalog SKU"}]] std::string sku, [[
                     = schemacpp::description{"Units to reserve"},
                     = schemacpp::range{.min = 1, .max = 100}
                   ]] std::int32_t quantity) {
    const std::scoped_lock lock{mutex_};
    const auto found = items_.find(sku);
    if (found == items_.end()) {
      return schemacpp::fail("unknown SKU: " + sku);
    }
    if (quantity > found->second.stock) {
      return schemacpp::fail("only " + std::to_string(found->second.stock) +
                             " units in stock");
    }
    found->second.stock -= quantity;
    return "Reserved " + std::to_string(quantity) + " x " + found->second.name + " (" +
           std::to_string(found->second.stock) + " remaining)";
  }

  [[= schemacpp::tool{"Clear the entire catalog"}]] std::string purge_catalog() {
    const std::scoped_lock lock{mutex_};
    items_.clear();
    return "catalog cleared";
  }

private:
  mutable std::mutex mutex_;
  std::map<std::string, ItemRecord, std::less<>> items_;
};

// An ordinary local C++ tool mixed into the same ToolRegistry.
struct Quote {
  double subtotal_usd;
  double total_usd;
};

[[= schemacpp::tool{"Compute a local quote with a 10% loyalty discount"}]] Quote
    local_quote([[= schemacpp::description{"Unit price in USD"}]] double unit_price_usd,
                [[= schemacpp::range{.min = 1, .max = 100}]] std::int32_t quantity) {
  const double subtotal = unit_price_usd * static_cast<double>(quantity);
  return Quote{.subtotal_usd = subtotal, .total_usd = subtotal * 0.9};
}

[[nodiscard]] mcp::Server make_store_server(std::shared_ptr<StoreToolbox> store) {
  mcp::Server server{"store", "1.0.0"};
  server.add(std::move(store));
  return server;
}

[[nodiscard]] std::string resolve_self_executable(const char* const argv0) {
  std::error_code ec;
  if (const auto proc_exe = std::filesystem::read_symlink("/proc/self/exe", ec);
      !ec && !proc_exe.empty()) {
    return proc_exe.string();
  }
  const auto absolute = std::filesystem::absolute(argv0, ec);
  return ec ? std::string{argv0} : absolute.string();
}

// Discovery and registration depend only on an open std::shared_ptr<mcp::Client>,
// so in-process, stdio, and HTTP MCP clients share the exact same path.
[[nodiscard]] harnesscpp::Result<harnesscpp::ToolRegistry>
build_registry(std::shared_ptr<mcp::Client> client) {
  auto bound = mcp::bind_tools(
      std::move(client),
      mcp::BindToolsOptions{
          .prefix = "store__",
          .allowlist = std::vector<std::string>{"lookup_item", "reserve_item"},
          .call_options = {.timeout = std::chrono::seconds{5}},
      });
  if (!bound) {
    return std::unexpected(harnesscpp::Error{
        .category = harnesscpp::ErrorCategory::tool,
        .message = "mcp::bind_tools failed: " + bound.error().message,
    });
  }

  harnesscpp::ToolRegistry tools;
  if (const auto added = tools.add<^^local_quote>(); !added) {
    return std::unexpected(added.error());
  }
  if (const auto added = tools.add(std::move(*bound)); !added) {
    return std::unexpected(added.error());
  }
  return tools;
}

[[nodiscard]] int run_offline_demo(harnesscpp::ToolRegistry tools) {
  auto server = harnesscpp::testing::ScriptedServer::create();
  if (!server) {
    std::cerr << harnesscpp::describe(server.error()) << '\n';
    return 1;
  }

  // Round 1: look up LAMP-1 on MCP and compute a local quote in parallel.
  server->enqueue({
      .body_chunks = {harnesscpp::testing::anthropic_tool_stream({
          {.id = "call-1",
           .name = "store__lookup_item",
           .arguments = R"({"sku":"LAMP-1"})"},
          {.id = "call-2",
           .name = "local_quote",
           .arguments = R"({"unit_price_usd":39.5,"quantity":2})"},
      })},
  });
  // Round 2: ask to reserve 2 units (approved below).
  server->enqueue({
      .body_chunks = {harnesscpp::testing::anthropic_tool_stream({
          {.id = "call-3",
           .name = "store__reserve_item",
           .arguments = R"({"sku":"LAMP-1","quantity":2})"},
      })},
  });
  // Final reply.
  const std::string final_text =
      "Reserved 2 Brass Lamps for $71.10 after the 10% loyalty discount.";
  server->enqueue({
      .body_chunks = {harnesscpp::testing::anthropic_text_stream(final_text)},
  });

  auto harness = harnesscpp::Harness::create(
      {
          .base_url = server->url(),
          .api_key = "test-key",
          .model = "test-model",
      },
      std::move(tools));
  if (!harness) {
    std::cerr << harnesscpp::describe(harness.error()) << '\n';
    return 1;
  }

  auto conversation = harnesscpp::Conversation::create({
      .system_prompt =
          "Use store__ tools for catalog state and local_quote for pricing.",
  });
  const auto reply =
      harness->send_and_wait(conversation, "Quote and reserve 2 units of LAMP-1.");
  if (!reply) {
    std::cerr << harnesscpp::describe(reply.error()) << '\n';
    return 1;
  }

  const auto requests = server->requests();
  if (reply->tool_call_count != 3 || requests.size() != 3 ||
      !requests[1].body.contains("Brass Lamp") || !requests[1].body.contains("71.1") ||
      !requests[2].body.contains("Reserved 2 x Brass Lamp")) {
    std::cerr << "unexpected scripted MCP exchange\n";
    return 1;
  }

  std::cout << reply->text << '\n';
  return 0;
}

[[nodiscard]] int run_live_ollama(harnesscpp::ToolRegistry tools) {
  auto harness = harnesscpp::Harness::create(
      {
          .base_url = "http://127.0.0.1:11434/v1",
          .model = "qwen2.5:7b",
          .dialect = harnesscpp::ProviderDialect::openai_compatible,
      },
      std::move(tools));
  if (!harness) {
    std::cerr << harnesscpp::describe(harness.error()) << '\n';
    return 1;
  }

  auto conversation = harnesscpp::Conversation::create({
      .system_prompt =
          "Use store__lookup_item and local_quote to price LAMP-1 before reserving.",
  });
  const auto reply = harness->send_and_wait(
      conversation, "How much would 2 units of LAMP-1 cost with the loyalty discount?");
  if (!reply) {
    std::cerr << harnesscpp::describe(reply.error()) << '\n';
    return 1;
  }
  std::cout << reply->text << '\n';
  return 0;
}

} // namespace

int main(const int argc, char* argv[]) {
  bool use_stdio = false;
  bool print_schemas = false;
  bool live = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg{argv[i]};
    if (arg == "--serve") {
      const auto server = make_store_server(std::make_shared<StoreToolbox>());
      return mcp::serve_stdio(server);
    }
    if (arg == "--stdio") {
      use_stdio = true;
    } else if (arg == "--schemas") {
      print_schemas = true;
    } else if (arg == "--live") {
      live = true;
    } else {
      std::cerr
          << "usage: harnesscpp_mcp_example [--stdio] [--schemas|--live|--serve]\n";
      return 2;
    }
  }

  // Keep an in-process MCP server alive until after the Harness (and its tool
  // handlers) are destroyed.
  std::optional<mcp::Server> in_process_server;
  std::shared_ptr<mcp::Client> client;

  const mcp::ClientOptions client_options{
      .name = "harness-cpp-mcp-example",
      .version = "1.0.0",
      .timeout = std::chrono::seconds{10},
  };

  if (use_stdio) {
    auto opened = mcp::launch(
        mcp::Command{
            .command = resolve_self_executable(argv[0]),
            .arguments = {"--serve"},
            .stderr_output = mcp::Stderr::discard,
        },
        client_options);
    if (!opened) {
      std::cerr << "failed to launch stdio MCP server: " << opened.error().message
                << '\n';
      return 1;
    }
    client = std::make_shared<mcp::Client>(std::move(*opened));
  } else {
    in_process_server.emplace(make_store_server(std::make_shared<StoreToolbox>()));
    auto opened = mcp::connect(*in_process_server, client_options);
    if (!opened) {
      std::cerr << "failed to connect to in-process MCP server: "
                << opened.error().message << '\n';
      return 1;
    }
    client = std::make_shared<mcp::Client>(std::move(*opened));
  }

  auto tools = build_registry(std::move(client));
  if (!tools) {
    std::cerr << harnesscpp::describe(tools.error()) << '\n';
    return 1;
  }

  if (print_schemas) {
    const auto manifest = tools->to_json();
    if (!manifest) {
      std::cerr << harnesscpp::describe(manifest.error()) << '\n';
      return 1;
    }
    std::cout << manifest->text << '\n';
    return 0;
  }

  if (live) {
    return run_live_ollama(std::move(*tools));
  }
  return run_offline_demo(std::move(*tools));
}
