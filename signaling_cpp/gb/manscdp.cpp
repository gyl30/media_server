#include <iconv.h>

#include <cerrno>
#include <charconv>

#include "signaling_cpp/core/text.h"
#include "signaling_cpp/gb/manscdp.h"

namespace media_server::signaling
{
namespace
{

constexpr std::string_view xml_header = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";

std::optional<std::string> declared_encoding(std::string_view body)
{
    auto start = body;
    if (start.starts_with("\xEF\xBB\xBF"))
    {
        start.remove_prefix(3);
    }
    if (!start.starts_with("<?xml"))
    {
        return std::string();
    }
    const auto end = start.find("?>");
    if (end == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto declaration = start.substr(0, end);
    const auto key = declaration.find("encoding");
    if (key == std::string_view::npos)
    {
        return std::string();
    }
    auto rest = trim(declaration.substr(key + 8));
    if (!rest.starts_with('='))
    {
        return std::nullopt;
    }
    rest = trim(rest.substr(1));
    if (rest.empty() || (rest.front() != '"' && rest.front() != '\''))
    {
        return std::nullopt;
    }
    const auto quote = rest.front();
    const auto close = rest.find(quote, 1);
    if (close == std::string_view::npos)
    {
        return std::nullopt;
    }
    return std::string(rest.substr(1, close - 1));
}

std::optional<std::string> gbk_to_utf8(std::string_view input)
{
    const auto converter = iconv_open("UTF-8", "GBK");
    if (converter == reinterpret_cast<iconv_t>(-1))
    {
        return std::nullopt;
    }
    std::string output;
    output.resize(input.size() * 4 + 16);
    auto* in = const_cast<char*>(input.data());
    auto in_left = input.size();
    auto* out = output.data();
    auto out_left = output.size();
    while (in_left > 0)
    {
        if (iconv(converter, &in, &in_left, &out, &out_left) != static_cast<std::size_t>(-1))
        {
            continue;
        }
        if (errno == EILSEQ || errno == EINVAL)
        {
            if (out_left < 3)
            {
                break;
            }
            *out++ = '\xEF';
            *out++ = '\xBF';
            *out++ = '\xBD';
            out_left -= 3;
            ++in;
            --in_left;
            continue;
        }
        break;
    }
    iconv_close(converter);
    if (in_left != 0)
    {
        return std::nullopt;
    }
    output.resize(output.size() - out_left);
    return output;
}

bool valid_utf8(std::string_view value)
{
    std::size_t index = 0;
    while (index < value.size())
    {
        const auto byte = static_cast<unsigned char>(value[index]);
        std::size_t length = 0;
        if (byte < 0x80)
        {
            ++index;
            continue;
        }
        if ((byte & 0xE0U) == 0xC0U && byte >= 0xC2U)
        {
            length = 2;
        }
        else if ((byte & 0xF0U) == 0xE0U)
        {
            length = 3;
        }
        else if ((byte & 0xF8U) == 0xF0U && byte <= 0xF4U)
        {
            length = 4;
        }
        else
        {
            return false;
        }
        if (index + length > value.size())
        {
            return false;
        }
        for (std::size_t offset = 1; offset < length; ++offset)
        {
            if ((static_cast<unsigned char>(value[index + offset]) & 0xC0U) != 0x80U)
            {
                return false;
            }
        }
        index += length;
    }
    return true;
}

std::string node_text(pugi::xml_node node)
{
    std::string result;
    for (auto child = node.first_child(); child; child = child.next_sibling())
    {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata)
        {
            result += child.value();
        }
    }
    return result;
}

xml_int parse_integer(std::string_view text)
{
    const auto value = trim(text);
    if (value.empty())
    {
        return {true, 0};
    }
    std::int64_t number = 0;
    auto begin = value.data();
    if (*begin == '+')
    {
        ++begin;
    }
    const auto converted = std::from_chars(begin, value.data() + value.size(), number);
    if (converted.ec != std::errc{} || converted.ptr != value.data() + value.size() || begin == value.data() + value.size())
    {
        return {false, std::nullopt};
    }
    return {true, number};
}

}    // namespace

result<manscdp_document> decode_manscdp(std::string_view body)
{
    const auto encoding = declared_encoding(body);
    if (!encoding)
    {
        return fail(failure::invalid, "invalid XML declaration");
    }
    std::string text;
    if (encoding->empty() || iequals(*encoding, "utf-8"))
    {
        if (!valid_utf8(body))
        {
            return fail(failure::invalid, "invalid UTF-8");
        }
        text = std::string(body);
    }
    else if (iequals(*encoding, "gb2312") || iequals(*encoding, "gbk"))
    {
        auto converted = gbk_to_utf8(body);
        if (!converted)
        {
            return fail(failure::invalid, "invalid GBK content");
        }
        text = std::move(*converted);
    }
    else
    {
        return fail(failure::invalid, "unsupported XML charset " + *encoding);
    }
    manscdp_document document;
    document.document_ = std::make_shared<pugi::xml_document>();
    const auto parsed = document.document_->load_buffer(text.data(), text.size(), pugi::parse_default | pugi::parse_declaration, pugi::encoding_utf8);
    if (!parsed)
    {
        return fail(failure::invalid, parsed.description());
    }
    int elements = 0;
    for (auto child = document.document_->first_child(); child; child = child.next_sibling())
    {
        if (child.type() == pugi::node_element)
        {
            ++elements;
        }
        else if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata)
        {
            if (!trim(child.value()).empty())
            {
                return fail(failure::invalid, "unexpected XML content");
            }
        }
    }
    if (elements != 1)
    {
        return fail(failure::invalid, "unexpected XML content");
    }
    return document;
}

