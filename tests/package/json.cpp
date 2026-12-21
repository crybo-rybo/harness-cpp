#include <array>
#include <cstddef>
#include <schemacpp/json.hpp>
#include <vector>

constexpr std::array hi{std::byte{'H'}, std::byte{'i'}};
static_assert(schemacpp::encode_base64(hi) == "SGk=");
static_assert(schemacpp::decode_base64("SGk=") == std::vector{hi[0], hi[1]});
static_assert(!schemacpp::decode_base64("SGl=")); // Non-zero pad bits.

int main() {
  const auto encoded = schemacpp::encode_base64(hi);
  const auto decoded = schemacpp::decode_base64(encoded);
  if (encoded != "SGk=" || !decoded || *decoded != std::vector{hi[0], hi[1]}) {
    return 1;
  }
  const auto view = schemacpp::JsonView::parse(R"({"data":"SGk="})");
  if (!view || !view->is_object()) {
    return 2;
  }
  const auto data = view->find("data");
  if (!data || data->string() != encoded) {
    return 3;
  }
  return 0;
}
