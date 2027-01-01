// Run a tool and get a typed reply using only a scripted server on loopback.
#include <cstddef>
#include <harnesscpp/harnesscpp.hpp>
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#include <iostream>
#include <string_view>
#include <utility>
#include <vector>

namespace batches {
using namespace schemacpp::annotations;

struct Batch {
  schemacpp::JsonObject metadata;
  schemacpp::JsonArray records;
};

struct Summary {
  schemacpp::JsonObject metadata;
  std::size_t count;
};

[[= tool{"Count records"}]] schemacpp::Result<Summary> summarize(Batch batch) {
  const auto records = schemacpp::JsonView::parse(batch.records.text);
  if (!records || !records->is_array()) {
    return schemacpp::fail("records must be a JSON array");
  }
  return Summary{.metadata = std::move(batch.metadata), .count = records->size()};
}

schemacpp::Status two_bytes(const std::vector<std::byte>& code) {
  if (code.size() != 2) {
    return schemacpp::fail("must decode to two bytes");
  }
  return {};
}

struct Receipt {
  std::size_t count;
  [[= check<&two_bytes>]] std::vector<std::byte> code;
};
} // namespace batches

int main() {
  // 1. Register the tool and inspect the input schema the model will see.
  harnesscpp::ToolRegistry tools;
  const auto added = tools.add<^^batches::summarize>();
  if (!added) {
    std::cerr << harnesscpp::describe(added.error()) << '\n';
    return 1;
  }
  const auto manifest = tools.to_json();
  if (!manifest) {
    std::cerr << harnesscpp::describe(manifest.error()) << '\n';
    return 1;
  }
  std::cout << manifest->text << '\n';

  // 2. Script a wrong container, the corrected call and the final answer.
  auto server = harnesscpp::testing::ScriptedServer::create();
  if (!server) {
    std::cerr << harnesscpp::describe(server.error()) << '\n';
    return 1;
  }
  const auto call = [&](std::string_view id, std::string_view name,
                        std::string_view arguments) {
    const auto stream = harnesscpp::testing::anthropic_tool_stream(
        {{.id = id, .name = name, .arguments = arguments}});
    server->enqueue({.body_chunks = {stream}});
  };
  call("a", "summarize", R"({"metadata":{"batch":"A7"},"records":{}})");
  call("b", "summarize",
       R"({"metadata":{"batch":"A7"},"records":[{"id":1},{"id":2}]})");
  call("c", "respond", R"({"count":2,"code":"T0s="})");

  // 3. ask runs both tool attempts before decoding the receipt.
  auto harness = harnesscpp::Harness::create(
      {.base_url = server->url(), .api_key = "test-key", .model = "test-model"},
      std::move(tools));
  if (!harness) {
    std::cerr << harnesscpp::describe(harness.error()) << '\n';
    return 1;
  }
  auto conversation = harnesscpp::Conversation::create();
  if (!conversation) {
    std::cerr << harnesscpp::describe(conversation.error()) << '\n';
    return 1;
  }
  const auto reply =
      harness->ask<batches::Receipt>(*conversation, "Summarize batch A7");
  if (!reply) {
    std::cerr << harnesscpp::describe(reply.error()) << '\n';
    return 1;
  }

  // 4. The server replies on cue. Check what the model actually received.
  const auto requests = server->requests();
  constexpr std::string_view rejection = "$.records must be an array";
  const auto summary =
      schemacpp::escape_json_string(R"({"count":2,"metadata":{"batch":"A7"}})");
  if (requests.size() != 3 || !requests[1].body.contains(rejection) ||
      !requests[2].body.contains(summary) || reply->value.count != 2 ||
      reply->value.code != std::vector{std::byte{'O'}, std::byte{'K'}}) {
    std::cerr << "Unexpected tool exchange or receipt\n";
    return 1;
  }
  std::cout << "First call rejected because " << rejection << ".\n"
            << "Corrected records to an array. Counted " << reply->value.count
            << " records and received " << reply->value.code.size()
            << " receipt bytes.\n";
}
