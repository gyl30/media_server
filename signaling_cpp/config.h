#ifndef SIGNALING_CPP_CONFIG_H
#define SIGNALING_CPP_CONFIG_H

#include <chrono>
#include <string>
#include <vector>
#include <cstdint>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ip/udp.hpp>

#include "signaling_cpp/core/error.h"

namespace media_server::signaling
{

struct media_server_config
{
    std::string control_url;
    std::string control_token;
    std::string media_ip;
    std::string http_origin;
    std::uint16_t http_port{8080};
    std::uint16_t rtmp_port{1935};
    std::uint16_t rtsp_port{8554};

    [[nodiscard]] std::string public_http_origin() const;
    [[nodiscard]] std::string host_port(std::uint16_t port) const;
};

struct config
{
    std::string database{"signaling.db"};
    boost::asio::ip::udp::endpoint sip_listen;
    std::string sip_listen_text{"127.0.0.1:5060"};
    std::string sip_advertise_host;
    std::uint16_t sip_advertise_port{};
    boost::asio::ip::tcp::endpoint http_listen;
    std::string http_listen_text{"127.0.0.1:9090"};
    std::string sip_id{"34020000002000000001"};
    std::string sip_domain{"3402000000"};
    std::string sip_password{"12345678"};
    std::chrono::nanoseconds register_expires{std::chrono::hours(1)};
    std::chrono::nanoseconds heartbeat_timeout{std::chrono::seconds(90)};
    media_server_config media;
    std::chrono::nanoseconds media_request_timeout{std::chrono::seconds(3)};
    std::chrono::nanoseconds invite_timeout{std::chrono::seconds(10)};
    std::chrono::nanoseconds bye_timeout{std::chrono::seconds(3)};
    std::chrono::nanoseconds token_ttl{std::chrono::seconds(60)};
};

result<config> parse_config(const std::vector<std::string>& arguments);

}    // namespace media_server::signaling

#endif
