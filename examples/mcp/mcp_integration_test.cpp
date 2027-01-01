// Offline integration test for MCP tool discovery, schema forwarding, mixed
// local + MCP dispatch, tool approval/refusal, and client lifetime across both
// an in-process MCP server and a real stdio subprocess (--serve).

#include <atomic>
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
#include <thread>
#include <utility>
#include <vector>

namespace {

struct ItemRecord {
  std::string sku;
  std::string name;
  std::int32_t stock;
  std::int32_t reservations;
  double price_usd;
};

// Real MCP server toolbox with three tools:
// - lookup_item: returns a structured object (structuredContent)
// - reserve_item: mutates state, returns plain text, can return a tool error
// - delete_catalog: intentionally omitted from the allowlist
class StoreToolbox {
public:
  StoreToolbox()
      : items_{
            {"LAMP-1", ItemRecord{"LAMP-1", "Brass Lamp", 5, 0, 40.0}},
            {"ROPE-10", ItemRecord{"ROPE-10", "Hemp Rope", 10, 0, 12.5}},
        } {}

  [[= schemacpp::tool{
      "Look up catalog item details and current stock"}]] schemacpp::Result<ItemRecord>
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
                     = schemacpp::range{.min = 1, .max = 50}
                   ]] std::int32_t quantity) {
    reserve_calls_.fetch_add(1, std::memory_order_relaxed);
    const std::scoped_lock lock{mutex_};
    const auto found = items_.find(sku);
    if (found == items_.end()) {
      return schemacpp::fail("unknown SKU: " + sku);
    }
    if (quantity > found->second.stock) {
      return schemacpp::fail("insufficient stock: only " +
                             std::to_string(found->second.stock) + " available");
    }
    found->second.stock -= quantity;
    found->second.reservations += quantity;
    return "reserved " + std::to_string(quantity) + " of " + found->second.sku +
           "; remaining=" + std::to_string(found->second.stock);
  }

  [[= schemacpp::tool{"Delete every item in the catalog"}]] std::string
      delete_catalog() {
    delete_calls_.fetch_add(1, std::memory_order_relaxed);
    const std::scoped_lock lock{mutex_};
    items_.clear();
    return "deleted";
  }

  [[nodiscard]] int reserve_calls() const noexcept {
    return reserve_calls_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] int delete_calls() const noexcept {
    return delete_calls_.load(std::memory_order_relaxed);
  }

private:
  mutable std::mutex mutex_;
  std::map<std::string, ItemRecord, std::less<>> items_;
  std::atomic<int> reserve_calls_{0};
  std::atomic<int> delete_calls_{0};
};

// Ordinary local tool mixed with MCP tools in the same ToolRegistry.
struct LocalQuote {
  double subtotal_usd;
  double total_usd;
};

[[= schemacpp::tool{"Compute a local quote with a loyalty discount"}]] LocalQuote
    local_quote([[= schemacpp::description{"Unit price in USD"}]] double unit_price_usd,
                [[= schemacpp::range{.min = 1, .max = 50}]] std::int32_t quantity) {
  const double subtotal = unit_price_usd * static_cast<double>(quantity);
  return LocalQuote{.subtotal_usd = subtotal, .total_usd = subtotal * 0.9};
}

// Wire-inspection structs for Anthropic requests captured by ScriptedServer.
struct[[= schemacpp::ignore_unknown]] SentTool {
  std::string name;
  std::string description;
  schemacpp::Json input_schema;
};

struct[[= schemacpp::ignore_unknown]] SentBlock {
  std::string type;
  std::optional<std::string> tool_use_id{};
  std::optional<std::string> content{};
  std::optional<bool> is_error{};
};

struct[[= schemacpp::ignore_unknown]] SentMessage {
  std::string role;
  std::vector<SentBlock> content;
};

struct[[= schemacpp::ignore_unknown]] SentRequest {
  std::vector<SentTool> tools;
  std::vector<SentMessage> messages;
};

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

