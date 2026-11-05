#include <ctime>
#include <array>
#include <charconv>
#include <algorithm>

#include <openssl/rand.h>

#include "signaling_cpp/core/text.h"

namespace media_server::signaling
{
namespace
{

bool hex_lower(char value) { return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f'); }

char lower(char value) { return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value; }

bool token_char(char value)
{
    if (value <= ' ' || value >= 127)
    {
        return false;
    }
    return std::string_view("()<>@,;:\\\"/[]?=").find(value) == std::string_view::npos;
}

void fill_random(unsigned char* data, std::size_t size)
{
    if (RAND_bytes(data, static_cast<int>(size)) != 1)
    {
        std::abort();
    }
}

}    // namespace

bool valid_digits(std::string_view value, std::size_t length)
{
    return value.size() == length && std::ranges::all_of(value, [](char digit) { return digit >= '0' && digit <= '9'; });
}

bool valid_stream_token(std::string_view value) { return value.size() == 64 && std::ranges::all_of(value, hex_lower); }

bool valid_uuid_v4(std::string_view value)
{
    if (value.size() != 36)
    {
        return false;
    }
    for (std::size_t index = 0; index < value.size(); ++index)
    {
        if (index == 8 || index == 13 || index == 18 || index == 23)
        {
            if (value[index] != '-')
            {
                return false;
            }
        }
        else if (!hex_lower(value[index]))
        {
            return false;
        }
    }
    return value[14] == '4' && (value[19] == '8' || value[19] == '9' || value[19] == 'a' || value[19] == 'b');
}

std::string random_hex(std::size_t bytes)
{
    static constexpr std::string_view digits = "0123456789abcdef";
    std::vector<unsigned char> random(bytes);
    fill_random(random.data(), random.size());
    std::string result;
    result.reserve(bytes * 2);
    for (const auto value : random)
    {
        result.push_back(digits[value >> 4U]);
        result.push_back(digits[value & 0x0FU]);
    }
    return result;
}

std::string new_stream_token() { return random_hex(32); }

std::string new_uuid_v4()
{
    std::array<unsigned char, 16> value{};
    fill_random(value.data(), value.size());
    value[6] = static_cast<unsigned char>((value[6] & 0x0FU) | 0x40U);
    value[8] = static_cast<unsigned char>((value[8] & 0x3FU) | 0x80U);
    static constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    for (std::size_t index = 0; index < value.size(); ++index)
    {
        if (index == 4 || index == 6 || index == 8 || index == 10)
        {
            result.push_back('-');
        }
        result.push_back(digits[value[index] >> 4U]);
        result.push_back(digits[value[index] & 0x0FU]);
    }
    return result;
}

std::uint32_t random_u32()
{
    std::array<unsigned char, 4> value{};
    fill_random(value.data(), value.size());
    return (static_cast<std::uint32_t>(value[0]) << 24U) | (static_cast<std::uint32_t>(value[1]) << 16U) |
           (static_cast<std::uint32_t>(value[2]) << 8U) | value[3];
}

std::string format_rfc3339(system_clock::time_point value)
{
    const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(value.time_since_epoch()).count();
    auto seconds = nanoseconds / 1000000000;
    auto fraction = nanoseconds % 1000000000;
    if (fraction < 0)
    {
        fraction += 1000000000;
        --seconds;
    }
    const auto time = static_cast<std::time_t>(seconds);
    std::tm local{};
    localtime_r(&time, &local);
    std::array<char, 64> buffer{};
    auto size = std::strftime(buffer.data(), buffer.size(), "%Y-%m-%dT%H:%M:%S", &local);
    std::string result(buffer.data(), size);
    if (fraction != 0)
    {
        std::array<char, 16> digits{};
        std::snprintf(digits.data(), digits.size(), ".%09lld", static_cast<long long>(fraction));
        std::string text(digits.data());
        while (text.back() == '0')
        {
            text.pop_back();
        }
        result += text;
    }
    const auto offset = local.tm_gmtoff;
    if (offset == 0)
    {
        result += 'Z';
        return result;
    }
    const auto absolute = offset < 0 ? -offset : offset;
    std::snprintf(buffer.data(), buffer.size(), "%c%02ld:%02ld", offset < 0 ? '-' : '+', absolute / 3600, (absolute % 3600) / 60);
    result += buffer.data();
    return result;
}

std::string format_http_date(system_clock::time_point value)
{
    const auto time = system_clock::to_time_t(value);
    std::tm utc{};
    gmtime_r(&time, &utc);
    std::array<char, 64> buffer{};
    const auto size = std::strftime(buffer.data(), buffer.size(), "%a, %d %b %Y %H:%M:%S GMT", &utc);
    return {buffer.data(), size};
}

std::optional<std::chrono::nanoseconds> parse_go_duration(std::string_view value)
{
    bool negative = false;
    if (!value.empty() && (value.front() == '-' || value.front() == '+'))
    {
        negative = value.front() == '-';
        value.remove_prefix(1);
    }
    if (value == "0")
    {
        return std::chrono::nanoseconds{0};
    }
    if (value.empty())
    {
        return std::nullopt;
    }
    long double total = 0;
    while (!value.empty())
    {
        std::size_t index = 0;
        long double number = 0;
        bool digits = false;
        while (index < value.size() && value[index] >= '0' && value[index] <= '9')
        {
            number = number * 10 + (value[index] - '0');
            ++index;
            digits = true;
        }
        if (index < value.size() && value[index] == '.')
        {
            ++index;
            long double scale = 0.1L;
            while (index < value.size() && value[index] >= '0' && value[index] <= '9')
            {
                number += (value[index] - '0') * scale;
                scale /= 10;
                ++index;
                digits = true;
            }
        }
        if (!digits)
        {
            return std::nullopt;
        }
        const auto unit_start = index;
        while (index < value.size() && !(value[index] >= '0' && value[index] <= '9') && value[index] != '.')
        {
            ++index;
        }
        const auto unit = value.substr(unit_start, index - unit_start);
        long double multiplier = 0;
        if (unit == "ns")
        {
            multiplier = 1;
        }
        else if (unit == "us" || unit == "\xC2\xB5s" || unit == "\xCE\xBCs")
        {
            multiplier = 1e3L;
        }
        else if (unit == "ms")
        {
            multiplier = 1e6L;
        }
        else if (unit == "s")
        {
            multiplier = 1e9L;
        }
        else if (unit == "m")
        {
            multiplier = 60e9L;
        }
        else if (unit == "h")
        {
            multiplier = 3600e9L;
        }
        else
        {
            return std::nullopt;
        }
        total += number * multiplier;
        if (total > 9.2233720368547758e18L)
        {
            return std::nullopt;
        }
        value.remove_prefix(index);
    }
    const auto nanoseconds = static_cast<std::int64_t>(total);
    return std::chrono::nanoseconds{negative ? -nanoseconds : nanoseconds};
}

std::string format_float(double value)
{
    std::array<char, 128> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value, std::chars_format::fixed);
    return {buffer.data(), converted.ptr};
}

std::string_view trim(std::string_view value)
{
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r' || value.front() == '\n'))
    {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' || value.back() == '\n'))
    {
        value.remove_suffix(1);
    }
    return value;
}

bool iequals(std::string_view left, std::string_view right)
{
    return left.size() == right.size() && std::ranges::equal(left, right, [](char a, char b) { return lower(a) == lower(b); });
}

bool istarts_with(std::string_view value, std::string_view prefix)
{
    return value.size() >= prefix.size() && iequals(value.substr(0, prefix.size()), prefix);
}

std::vector<std::string_view> split(std::string_view value, char separator)
{
    std::vector<std::string_view> result;
    while (true)
    {
        const auto position = value.find(separator);
        result.push_back(value.substr(0, position));
        if (position == std::string_view::npos)
        {
            return result;
        }
        value.remove_prefix(position + 1);
    }
}

std::vector<std::string_view> fields(std::string_view value)
{
    std::vector<std::string_view> result;
    std::size_t index = 0;
    while (index < value.size())
    {
        while (index < value.size() && (value[index] == ' ' || value[index] == '\t' || value[index] == '\r' || value[index] == '\n'))
        {
            ++index;
        }
        const auto start = index;
        while (index < value.size() && value[index] != ' ' && value[index] != '\t' && value[index] != '\r' && value[index] != '\n')
        {
            ++index;
        }
        if (index > start)
        {
            result.push_back(value.substr(start, index - start));
        }
    }
    return result;
}

std::vector<std::string_view> lines(std::string_view value)
{
    auto result = split(value, '\n');
    for (auto& line : result)
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.remove_suffix(1);
        }
    }
    return result;
}

