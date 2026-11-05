#include <map>
#include <functional>

#include <ada.h>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/io_context.hpp>

#include "signaling_cpp/config.h"
#include "signaling_cpp/core/text.h"

namespace media_server::signaling
{
namespace
{

std::optional<std::pair<boost::asio::ip::address, std::uint16_t>> parse_address_port(std::string_view value)
{
    std::string_view host;
    std::string_view port;
    if (value.starts_with('['))
    {
        const auto close = value.find("]:");
        if (close == std::string_view::npos)
        {
            return std::nullopt;
        }
        host = value.substr(1, close - 1);
        port = value.substr(close + 2);
    }
    else
    {
        const auto colon = value.rfind(':');
        if (colon == std::string_view::npos || value.substr(0, colon).find(':') != std::string_view::npos)
        {
            return std::nullopt;
        }
        host = value.substr(0, colon);
        port = value.substr(colon + 1);
    }
    boost::system::error_code error;
    const auto address = boost::asio::ip::make_address(std::string(host), error);
    const auto number = parse_unsigned(port, 65535);
    if (error || !number || (port.size() > 1 && port.front() == '0'))
    {
        return std::nullopt;
    }
    if (address.is_v6() && !value.starts_with('['))
    {
        return std::nullopt;
    }
    return std::pair{address, static_cast<std::uint16_t>(*number)};
}

std::optional<std::pair<std::string, std::uint16_t>> split_host_port(std::string_view value)
{
    std::string_view host;
    std::string_view port;
    if (value.starts_with('['))
    {
        const auto close = value.find("]:");
        if (close == std::string_view::npos)
        {
            return std::nullopt;
        }
        host = value.substr(1, close - 1);
        port = value.substr(close + 2);
    }
    else
    {
        const auto colon = value.rfind(':');
        if (colon == std::string_view::npos || value.substr(0, colon).find(':') != std::string_view::npos)
        {
            return std::nullopt;
        }
        host = value.substr(0, colon);
        port = value.substr(colon + 1);
    }
    const auto number = parse_unsigned(port, 65535);
    if (!number)
    {
        return std::nullopt;
    }
    return std::pair{std::string(host), static_cast<std::uint16_t>(*number)};
}

bool plain_origin_path(std::string_view raw)
{
    const auto scheme_end = raw.find("://");
    if (scheme_end == std::string_view::npos)
    {
        return false;
    }
    const auto rest = raw.substr(scheme_end + 3);
    const auto slash = rest.find('/');
    return slash == std::string_view::npos || rest.substr(slash) == "/";
}

std::optional<std::chrono::nanoseconds> duration_value(const std::string& value) { return parse_go_duration(value); }

std::string strip_slash(std::string value)
{
    if (value.ends_with('/'))
    {
        value.pop_back();
    }
    return value;
}

}    // namespace

std::string media_server_config::host_port(std::uint16_t port) const
{
    boost::system::error_code error;
    const auto address = boost::asio::ip::make_address(media_ip, error);
    const auto host = !error && address.is_v6() ? "[" + media_ip + "]" : media_ip;
    return host + ":" + std::to_string(port);
}

std::string media_server_config::public_http_origin() const
{
    if (!http_origin.empty())
    {
        return http_origin;
    }
    return "http://" + host_port(http_port);
}

result<config> parse_config(const std::vector<std::string>& arguments)
{
    config cfg;
    std::string sip_advertise = "127.0.0.1:5060";
    std::string media_control_url = "http://127.0.0.1:8080";
    std::string media_ip = "127.0.0.1";
    std::string media_http_port = "8080";
    std::string media_rtmp_port = "1935";
    std::string media_rtsp_port = "8554";
    std::string register_expires = "1h0m0s";
    std::string heartbeat_timeout = "1m30s";
    std::string token_ttl = "1m0s";
    std::string media_request_timeout = "3s";
    std::string invite_timeout = "10s";
    std::string bye_timeout = "3s";
    std::map<std::string, std::string*, std::less<>> flags = {
        {"database", &cfg.database},
        {"sip-listen", &cfg.sip_listen_text},
        {"sip-advertise", &sip_advertise},
        {"http-listen", &cfg.http_listen_text},
        {"sip-id", &cfg.sip_id},
        {"sip-domain", &cfg.sip_domain},
        {"sip-password", &cfg.sip_password},
        {"register-expires", &register_expires},
        {"heartbeat-timeout", &heartbeat_timeout},
        {"media-control-url", &media_control_url},
        {"media-control-token", &cfg.media.control_token},
        {"media-ip", &media_ip},
        {"media-http-port", &media_http_port},
        {"media-http-origin", &cfg.media.http_origin},
        {"media-rtmp-port", &media_rtmp_port},
        {"media-rtsp-port", &media_rtsp_port},
        {"token-ttl", &token_ttl},
        {"media-request-timeout", &media_request_timeout},
        {"invite-timeout", &invite_timeout},
        {"bye-timeout", &bye_timeout},
    };
    for (std::size_t index = 0; index < arguments.size(); ++index)
    {
        std::string_view argument = arguments[index];
        if (argument == "--")
        {
            if (index + 1 < arguments.size())
            {
                return fail(failure::invalid, "unexpected argument \"" + arguments[index + 1] + "\"");
            }
            break;
        }
        if (!argument.starts_with('-') || argument == "-")
        {
            return fail(failure::invalid, "unexpected argument \"" + std::string(argument) + "\"");
        }
        argument.remove_prefix(argument.starts_with("--") ? 2 : 1);
        if (argument == "h" || argument == "help")
        {
            return fail(failure::invalid, "flag: help requested");
        }
        std::string name(argument);
        std::optional<std::string> value;
        if (const auto equals = name.find('='); equals != std::string::npos)
        {
            value = name.substr(equals + 1);
            name.resize(equals);
        }
        const auto flag = flags.find(name);
        if (flag == flags.end())
        {
            return fail(failure::invalid, "flag provided but not defined: -" + name);
        }
        if (!value)
        {
            if (index + 1 >= arguments.size())
            {
                return fail(failure::invalid, "flag needs an argument: -" + name);
            }
            value = arguments[++index];
        }
        *flag->second = *value;
    }

    if (cfg.database.empty())
    {
        return fail(failure::invalid, "invalid database path");
    }
    const auto sip_listen = parse_address_port(cfg.sip_listen_text);
    if (!sip_listen || sip_listen->first.is_unspecified() || sip_listen->second == 0)
    {
        return fail(failure::invalid, "invalid SIP listen address");
    }
    cfg.sip_listen = {sip_listen->first, sip_listen->second};
    const auto http_listen = parse_address_port(cfg.http_listen_text);
    if (!http_listen || http_listen->first.is_unspecified())
    {
        return fail(failure::invalid, "invalid HTTP listen address");
    }
    cfg.http_listen = {http_listen->first, http_listen->second};
    const auto advertise = split_host_port(sip_advertise);
    if (!advertise || advertise->first.empty() || advertise->second == 0)
    {
        return fail(failure::invalid, "invalid SIP advertise address");
    }
    {
        boost::asio::io_context resolver_context;
        boost::asio::ip::udp::resolver resolver(resolver_context);
        boost::system::error_code error;
        const auto resolved = resolver.resolve(advertise->first, std::to_string(advertise->second), error);
        if (error || resolved.empty() || resolved.begin()->endpoint().address().is_unspecified())
        {
            return fail(failure::invalid, "invalid SIP advertise address");
        }
    }
    cfg.sip_advertise_host = advertise->first;
    cfg.sip_advertise_port = advertise->second;
    if (!valid_digits(cfg.sip_id, 20))
    {
        return fail(failure::invalid, "invalid SIP platform ID");
    }
    if (!valid_digits(cfg.sip_domain, 10))
    {
        return fail(failure::invalid, "invalid SIP domain");
    }
    if (cfg.sip_password.empty())
    {
        return fail(failure::invalid, "SIP password is empty");
    }
    const auto parsed_register = duration_value(register_expires);
    const auto parsed_heartbeat = duration_value(heartbeat_timeout);
    const auto parsed_token = duration_value(token_ttl);
    const auto parsed_media = duration_value(media_request_timeout);
    const auto parsed_invite = duration_value(invite_timeout);
    const auto parsed_bye = duration_value(bye_timeout);
    if (!parsed_register || !parsed_heartbeat || !parsed_token || !parsed_media || !parsed_invite || !parsed_bye)
    {
        return fail(failure::invalid, "invalid duration value");
    }
    cfg.register_expires = *parsed_register;
    cfg.heartbeat_timeout = *parsed_heartbeat;
    cfg.token_ttl = *parsed_token;
    cfg.media_request_timeout = *parsed_media;
    cfg.invite_timeout = *parsed_invite;
    cfg.bye_timeout = *parsed_bye;
    if (cfg.register_expires.count() <= 0 || cfg.register_expires % std::chrono::seconds(1) != std::chrono::nanoseconds::zero())
    {
        return fail(failure::invalid, "invalid registration lifetime");
    }
    if (cfg.heartbeat_timeout.count() <= 0)
    {
        return fail(failure::invalid, "invalid heartbeat timeout");
    }

    const auto control = ada::parse<ada::url_aggregator>(media_control_url);
    if (!control || control->get_protocol() != "http:" || control->get_host().empty() || !control->get_username().empty() ||
        !control->get_password().empty() || media_control_url.find_first_of("?#@") != std::string::npos || !plain_origin_path(media_control_url))
    {
        return fail(failure::invalid, "invalid media control URL");
    }
    cfg.media.control_url = strip_slash(media_control_url);
    if (!cfg.media.http_origin.empty())
    {
        const auto& origin_text = cfg.media.http_origin;
        const auto origin = ada::parse<ada::url_aggregator>(origin_text);
        if (!origin || (origin->get_protocol() != "http:" && origin->get_protocol() != "https:") || origin->get_hostname().empty() ||
            !origin->get_username().empty() || !origin->get_password().empty() || origin_text.find_first_of("?#@") != std::string::npos ||
            !plain_origin_path(origin_text))
        {
            return fail(failure::invalid, "invalid media HTTP origin");
        }
        const auto authority_start = origin_text.find("://") + 3;
        const auto authority = std::string_view(origin_text).substr(authority_start, origin_text.find('/', authority_start) - authority_start);
        if (authority.ends_with(':'))
        {
            return fail(failure::invalid, "invalid media HTTP origin");
        }
        const auto closing = authority.rfind(']');
        const auto colon = authority.rfind(':');
        if (colon != std::string_view::npos && (closing == std::string_view::npos || colon > closing))
        {
            const auto port = parse_unsigned(authority.substr(colon + 1), 65535);
            if (!port || *port == 0)
            {
                return fail(failure::invalid, "invalid media HTTP port");
            }
        }
        cfg.media.http_origin = strip_slash(cfg.media.http_origin);
    }
    boost::system::error_code address_error;
    const auto media_address = boost::asio::ip::make_address(media_ip, address_error);
    if (address_error || media_address.is_unspecified())
    {
        return fail(failure::invalid, "invalid media IP");
    }
    cfg.media.media_ip = media_ip;
    const auto http_port = parse_unsigned(media_http_port, 65535);
    if (!http_port || *http_port == 0)
    {
        return fail(failure::invalid, "invalid media HTTP port");
    }
    cfg.media.http_port = static_cast<std::uint16_t>(*http_port);
    const auto rtmp_port = parse_unsigned(media_rtmp_port, 65535);
    const auto rtsp_port = parse_unsigned(media_rtsp_port, 65535);
    if (!rtmp_port || *rtmp_port == 0 || !rtsp_port || *rtsp_port == 0)
    {
        return fail(failure::invalid, "invalid media RTMP or RTSP port");
    }
    cfg.media.rtmp_port = static_cast<std::uint16_t>(*rtmp_port);
    cfg.media.rtsp_port = static_cast<std::uint16_t>(*rtsp_port);
    if (cfg.token_ttl.count() <= 0)
    {
        return fail(failure::invalid, "invalid token lifetime");
    }
    if (cfg.media_request_timeout.count() <= 0 || cfg.invite_timeout.count() <= 0 || cfg.bye_timeout.count() <= 0)
    {
        return fail(failure::invalid, "invalid live operation timeout");
    }
    return cfg;
}

}    // namespace media_server::signaling
