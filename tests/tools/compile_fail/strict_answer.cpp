#include <cstdint>
#include <harnesscpp/harness.hpp>
#include <map>
#include <string>

struct Inventory {
  std::map<std::string, std::int32_t> counts;
};

harnesscpp::Result<harnesscpp::Turn> count(harnesscpp::Harness& harness,
                                           harnesscpp::Conversation& conversation) {
  return harness.send<Inventory, schemacpp::SchemaMode::strict>(conversation,
                                                                "Must not compile");
}