pugi::xml_node xml_last_child(pugi::xml_node parent, const char* name)
{
    pugi::xml_node result;
    for (auto child = parent.child(name); child; child = child.next_sibling(name))
    {
        result = child;
    }
    return result;
}

std::optional<std::string> xml_text(pugi::xml_node parent, const char* name)
{
    const auto child = xml_last_child(parent, name);
    if (!child)
    {
        return std::nullopt;
    }
    return node_text(child);
}

std::string xml_string(pugi::xml_node parent, const char* name) { return xml_text(parent, name).value_or(std::string()); }

xml_int xml_integer(pugi::xml_node parent, const char* name)
{
    const auto text = xml_text(parent, name);
    if (!text)
    {
        return {true, std::nullopt};
    }
    return parse_integer(*text);
}

xml_int xml_attribute_integer(pugi::xml_node node, const char* name)
{
    const auto attribute = node.attribute(name);
    if (!attribute)
    {
        return {true, std::nullopt};
    }
    return parse_integer(attribute.value());
}

std::string xml_escape(std::string_view value)
{
    std::string result;
    for (const auto character : value)
    {
        switch (character)
        {
            case '&':
                result += "&amp;";
                break;
            case '<':
                result += "&lt;";
                break;
            case '>':
                result += "&gt;";
                break;
            case '"':
                result += "&#34;";
                break;
            case '\'':
                result += "&#39;";
                break;
            case '\t':
                result += "&#x9;";
                break;
            case '\n':
                result += "&#xA;";
                break;
            case '\r':
                result += "&#xD;";
                break;
            default:
                result += character;
        }
    }
    return result;
}

std::string manscdp_query(std::string_view command,
                          std::int64_t sn,
                          std::string_view device_id,
                          std::string_view start_time,
                          std::string_view end_time,
                          std::string_view type)
{
    std::string body(xml_header);
    body +=
        "<Query><CmdType>" + xml_escape(command) + "</CmdType><SN>" + std::to_string(sn) + "</SN><DeviceID>" + xml_escape(device_id) + "</DeviceID>";
    if (!start_time.empty())
    {
        body += "<StartTime>" + xml_escape(start_time) + "</StartTime>";
    }
    if (!end_time.empty())
    {
        body += "<EndTime>" + xml_escape(end_time) + "</EndTime>";
    }
    if (!type.empty())
    {
        body += "<Type>" + xml_escape(type) + "</Type>";
    }
    body += "</Query>";
    return body;
}

std::string manscdp_ptz(std::int64_t sn, std::string_view device_id, std::string_view command)
{
    return std::string(xml_header) + "<Control><CmdType>DeviceControl</CmdType><SN>" + std::to_string(sn) + "</SN><DeviceID>" +
           xml_escape(device_id) + "</DeviceID><PTZCmd>" + xml_escape(command) +
           "</PTZCmd><Info><ControlPriority>5</ControlPriority></Info></Control>";
}

std::string manscdp_alarm_response(std::int64_t sn, std::string_view device_id)
{
    return std::string(xml_header) + "<Response><CmdType>Alarm</CmdType><SN>" + std::to_string(sn) + "</SN><DeviceID>" + xml_escape(device_id) +
           "</DeviceID><Result>OK</Result></Response>";
}

}    // namespace media_server::signaling
