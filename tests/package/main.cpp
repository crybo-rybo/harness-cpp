#include <harnesscpp/harnesscpp.hpp>
#include <schemacpp/schemacpp.hpp>
#include <string>

#ifdef TESTING_SUPPORT
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>
#endif

namespace tools {
[[= schemacpp::tool{"Echo a label"}]] std::string echo(std::string label) {
  return label;
}
} // namespace tools

struct Answer {
  schemacpp::JsonObject metadata;
};

int main() {
  harnesscpp::ToolRegistry registry;
  if (!registry.add<^^tools>()) {
    return 1;
  }
  auto manifest = registry.to_json();
  if (!manifest || !schemacpp::JsonView::parse(*manifest)) {
    return 2;
  }
  auto bound = schemacpp::bind<^^tools>();
  auto echoed = bound.front().invoke(R"({"label":"ok"})");
  if (!echoed || echoed->text != R"("ok")") {
    return 3;
  }
  auto format = harnesscpp::response_format<Answer>();
  if (!format.validate(schemacpp::Json{.text = R"({"metadata":{"label":"ok"}})"}) ||
      format.validate(schemacpp::Json{.text = R"({"metadata":[]})"})) {
    return 4;
  }
  auto conversation = harnesscpp::Conversation::create();
  if (!conversation) {
    return 5;
  }
  auto document = conversation->to_json();
  if (!document || !harnesscpp::Conversation::from_json(*document)) {
    return 6;
  }
#ifdef TESTING_SUPPORT
  auto server = harnesscpp::testing::ScriptedServer::create();
  if (!server) {
    return 7;
  }
  server->enqueue({.body_chunks = {harnesscpp::testing::anthropic_text_stream("ok")}});
#endif
  return 0;
}
