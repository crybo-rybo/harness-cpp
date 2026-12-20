#include <array>
#include <cstddef>
#include <schemacpp/json.hpp>
#include <vector>

constexpr std::array hi{std::byte{'H'}, std::byte{'i'}};
static_assert(schemacpp::encode_base64(hi) == "SGk=");
static_assert(schemacpp::decode_base64("SGk=") == std::vector{hi[0], hi[1]});
static_assert(!schemacpp::decode_base64("SGl=")); // Non-zero pad bits.
