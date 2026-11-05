#ifndef SIGNALING_CPP_CORE_TEXT_H
#define SIGNALING_CPP_CORE_TEXT_H

#include <chrono>
#include <string>
#include <vector>
#include <cstdint>
#include <optional>
#include <string_view>

namespace media_server::signaling
{

using system_clock = std::chrono::system_clock;

[[nodiscard]] bool valid_digits(std::string_view value, std::size_t length);
[[nodiscard]] bool valid_stream_token(std::string_view value);
[[nodiscard]] bool valid_uuid_v4(std::string_view value);
[[nodiscard]] std::string new_stream_token();
[[nodiscard]] std::string new_uuid_v4();
[[nodiscard]] std::string random_hex(std::size_t bytes);
[[nodiscard]] std::uint32_t random_u32();

[[nodiscard]] std::string format_rfc3339(system_clock::time_point value);
[[nodiscard]] std::string format_http_date(system_clock::time_point value);
[[nodiscard]] std::optional<std::chrono::nanoseconds> parse_go_duration(std::string_view value);
[[nodiscard]] std::string format_float(double value);

[[nodiscard]] std::string_view trim(std::string_view value);
[[nodiscard]] bool iequals(std::string_view left, std::string_view right);
[[nodiscard]] bool istarts_with(std::string_view value, std::string_view prefix);
[[nodiscard]] std::vector<std::string_view> split(std::string_view value, char separator);
[[nodiscard]] std::vector<std::string_view> fields(std::string_view value);
[[nodiscard]] std::vector<std::string_view> lines(std::string_view value);
[[nodiscard]] std::optional<std::string> media_type(std::string_view content_type);
[[nodiscard]] std::optional<std::uint64_t> parse_unsigned(std::string_view value, std::uint64_t maximum);

}    // namespace media_server::signaling

#endif
