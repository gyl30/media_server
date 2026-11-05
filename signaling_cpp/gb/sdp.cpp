#include <array>
#include <vector>
#include <cstdio>
#include <optional>

#include <boost/asio/ip/address.hpp>

#include "signaling_cpp/core/text.h"
#include "signaling_cpp/gb/sdp.h"

namespace media_server::signaling
{
namespace
{

struct sdp_attribute
{
    std::string key;
    std::string value;
};

struct sdp_connection
{
    std::string network_type;
    std::string address_type;
    std::string address;
    bool has_suffix{};
};

struct sdp_media
{
    std::string media;
    std::int64_t port{};
    bool port_range{};
    std::vector<std::string> protos;
    std::vector<std::string> formats;
    std::optional<sdp_connection> connection;
    std::vector<sdp_attribute> attributes;

    [[nodiscard]] std::optional<std::string> attribute(std::string_view key) const
    {
        for (const auto& item : attributes)
        {
            if (item.key == key)
            {
                return item.value;
            }
        }
        return std::nullopt;
    }
};

struct sdp_description
{
    std::optional<sdp_connection> connection;
    std::vector<sdp_attribute> attributes;
    std::vector<sdp_media> media;

    [[nodiscard]] std::optional<std::string> attribute(std::string_view key) const
    {
        for (const auto& item : attributes)
        {
            if (item.key == key)
            {
                return item.value;
            }
        }
        return std::nullopt;
    }
};

std::optional<sdp_connection> parse_connection(std::string_view value)
{
    const auto parts = fields(value);
    if (parts.size() != 3)
    {
        return std::nullopt;
    }
    sdp_connection connection{std::string(parts[0]), std::string(parts[1]), std::string(parts[2]), false};
    if (const auto slash = connection.address.find('/'); slash != std::string::npos)
    {
        connection.has_suffix = true;
        connection.address.resize(slash);
    }
    return connection;
}

result<sdp_description> parse_sdp(std::string_view body)
{
    sdp_description description;
    bool seen_version = false;
    bool seen_origin = false;
    bool seen_session_name = false;
    bool seen_timing = false;
    for (const auto raw : lines(body))
    {
        const auto line = raw;
        if (line.empty())
        {
            continue;
        }
        if (line.size() < 2 || line[1] != '=')
        {
            return fail(failure::invalid, "invalid SDP line");
        }
        const auto type = line[0];
        const auto value = line.substr(2);
        if (!seen_version && type != 'v')
        {
            return fail(failure::invalid, "SDP must start with v=");
        }
        switch (type)
        {
            case 'v':
                if (seen_version || value != "0")
                {
                    return fail(failure::invalid, "invalid SDP version");
                }
                seen_version = true;
                break;
            case 'o':
                if (fields(value).size() != 6)
                {
                    return fail(failure::invalid, "invalid SDP origin");
                }
                seen_origin = true;
                break;
            case 's':
                seen_session_name = true;
                break;
            case 't':
                if (fields(value).size() != 2)
                {
                    return fail(failure::invalid, "invalid SDP timing");
                }
                seen_timing = true;
                break;
            case 'c':
            {
                auto connection = parse_connection(value);
                if (!connection)
                {
                    return fail(failure::invalid, "invalid SDP connection");
                }
                if (description.media.empty())
                {
                    description.connection = std::move(connection);
                }
                else
                {
                    description.media.back().connection = std::move(connection);
                }
                break;
            }
            case 'a':
            {
                sdp_attribute attribute;
                const auto colon = value.find(':');
                attribute.key = std::string(value.substr(0, colon));
                if (colon != std::string_view::npos)
                {
                    attribute.value = std::string(value.substr(colon + 1));
                }
                if (description.media.empty())
                {
                    description.attributes.push_back(std::move(attribute));
                }
                else
                {
                    description.media.back().attributes.push_back(std::move(attribute));
                }
                break;
            }
            case 'm':
            {
                const auto parts = fields(value);
                if (parts.size() < 4)
                {
                    return fail(failure::invalid, "invalid SDP media");
                }
                sdp_media media;
                media.media = std::string(parts[0]);
                auto port_text = parts[1];
                if (const auto slash = port_text.find('/'); slash != std::string_view::npos)
                {
                    media.port_range = true;
                    if (!parse_unsigned(port_text.substr(slash + 1), 65535))
                    {
                        return fail(failure::invalid, "invalid SDP media port");
                    }
                    port_text = port_text.substr(0, slash);
                }
                const auto port = parse_unsigned(port_text, 65535);
                if (!port)
                {
                    return fail(failure::invalid, "invalid SDP media port");
                }
                media.port = static_cast<std::int64_t>(*port);
                for (const auto proto : split(parts[2], '/'))
                {
                    media.protos.emplace_back(proto);
                }
                for (std::size_t index = 3; index < parts.size(); ++index)
                {
                    media.formats.emplace_back(parts[index]);
                }
                description.media.push_back(std::move(media));
                break;
            }
            case 'i':
            case 'u':
            case 'e':
            case 'p':
            case 'b':
            case 'r':
            case 'z':
            case 'k':
                break;
            default:
                return fail(failure::invalid, "unsupported SDP line");
        }
    }
    if (!seen_version || !seen_origin || !seen_session_name || !seen_timing)
    {
        return fail(failure::invalid, "incomplete SDP");
    }
    return description;
}

struct filtered_sdp
{
    std::string standard;
    std::optional<std::uint32_t> ssrc;
};

result<filtered_sdp> filter_gb_lines(std::string_view body, bool skip_uri)
{
    filtered_sdp result;
    for (const auto raw : lines(body))
    {
        const auto line = trim(raw);
        if (line.starts_with("y="))
        {
            if (result.ssrc)
            {
                return fail(failure::invalid, "duplicate SDP y field");
            }
            const auto value = parse_unsigned(line.substr(2), 0xFFFFFFFFULL);
            if (!value || *value == 0)
            {
                return fail(failure::invalid, "invalid GB28181 SDP y field");
            }
            result.ssrc = static_cast<std::uint32_t>(*value);
            continue;
        }
        if (line.starts_with("f=") || (skip_uri && line.starts_with("u=")) || line.empty())
        {
            continue;
        }
        result.standard += line;
        result.standard += "\r\n";
    }
    return result;
}

std::string join(const std::vector<std::string>& values, char separator)
{
    std::string result;
    for (const auto& value : values)
    {
        if (!result.empty())
        {
            result += separator;
        }
        result += value;
    }
    return result;
}

std::string ssrc_text(std::uint32_t ssrc)
{
    std::array<char, 16> buffer{};
    std::snprintf(buffer.data(), buffer.size(), "%010u", ssrc);
    return buffer.data();
}

}    // namespace

bool valid_download_speed(std::int64_t speed) { return speed == 1 || speed == 2 || speed == 4; }

result<std::string> build_gb_sdp(const live_sdp_parameters& parameters, std::int64_t start_time, std::int64_t end_time, gb_session session, int speed)
{
    if (session != gb_session::play && (start_time < 0 || end_time <= start_time))
    {
        return fail(failure::invalid, "invalid playback SDP time range");
    }
    if (session == gb_session::download && !valid_download_speed(speed))
    {
        return fail(failure::invalid, "invalid download speed");
    }
    boost::system::error_code error;
    const auto address = boost::asio::ip::make_address(parameters.media_ip, error);
    if (error || address.is_unspecified() || parameters.rtp_port == 0 || parameters.payload_type > 127 || parameters.ssrc == 0 ||
        !valid_digits(parameters.channel_id, 20))
    {
        return fail(failure::invalid, "invalid live SDP parameters");
    }
    const std::string address_type = address.is_v4() ? "IP4" : "IP6";
    const auto payload = std::to_string(parameters.payload_type);
    std::string session_name = "Play";
    if (session == gb_session::playback)
    {
        session_name = "Playback";
    }
    else if (session == gb_session::download)
    {
        session_name = "Download";
    }
    std::string body = "v=0\r\n";
    body += "o=" + parameters.channel_id + " 0 0 IN " + address_type + " " + parameters.media_ip + "\r\n";
    body += "s=" + session_name + "\r\n";
    if (session != gb_session::play)
    {
        body += "u=" + parameters.channel_id + ":0\r\n";
    }
    body += "c=IN " + address_type + " " + parameters.media_ip + "\r\n";
    body += session == gb_session::play ? std::string("t=0 0\r\n") : "t=" + std::to_string(start_time) + " " + std::to_string(end_time) + "\r\n";
    body += "m=video " + std::to_string(parameters.rtp_port) + (session == gb_session::play ? " RTP/AVP " : " TCP/RTP/AVP ") + payload + "\r\n";
    body += "a=recvonly\r\n";
    body += "a=rtpmap:" + payload + " PS/90000\r\n";
    if (session != gb_session::play)
    {
        body += "a=setup:passive\r\na=connection:new\r\n";
        if (session == gb_session::download)
        {
            body += "a=downloadspeed:" + std::to_string(speed) + "\r\n";
        }
    }
    body += "y=" + ssrc_text(parameters.ssrc) + "\r\nf=v/2/5/25/1/4000a/1/8/1\r\n";
    return body;
}

result<std::uint32_t> validate_gb_answer(std::string_view body, std::uint8_t payload_type, std::uint32_t requested_ssrc, bool playback)
{
    const auto filtered = filter_gb_lines(body, playback);
    if (!filtered)
    {
        return fail(filtered.error());
    }
    const auto description = parse_sdp(filtered->standard);
    if (!description)
    {
        return fail(description.error());
    }
    if (description->media.size() != 1)
    {
        return fail(failure::invalid, "invalid live SDP session");
    }
    const auto& media = description->media.front();
    const auto payload = std::to_string(payload_type);
    if (media.media != "video" || media.port <= 0 || join(media.protos, '/') != (playback ? "TCP/RTP/AVP" : "RTP/AVP") || media.formats.size() != 1 ||
        media.formats.front() != payload)
    {
        return fail(failure::invalid, "invalid live SDP media");
    }
    const auto rtpmap = media.attribute("rtpmap");
    if (!rtpmap || !iequals(*rtpmap, payload + " PS/90000"))
    {
        return fail(failure::invalid, "invalid live SDP payload mapping");
    }
    std::string direction;
    for (const auto* attributes : {&description->attributes, &media.attributes})
    {
        for (const auto& attribute : *attributes)
        {
            if (attribute.key == "sendonly" || attribute.key == "recvonly" || attribute.key == "sendrecv" || attribute.key == "inactive")
            {
                direction = attribute.key;
            }
        }
    }
    if (direction == "recvonly" || direction == "inactive")
    {
        return fail(failure::invalid, "device SDP does not send media");
    }
    if (playback)
    {
        auto setup = media.attribute("setup");
        auto connection = media.attribute("connection");
        if (!setup)
        {
            setup = description->attribute("setup");
        }
        if (!connection)
        {
            connection = description->attribute("connection");
        }
        if (setup.value_or("") != "active" || connection.value_or("") != "new")
        {
            return fail(failure::invalid, "invalid playback SDP TCP negotiation");
        }
    }
    return filtered->ssrc.value_or(requested_ssrc);
}

result<broadcast_peer> parse_broadcast_offer(std::string_view body, const boost::asio::ip::udp::endpoint& registered_source)
{
    if (!registered_source.address().is_v4())
    {
        return fail(failure::invalid, "invalid broadcast source");
    }
    const auto remote = registered_source.address().to_string();
    const auto filtered = filter_gb_lines(body, false);
    if (!filtered)
    {
        return fail(failure::invalid, "invalid broadcast SSRC");
    }
    const auto description = parse_sdp(filtered->standard);
    if (!description)
    {
        return fail(description.error());
    }
    if (description->media.size() != 1)
    {
        return fail(failure::invalid, "expected one broadcast audio section");
    }
    const auto& media = description->media.front();
    if (media.media != "audio" || join(media.protos, '/') != "RTP/AVP" || media.port <= 0 || media.port >= 65535 || media.port_range)
    {
        return fail(failure::invalid, "invalid broadcast media transport");
    }
    bool pcma = false;
    for (const auto& format : media.formats)
    {
        pcma = pcma || format == "8";
    }
    const auto& connection = media.connection ? media.connection : description->connection;
    if (!pcma || !connection || connection->network_type != "IN" || connection->address_type != "IP4" || connection->address != remote ||
        connection->has_suffix)
    {
        return fail(failure::invalid, "broadcast address or PCMA mismatch");
    }
    std::string direction = "sendrecv";
    for (const auto* attributes : {&description->attributes, &media.attributes})
    {
        for (const auto& attribute : *attributes)
        {
            if (attribute.key == "sendonly" || attribute.key == "recvonly" || attribute.key == "sendrecv" || attribute.key == "inactive")
            {
                direction = attribute.key;
            }
            else if (attribute.key == "rtpmap")
            {
                const auto parts = fields(attribute.value);
                if (parts.size() != 2 || (parts[0] == "8" && !iequals(parts[1], "PCMA/8000") && !iequals(parts[1], "PCMA/8000/1")))
                {
                    return fail(failure::invalid, "invalid PCMA payload mapping");
                }
            }
        }
    }
    if (direction != "recvonly")
    {
        return fail(failure::invalid, "broadcast receiver must be recvonly");
    }
    auto rtcp_port = media.port + 1;
    if (const auto rtcp = media.attribute("rtcp"))
    {
        const auto parts = fields(*rtcp);
        if (parts.size() != 1 && (parts.size() != 4 || parts[1] != "IN" || parts[2] != "IP4" || parts[3] != remote))
        {
            return fail(failure::invalid, "invalid broadcast RTCP address");
        }
        const auto parsed = parts.empty() ? std::nullopt : parse_unsigned(parts[0], 65535);
        if (!parsed || *parsed == 0 || static_cast<std::int64_t>(*parsed) == media.port)
        {
            return fail(failure::invalid, "invalid broadcast RTCP port");
        }
        rtcp_port = static_cast<std::int64_t>(*parsed);
    }
    auto ssrc = filtered->ssrc.value_or(0);
    while (ssrc == 0)
    {
        ssrc = random_u32();
    }
    const auto address = registered_source.address();
    return broadcast_peer{
        {boost::asio::ip::udp::endpoint(address, static_cast<std::uint16_t>(media.port)),
         boost::asio::ip::udp::endpoint(address, static_cast<std::uint16_t>(rtcp_port))},
        ssrc,
    };
}

std::string build_broadcast_answer(std::string_view source_id, const broadcast_endpoint& local, std::uint32_t ssrc)
{
    const auto address = local.rtp.address().to_string();
    return "v=0\r\no=" + std::string(source_id) + " 0 0 IN IP4 " + address + "\r\ns=Play\r\nc=IN IP4 " + address + "\r\nt=0 0\r\nm=audio " +
           std::to_string(local.rtp.port()) + " RTP/AVP 8\r\na=sendonly\r\na=rtpmap:8 PCMA/8000/1\r\na=rtcp:" + std::to_string(local.rtcp.port()) +
           " IN IP4 " + local.rtcp.address().to_string() + "\r\ny=" + ssrc_text(ssrc) + "\r\n";
}

}    // namespace media_server::signaling