std::optional<std::string> media_type(std::string_view content_type)
{
    const auto parts = split(content_type, ';');
    const auto type = trim(parts.front());
    if (type.empty() || !std::ranges::all_of(type, [](char value) { return token_char(value) || value == '/'; }) ||
        std::ranges::count(type, '/') != 1 || type.front() == '/' || type.back() == '/')
    {
        return std::nullopt;
    }
    for (std::size_t index = 1; index < parts.size(); ++index)
    {
        const auto parameter = trim(parts[index]);
        if (parameter.empty() && index + 1 == parts.size())
        {
            continue;
        }
        const auto equals = parameter.find('=');
        if (equals == std::string_view::npos || equals == 0 || !std::ranges::all_of(parameter.substr(0, equals), token_char))
        {
            return std::nullopt;
        }
    }
    std::string result(type);
    std::ranges::transform(result, result.begin(), lower);
    return result;
}

std::optional<std::uint64_t> parse_unsigned(std::string_view value, std::uint64_t maximum)
{
    std::uint64_t result = 0;
    const auto converted = std::from_chars(value.data(), value.data() + value.size(), result);
    if (value.empty() || converted.ec != std::errc{} || converted.ptr != value.data() + value.size() || result > maximum)
    {
        return std::nullopt;
    }
    return result;
}

}    // namespace media_server::signaling
