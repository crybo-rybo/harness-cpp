#include <harnesscpp/harness.hpp>

harnesscpp::Result<harnesscpp::Turn> count(harnesscpp::Harness& harness,
                                           harnesscpp::Conversation& conversation) {
  return harness.send<int>(conversation, "Must not compile");
}