bool check(const bool condition, const std::string_view label,
           const std::string_view detail) {
  if (!condition) {
    std::cerr << "FAIL [" << label << "]: " << detail << '\n';
    return false;
  }
  return true;
}

[[nodiscard]] const SentTool* find_tool(const std::vector<SentTool>& tools,
                                        const std::string_view name) {
  for (const auto& tool : tools) {
    if (tool.name == name) {
      return &tool;
    }
  }
  return nullptr;
}

[[nodiscard]] const SentBlock* find_tool_result(const SentRequest& request,
                                                const std::string_view call_id) {
  for (const auto& message : request.messages) {
    for (const auto& block : message.content) {
      if (block.type == "tool_result" && block.tool_use_id == call_id) {
        return &block;
      }
    }
  }
  return nullptr;
}

[[nodiscard]] std::optional<harnesscpp::Completion>
run_turn(harnesscpp::Harness& harness, harnesscpp::Conversation& conversation,
         std::string prompt, harnesscpp::TurnCallbacks callbacks,
         const std::string_view label) {
  std::optional<harnesscpp::Result<harnesscpp::Completion>> outcome;
  callbacks.on_finished = [&](harnesscpp::Result<harnesscpp::Completion> finished) {
    outcome.emplace(std::move(finished));
  };
  const auto turn = harness.send(conversation, std::move(prompt), std::move(callbacks));
  if (!check(static_cast<bool>(turn), label,
             turn ? "" : harnesscpp::describe(turn.error()))) {
    return std::nullopt;
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
  while (!outcome && std::chrono::steady_clock::now() < deadline) {
    static_cast<void>(harness.update());
    std::this_thread::yield();
  }
  static_cast<void>(harness.update());
  if (!check(outcome.has_value(), label, "turn timed out waiting for completion")) {
    return std::nullopt;
  }
  if (!check(static_cast<bool>(*outcome), label,
             *outcome ? "" : harnesscpp::describe(outcome->error()))) {
    return std::nullopt;
  }
  return std::move(**outcome);
}

// Runs the complete verification suite against any already-open mcp::Client
// (in-process or stdio subprocess), proving both transports share the same path.
[[nodiscard]] bool
verify_client_transport(const std::string_view label,
                        std::shared_ptr<mcp::Client> client,
                        const std::shared_ptr<StoreToolbox>& in_process_store) {
  // 1. Verify empty allowlist produces an empty batch and registers cleanly.
  {
    auto empty_batch = mcp::bind_tools(
        client, mcp::BindToolsOptions{
                    .prefix = "store__",
                    .allowlist = std::vector<std::string>{},
                    .call_options = {.timeout = std::chrono::seconds{5}},
                });
    if (!check(static_cast<bool>(empty_batch), label,
               empty_batch ? "" : empty_batch.error().message)) {
      return false;
    }
    if (!check(empty_batch->empty(), label,
               "empty allowlist should produce zero bound tools")) {
      return false;
    }
    harnesscpp::ToolRegistry empty_registry;
    if (!check(static_cast<bool>(empty_registry.add(std::move(*empty_batch))), label,
               "ToolRegistry::add should accept an empty batch")) {
      return false;
    }
    if (!check(empty_registry.empty(), label,
               "empty batch should leave ToolRegistry empty")) {
      return false;
    }
  }

  // 2. Discover and bind the selected, prefixed MCP tools using the shared client,
  //    then drop our own client reference to verify bound handlers keep it alive.
  auto bound = mcp::bind_tools(
      std::move(client),
      mcp::BindToolsOptions{
          .prefix = "store__",
          .allowlist = std::vector<std::string>{"lookup_item", "reserve_item"},
          .call_options = {.timeout = std::chrono::seconds{5}},
      });
  if (!check(static_cast<bool>(bound), label,
             bound ? "" : "mcp::bind_tools failed: " + bound.error().message)) {
    return false;
  }
  if (!check(bound->size() == 2, label, "expected 2 bound MCP tools from allowlist")) {
    return false;
  }

  harnesscpp::ToolRegistry tools;
  if (!check(static_cast<bool>(tools.add<^^local_quote>()), label,
             "failed to register local_quote")) {
    return false;
  }
  if (!check(static_cast<bool>(tools.add(std::move(*bound))), label,
             "failed to register MCP tool batch via ToolRegistry::add")) {
    return false;
  }
  // client is now null here; only the bound tool handlers inside ToolRegistry
  // keep the mcp::Client alive.

  auto server = harnesscpp::testing::ScriptedServer::create();
  if (!check(static_cast<bool>(server), label,
             server ? "" : harnesscpp::describe(server.error()))) {
    return false;
  }

  auto harness = harnesscpp::Harness::create(
      {
          .base_url = server->url(),
          .api_key = "test-key",
          .model = "test-model",
      },
      std::move(tools));
  if (!check(static_cast<bool>(harness), label,
             harness ? "" : harnesscpp::describe(harness.error()))) {
    return false;
  }
  auto conversation = harnesscpp::Conversation::create({
      .system_prompt = "Use store__ tools and local_quote.",
  });

  // 3. Turn 1:
  //    - Round 1 calls store__lookup_item (MCP structuredContent) + local_quote (local)
  //    - Round 2 calls store__reserve_item -> REFUSED by on_tool_request
  //    - Round 3 calls store__lookup_item again to confirm stock & reservations are
  //      unchanged (proving the denied MCP tool never ran on either transport)
  //    - Round 4 completes with text
  server->enqueue({
      .body_chunks = {harnesscpp::testing::anthropic_tool_stream({
          {.id = "t1-lookup",
           .name = "store__lookup_item",
           .arguments = R"({"sku":"LAMP-1"})"},
          {.id = "t1-quote",
           .name = "local_quote",
           .arguments = R"({"unit_price_usd":40.0,"quantity":2})"},
      })},
  });
  server->enqueue({
      .body_chunks = {harnesscpp::testing::anthropic_tool_stream({
          {.id = "t1-reserve-denied",
           .name = "store__reserve_item",
           .arguments = R"({"sku":"LAMP-1","quantity":2})"},
      })},
  });
  server->enqueue({
      .body_chunks = {harnesscpp::testing::anthropic_tool_stream({
          {.id = "t1-verify-unchanged",
           .name = "store__lookup_item",
           .arguments = R"({"sku":"LAMP-1"})"},
      })},
  });
  server->enqueue({
      .body_chunks = {harnesscpp::testing::anthropic_text_stream(
          "Quoted 2 lamps; reservation was refused and stock stayed at 5.")},
  });

  std::vector<std::string> requested_names;
  std::vector<harnesscpp::ToolCall> observed_turn1;
  constexpr std::string_view refusal_reason = "reservation requires operator approval";

  harnesscpp::TurnCallbacks turn1_callbacks{
      .on_tool_request = [&](const harnesscpp::ToolRequest& request)
          -> std::optional<harnesscpp::ToolRejection> {
        requested_names.emplace_back(request.context.tool_name);
        if (request.context.tool_name == "store__reserve_item") {
          return harnesscpp::ToolRejection{
              .model_message = std::string{refusal_reason},
          };
        }
        return std::nullopt;
      },
      .on_tool_call =
          [&](const harnesscpp::ToolCall& call) {
            observed_turn1.push_back(harnesscpp::ToolCall{
                .turn_id = call.turn_id,
                .id = call.id,
                .name = call.name,
                .arguments = call.arguments,
                .result = call.result,
                .is_error = call.is_error,
                .round = call.round,
                .index = call.index,
            });
          },
  };

  const auto turn1 = run_turn(*harness, conversation, "Quote and reserve 2 LAMP-1",
                              std::move(turn1_callbacks), label);
  if (!turn1) {
    return false;
  }

  if (!check(turn1->tool_call_count == 4, label, "expected 4 tool calls in turn 1") ||
      !check(turn1->rejected_tool_call_count == 1, label,
             "expected 1 rejected tool call in turn 1") ||
      !check(requested_names ==
                 std::vector<std::string>{"store__lookup_item", "local_quote",
                                          "store__reserve_item", "store__lookup_item"},
             label, "unexpected on_tool_request order in turn 1") ||
      !check(observed_turn1.size() == 4, label,
             "expected 4 on_tool_call observations in turn 1") ||
      !check(!observed_turn1[0].is_error && !observed_turn1[1].is_error &&
                 observed_turn1[2].is_error && !observed_turn1[3].is_error,
             label, "unexpected is_error flags in turn 1 observations")) {
    return false;
  }
  if (in_process_store != nullptr) {
    if (!check(in_process_store->reserve_calls() == 0, label,
               "denied in-process MCP tool must never execute") ||
        !check(in_process_store->delete_calls() == 0, label,
               "non-allowlisted MCP tool must never execute")) {
      return false;
    }
  }

  // Inspect the exact HTTP requests captured by ScriptedServer.
  const auto requests_after_turn1 = server->requests();
  if (!check(requests_after_turn1.size() == 4, label,
             "expected 4 HTTP requests for turn 1")) {
    return false;
  }

  // Verify outgoing tool schemas in request 0.
  const auto req0 =
      schemacpp::decode<SentRequest>(schemacpp::Json{requests_after_turn1[0].body});
  if (!check(static_cast<bool>(req0), label,
             req0 ? "" : "failed to decode request 0: " + req0.error().message)) {
    return false;
  }
  if (!check(req0->tools.size() == 3, label,
             "expected exactly 3 tools (1 local + 2 allowlisted MCP)")) {
    return false;
  }
  const auto* const local_def = find_tool(req0->tools, "local_quote");
  const auto* const lookup_def = find_tool(req0->tools, "store__lookup_item");
  const auto* const reserve_def = find_tool(req0->tools, "store__reserve_item");
  if (!check(local_def != nullptr, label, "missing local_quote in outgoing schemas") ||
      !check(lookup_def != nullptr, label,
             "missing store__lookup_item in outgoing schemas") ||
      !check(reserve_def != nullptr, label,
             "missing store__reserve_item in outgoing schemas") ||
      !check(find_tool(req0->tools, "lookup_item") == nullptr, label,
             "unprefixed lookup_item must not appear in outgoing schemas") ||
      !check(find_tool(req0->tools, "reserve_item") == nullptr, label,
             "unprefixed reserve_item must not appear in outgoing schemas") ||
      !check(find_tool(req0->tools, "delete_catalog") == nullptr &&
                 find_tool(req0->tools, "store__delete_catalog") == nullptr,
             label, "non-allowlisted delete_catalog must not appear")) {
    return false;
  }
  if (!check(lookup_def->description ==
                 "Look up catalog item details and current stock",
             label, "store__lookup_item description mismatch") ||
      !check(reserve_def->description == "Reserve units of a catalog SKU", label,
             "store__reserve_item description mismatch") ||
      !check(lookup_def->input_schema.text.contains(R"("sku")") &&
                 lookup_def->input_schema.text.contains("Catalog SKU"),
             label, "store__lookup_item input_schema missing sku metadata") ||
      !check(reserve_def->input_schema.text.contains(R"("quantity")") &&
                 reserve_def->input_schema.text.contains(R"("minimum":1)") &&
                 reserve_def->input_schema.text.contains(R"("maximum":50)"),
             label, "store__reserve_item input_schema missing range constraints")) {
    return false;
  }

  // Verify tool results in request 1 (structuredContent from MCP + local tool result).
  const auto req1 =
      schemacpp::decode<SentRequest>(schemacpp::Json{requests_after_turn1[1].body});
  if (!check(static_cast<bool>(req1), label, "failed to decode request 1")) {
    return false;
  }
  const auto* const lookup_result = find_tool_result(*req1, "t1-lookup");
  const auto* const quote_result = find_tool_result(*req1, "t1-quote");
  if (!check(lookup_result != nullptr && lookup_result->content.has_value() &&
                 !lookup_result->is_error.value_or(true),
             label, "missing successful MCP lookup_item result in request 1") ||
      !check(quote_result != nullptr && quote_result->content.has_value() &&
                 !quote_result->is_error.value_or(true),
             label, "missing successful local_quote result in request 1")) {
    return false;
  }
  const auto decoded_item =
      schemacpp::decode<ItemRecord>(schemacpp::Json{*lookup_result->content});
  if (!check(static_cast<bool>(decoded_item), label,
             "MCP structuredContent result should decode cleanly as ItemRecord") ||
      !check(decoded_item->sku == "LAMP-1" && decoded_item->name == "Brass Lamp" &&
                 decoded_item->stock == 5 && decoded_item->reservations == 0,
             label, "unexpected initial ItemRecord values")) {
    return false;
  }
  const auto decoded_quote =
      schemacpp::decode<LocalQuote>(schemacpp::Json{*quote_result->content});
  if (!check(static_cast<bool>(decoded_quote) && decoded_quote->subtotal_usd == 80.0 &&
                 decoded_quote->total_usd == 72.0,
             label, "unexpected local_quote result")) {
    return false;
  }

  // Verify refusal result in request 2.
  const auto req2 =
      schemacpp::decode<SentRequest>(schemacpp::Json{requests_after_turn1[2].body});
  if (!check(static_cast<bool>(req2), label, "failed to decode request 2")) {
    return false;
  }
  const auto* const denied_result = find_tool_result(*req2, "t1-reserve-denied");
  if (!check(denied_result != nullptr && denied_result->is_error.value_or(false) &&
                 denied_result->content.has_value() &&
                 denied_result->content->contains(refusal_reason),
             label,
             "refused MCP tool call must reach model with is_error and reason")) {
    return false;
  }

  // Verify round 3 lookup result in request 3: stock & reservations unchanged!
  const auto req3 =
      schemacpp::decode<SentRequest>(schemacpp::Json{requests_after_turn1[3].body});
  if (!check(static_cast<bool>(req3), label, "failed to decode request 3")) {
    return false;
  }
  const auto* const verify_result = find_tool_result(*req3, "t1-verify-unchanged");
  if (!check(verify_result != nullptr && verify_result->content.has_value(), label,
             "missing post-refusal verification lookup result")) {
    return false;
  }
  const auto unchanged_item =
      schemacpp::decode<ItemRecord>(schemacpp::Json{*verify_result->content});
  if (!check(static_cast<bool>(unchanged_item) && unchanged_item->stock == 5 &&
                 unchanged_item->reservations == 0,
             label,
             "denied reserve_item modified server state (should still be stock=5, "
             "reservations=0)")) {
    return false;
  }

  // 4. Turn 2: approve store__reserve_item, verify plain-text result + state mutation,
  //    then trigger an MCP tool error (quantity exceeds remaining stock) and verify
  //    it propagates as is_error without failing the turn.
  server->enqueue({
      .body_chunks = {harnesscpp::testing::anthropic_tool_stream({
          {.id = "t2-reserve-ok",
           .name = "store__reserve_item",
           .arguments = R"({"sku":"LAMP-1","quantity":2})"},
      })},
  });
  server->enqueue({
      .body_chunks = {harnesscpp::testing::anthropic_tool_stream({
          {.id = "t2-reserve-too-many",
           .name = "store__reserve_item",
           .arguments = R"({"sku":"LAMP-1","quantity":9})"},
          {.id = "t2-lookup-after",
           .name = "store__lookup_item",
           .arguments = R"({"sku":"LAMP-1"})"},
      })},
  });
  server->enqueue({
      .body_chunks = {harnesscpp::testing::anthropic_text_stream(
          "Reserved 2 units; 3 remain in stock.")},
  });

  int approved_reservations = 0;
  harnesscpp::TurnCallbacks turn2_callbacks{
      .on_tool_request = [&](const harnesscpp::ToolRequest& request)
          -> std::optional<harnesscpp::ToolRejection> {
        if (request.context.tool_name == "store__reserve_item") {
          ++approved_reservations;
        }
        return std::nullopt;
      },
  };

  const auto turn2 = run_turn(*harness, conversation, "Approved; reserve 2 LAMP-1 now",
                              std::move(turn2_callbacks), label);
  if (!turn2) {
    return false;
  }

  if (!check(approved_reservations == 2, label,
             "expected 2 approved store__reserve_item calls in turn 2") ||
      !check(turn2->rejected_tool_call_count == 0, label,
             "expected 0 rejections in turn 2")) {
    return false;
  }
  if (in_process_store != nullptr) {
    if (!check(in_process_store->reserve_calls() == 2, label,
               "approved in-process reserve_item calls should reach the server")) {
      return false;
    }
  }

  const auto all_requests = server->requests();
  if (!check(all_requests.size() == 7, label,
             "expected 7 total HTTP requests across both turns")) {
    return false;
  }

  const auto req5 =
      schemacpp::decode<SentRequest>(schemacpp::Json{all_requests[5].body});
  const auto req6 =
      schemacpp::decode<SentRequest>(schemacpp::Json{all_requests[6].body});
  if (!check(static_cast<bool>(req5) && static_cast<bool>(req6), label,
             "failed to decode turn 2 follow-up requests")) {
    return false;
  }

  const auto* const ok_result = find_tool_result(*req5, "t2-reserve-ok");
  if (!check(ok_result != nullptr && !ok_result->is_error.value_or(true) &&
                 ok_result->content == "reserved 2 of LAMP-1; remaining=3",
             label, "approved plain-text MCP reserve_item result mismatch")) {
    return false;
  }

  const auto* const tool_err_result = find_tool_result(*req6, "t2-reserve-too-many");
  if (!check(tool_err_result != nullptr && tool_err_result->is_error.value_or(false) &&
                 tool_err_result->content.has_value() &&
                 tool_err_result->content->contains(
                     "insufficient stock: only 3 available"),
             label, "MCP tool isError should propagate to the model as a tool error")) {
    return false;
  }

  const auto* const after_lookup = find_tool_result(*req6, "t2-lookup-after");
  if (!check(after_lookup != nullptr && after_lookup->content.has_value(), label,
             "missing final lookup result")) {
    return false;
  }
  const auto final_item =
      schemacpp::decode<ItemRecord>(schemacpp::Json{*after_lookup->content});
  if (!check(static_cast<bool>(final_item) && final_item->stock == 3 &&
                 final_item->reservations == 2,
             label,
             "server state should reflect exactly the 2 approved reserved units")) {
    return false;
  }

  std::cout << "PASS [" << label << "]\n";
  return true;
}

} // namespace

