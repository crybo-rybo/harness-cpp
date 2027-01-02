#include <chrono>
#include <harness/harness.hpp>
#include <iostream>
#include <string>
#include <string_view>

using namespace std::chrono_literals;

int main(const int argc, char** argv) {
  if (argc < 3 || argc > 4) {
    return 2;
  }
  const std::string_view mode{argv[2]};
  const bool verify_default = mode == "verify";
  const bool insecure = mode == "insecure";
  const bool ca_bundle = mode == "ca_bundle";
  if (!verify_default && !insecure && !ca_bundle) {
    return 2;
  }
  if (ca_bundle && argc != 4) {
    return 2;
  }

  harness::AgentConfig config{
      .base_url = argv[1],
      .model = "tls-test-model",
      .dialect = harness::ProviderDialect::openai_compatible,
      .timeouts = {.connect = 5s, .idle = 5s, .transfer = 5s},
      .tls_verify_peer = !insecure,
      .ca_bundle_path = ca_bundle ? std::string{argv[3]} : std::string{},
  };

  auto agent = harness::Agent::create(std::move(config));
  if (!agent) {
    std::cerr << "Agent::create failed: " << harness::describe(agent.error()) << '\n';
    return 2;
  }

  const auto reply = agent->run("TLS check");
  if (verify_default) {
    if (reply || reply.error().category != harness::ErrorCategory::protocol ||
        !agent->messages().empty()) {
      std::cerr << "default TLS verification did not reject self-signed cert\n";
      return 1;
    }
    return 0;
  }
  if (!reply || reply->text != "TLS ok" || agent->messages().size() != 2) {
    std::cerr << mode << " mode failed: "
              << (reply ? reply->text : harness::describe(reply.error())) << '\n';
    return 1;
  }
  return 0;
}
