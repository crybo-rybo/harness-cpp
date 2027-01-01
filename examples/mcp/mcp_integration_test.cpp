// Check what actually went to the provider, including the results of each round.
#include <harnesscpp/testing/scripted_server.hpp>
#include <iostream>
#include <schemacpp/schemacpp.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct ResultBlock {
  std::string type;
  std::string tool_use_id;
  std::string content;
  bool is_error;

  bool operator==(const ResultBlock&) const = default;
};

bool check_results(const harnesscpp::testing::CapturedRequest& request,
                   const std::vector<ResultBlock>& expected) {
  const auto json = schemacpp::JsonView::parse(request.body);
  if (!json) {
    return false;
  }
  const auto messages = json->find("messages");
  if (!messages || messages->empty()) {
    return false;
  }
  const auto content =
      messages->at(messages->size() - 1).and_then([](const auto& last) {
        return last.find("content");
      });
  if (!content) {
    return false;
  }
  const auto results = schemacpp::decode<std::vector<ResultBlock>>(*content);
  if (!results || *results != expected) {
    std::cerr << "Unexpected tool results: " << content->source() << '\n';
    return false;
  }
  return true;
}

} // namespace

bool verify_exchange(
    const std::vector<harnesscpp::testing::CapturedRequest>& requests) {
  if (requests.size() != 4) {
    return false;
  }
  const auto initial = schemacpp::JsonView::parse(requests.front().body);
  if (!initial) {
    return false;
  }
  const auto field = [&](std::string_view pointer) {
    return initial->at_pointer(pointer).value_or(schemacpp::JsonView{});
  };
  // Exactly these three tools. The server also offers clear(), which stays private.
  if (field("/tools").size() != 3 || field("/tools/0/name").string() != "pickup" ||
      field("/tools/1/name").string() != "store__lookup" ||
      field("/tools/1/description").string() != "Read reservations for a product" ||
      field("/tools/1/input_schema/properties/sku/type").string() != "string" ||
      field("/tools/2/name").string() != "store__reserve" ||
      field("/tools/2/input_schema/properties/units/minimum").integer() != 1 ||
      field("/tools/2/input_schema/properties/units/maximum").integer() != 10) {
    std::cerr << "Unexpected tool contracts: " << requests.front().body << '\n';
    return false;
  }

  // The last lookup reads server state in either process. A dispatched refusal
  // would have reserved three lamps instead of one.
  const std::vector<ResultBlock> first{
      {"tool_result", "denied", R"({"error":"Only one lamp per request"})", true},
      {"tool_result", "local", "Front desk", false},
  };
  const std::vector<ResultBlock> second{
      {"tool_result", "approved", "Reserved", false},
  };
  const std::vector<ResultBlock> third{
      {"tool_result", "stock", R"({"reserved":1})", false},
      {"tool_result", "missing", R"({"error":"Unknown product"})", true},
  };
  return check_results(requests[1], first) && check_results(requests[2], second) &&
         check_results(requests[3], third);
}
