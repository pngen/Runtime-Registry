#pragma once
// Words and numbers as the programs take them: anything else is refused, and
// never read as something close to it.

#include <runtimeregistry/enums.hpp>
#include <runtimeregistry/error.hpp>

#include <charconv>
#include <cstdint>
#include <limits>
#include <string>
#include <system_error>
#include <vector>

namespace rr_apps {
using namespace runtimeregistry;

inline std::uint64_t number(const std::string& text, std::uint64_t max = std::numeric_limits<std::uint64_t>::max()) {
  std::uint64_t value = 0;
  const char* end = text.data() + text.size();
  const auto [stop, error] = std::from_chars(text.data(), end, value);
  if (error != std::errc{} || stop != end || value > max) throw RegistryError(ErrorKind::MALFORMED, "not a number in range: '" + text + "'");
  return value;
}

// An identity: 0 names nothing.
inline std::uint64_t identity(const std::string& text) {
  const std::uint64_t value = number(text);
  if (value == 0) throw RegistryError(ErrorKind::MALFORMED, "0 names nothing");
  return value;
}

// The value of an enumeration by its name; every enumeration ends with UNKNOWN.
template <typename E>
E word(const std::string& text) {
  for (int i = 0; i <= static_cast<int>(E::UNKNOWN); ++i)
    if (to_string(static_cast<E>(i)) == text) return static_cast<E>(i);
  throw RegistryError(ErrorKind::MALFORMED, "unknown word: '" + text + "'");
}

inline std::vector<std::string> split(const std::string& text, char separator) {
  std::vector<std::string> out(1);
  for (char c : text) {
    if (c == separator) out.emplace_back();
    else out.back().push_back(c);
  }
  return out;
}

}  // namespace rr_apps
