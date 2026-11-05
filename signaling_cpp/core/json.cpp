#include <array>
#include <cstdio>
#include <algorithm>

#include "signaling_cpp/core/json.h"

namespace media_server::signaling
{
namespace
{

std::size_t utf8_sequence(std::string_view text, std::size_t index)
{
    const auto byte = static_cast<unsigned char>(text[index]);
    std::size_t length = 0;
    std::uint32_t minimum = 0;
    if ((byte & 0xE0U) == 0xC0U)
    {
        length = 2;
        minimum = 0x80;
    }
    else if ((byte & 0xF0U) == 0xE0U)
    {
        length = 3;
        minimum = 0x800;
    }
    else if ((byte & 0xF8U) == 0xF0U)
    {
        length = 4;
        minimum = 0x10000;
    }
    else
    {
        return 0;
    }
    if (index + length > text.size())
    {
        return 0;
    }
    std::uint32_t code = byte & (0x7FU >> length);
    for (std::size_t offset = 1; offset < length; ++offset)
    {
        const auto next = static_cast<unsigned char>(text[index + offset]);
        if ((next & 0xC0U) != 0x80U)
        {
            return 0;
        }
        code = (code << 6U) | (next & 0x3FU);
    }
    if (code < minimum || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
    {
        return 0;
    }
    return length;
}

}    // namespace

std::string json_quote(std::string_view text)
{
    std::string result = "\"";
    std::size_t index = 0;
    while (index < text.size())
    {
        const auto byte = static_cast<unsigned char>(text[index]);
        if (byte < 0x80)
        {
            switch (byte)
            {
                case '"':
                    result += "\\\"";
                    break;
                case '\\':
                    result += "\\\\";
                    break;
                case '\n':
                    result += "\\n";
                    break;
                case '\r':
                    result += "\\r";
                    break;
                case '\t':
                    result += "\\t";
                    break;
                case '\b':
                    result += "\\b";
                    break;
                case '\f':
                    result += "\\f";
                    break;
                case '<':
                case '>':
                case '&':
                {
                    std::array<char, 8> buffer{};
                    std::snprintf(buffer.data(), buffer.size(), "\\u%04x", byte);
                    result += buffer.data();
                    break;
                }
                default:
                    if (byte < 0x20)
                    {
                        std::array<char, 8> buffer{};
                        std::snprintf(buffer.data(), buffer.size(), "\\u%04x", byte);
                        result += buffer.data();
                    }
                    else
                    {
                        result += static_cast<char>(byte);
                    }
            }
            ++index;
            continue;
        }
        const auto length = utf8_sequence(text, index);
        if (length == 0)
        {
            result += "\\ufffd";
            ++index;
            continue;
        }
        const auto sequence = text.substr(index, length);
        if (sequence == "\xE2\x80\xA8")
        {
            result += "\\u2028";
        }
        else if (sequence == "\xE2\x80\xA9")
        {
            result += "\\u2029";
        }
        else
        {
            result += sequence;
        }
        index += length;
    }
    result += '"';
    return result;
}

void json_writer::separate()
{
    if (after_key_)
    {
        after_key_ = false;
        return;
    }
    if (!first_.empty())
    {
        if (!first_.back())
        {
            text_ += ',';
        }
        first_.back() = false;
    }
}

json_writer& json_writer::begin_object()
{
    separate();
    text_ += '{';
    first_.push_back(true);
    return *this;
}

json_writer& json_writer::end_object()
{
    text_ += '}';
    first_.pop_back();
    return *this;
}

json_writer& json_writer::begin_array()
{
    separate();
    text_ += '[';
    first_.push_back(true);
    return *this;
}

json_writer& json_writer::end_array()
{
    text_ += ']';
    first_.pop_back();
    return *this;
}

json_writer& json_writer::key(std::string_view name)
{
    separate();
    text_ += json_quote(name);
    text_ += ':';
    after_key_ = true;
    return *this;
}

json_writer& json_writer::value(std::string_view text)
{
    separate();
    text_ += json_quote(text);
    return *this;
}

json_writer& json_writer::value(std::int64_t number)
{
    separate();
    text_ += std::to_string(number);
    return *this;
}

json_writer& json_writer::value(std::uint64_t number)
{
    separate();
    text_ += std::to_string(number);
    return *this;
}

json_writer& json_writer::value(bool flag)
{
    separate();
    text_ += flag ? "true" : "false";
    return *this;
}

json_writer& json_writer::null()
{
    separate();
    text_ += "null";
    return *this;
}

std::optional<json_object> json_object::parse(std::string_view body, std::initializer_list<std::string_view> allowed)
{
    json_object result;
    result.parser_ = std::make_shared<simdjson::dom::parser>();
    simdjson::dom::element element;
    if (result.parser_->parse(body.data(), body.size()).get(element) != simdjson::SUCCESS ||
        element.get_object().get(result.object_) != simdjson::SUCCESS)
    {
        return std::nullopt;
    }
    if (!result.only(allowed))
    {
        return std::nullopt;
    }
    return result;
}

bool json_object::only(std::initializer_list<std::string_view> allowed) const
{
    for (const auto field : object_)
    {
        if (std::find(allowed.begin(), allowed.end(), field.key) == allowed.end())
        {
            return false;
        }
    }
    return true;
}

std::vector<std::string> json_object::keys() const
{
    std::vector<std::string> result;
    for (const auto field : object_)
    {
        result.emplace_back(field.key);
    }
    return result;
}

bool json_object::has(std::string_view key) const { return object_.at_key(key).error() == simdjson::SUCCESS; }

json_field_state json_object::string(std::string_view key, std::string& output) const
{
    simdjson::dom::element element;
    if (object_.at_key(key).get(element) != simdjson::SUCCESS)
    {
        return json_field_state::missing;
    }
    if (element.is_null())
    {
        return json_field_state::null;
    }
    std::string_view value;
    if (element.get_string().get(value) != simdjson::SUCCESS)
    {
        return json_field_state::invalid;
    }
    output = std::string(value);
    return json_field_state::present;
}

json_field_state json_object::integer(std::string_view key, std::int64_t& output) const
{
    simdjson::dom::element element;
    if (object_.at_key(key).get(element) != simdjson::SUCCESS)
    {
        return json_field_state::missing;
    }
    if (element.is_null())
    {
        return json_field_state::null;
    }
    if (element.get_int64().get(output) != simdjson::SUCCESS)
    {
        return json_field_state::invalid;
    }
    return json_field_state::present;
}

json_field_state json_object::number(std::string_view key, double& output) const
{
    simdjson::dom::element element;
    if (object_.at_key(key).get(element) != simdjson::SUCCESS)
    {
        return json_field_state::missing;
    }
    if (element.is_null())
    {
        return json_field_state::null;
    }
    if (element.get_double().get(output) != simdjson::SUCCESS)
    {
        return json_field_state::invalid;
    }
    return json_field_state::present;
}

json_field_state json_object::object(std::string_view key, json_object& output) const
{
    simdjson::dom::element element;
    if (object_.at_key(key).get(element) != simdjson::SUCCESS)
    {
        return json_field_state::missing;
    }
    if (element.is_null())
    {
        return json_field_state::null;
    }
    output.parser_ = parser_;
    if (element.get_object().get(output.object_) != simdjson::SUCCESS)
    {
        return json_field_state::invalid;
    }
    return json_field_state::present;
}

}    // namespace media_server::signaling