int main(const int argc, char* argv[]) {
  if (argc == 2 && std::string_view{argv[1]} == "--serve") {
    const auto server = make_store_server(std::make_shared<StoreToolbox>());
    return mcp::serve_stdio(server);
  }

  const mcp::ClientOptions client_options{
      .name = "harness-cpp-mcp-test",
      .version = "1.0.0",
      .timeout = std::chrono::seconds{10},
  };

  // Case 1: In-process MCP server over loopback channel.
  {
    const auto store = std::make_shared<StoreToolbox>();
    const auto mcp_server = make_store_server(store);
    auto opened = mcp::connect(mcp_server, client_options);
    if (!check(static_cast<bool>(opened), "in-process",
               opened ? "" : "mcp::connect failed: " + opened.error().message)) {
      return 1;
    }
    if (!verify_client_transport(
            "in-process", std::make_shared<mcp::Client>(std::move(*opened)), store)) {
      return 1;
    }
  }

  // Case 2: Local stdio MCP server subprocess (this same binary with --serve).
  {
    auto opened = mcp::launch(
        mcp::Command{
            .command = resolve_self_executable(argv[0]),
            .arguments = {"--serve"},
            .stderr_output = mcp::Stderr::discard,
        },
        client_options);
    if (!check(static_cast<bool>(opened), "stdio-subprocess",
               opened ? "" : "mcp::launch failed: " + opened.error().message)) {
      return 1;
    }
    if (!verify_client_transport("stdio-subprocess",
                                 std::make_shared<mcp::Client>(std::move(*opened)),
                                 nullptr)) {
      return 1;
    }
  }

  return 0;
}
