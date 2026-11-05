#ifndef SIGNALING_CPP_GB_SDP_H
#define SIGNALING_CPP_GB_SDP_H

#include <string>
#include <cstdint>
#include <string_view>

#include <boost/asio/ip/udp.hpp>

#include "signaling_cpp/core/error.h"

namespace media_server::signaling
{

enum class gb_session
{
    play,
    playback,
    download,
};

struct live_sdp_parameters
{
    std::string channel_id;
    std::string media_ip;
    std::uint16_t rtp_port{};
    std::uint8_t payload_type{};
    std::uint32_t ssrc{};
};

struct broadcast_endpoint
{
    boost::asio::ip::udp::endpoint rtp;
    boost::asio::ip::udp::endpoint rtcp;
};

struct broadcast_peer
{
    broadcast_endpoint endpoint;
    std::uint32_t ssrc{};
};

[[nodiscard]] bool valid_download_speed(std::int64_t speed);
result<std::string> build_gb_sdp(
    const live_sdp_parameters& parameters, std::int64_t start_time, std::int64_t end_time, gb_session session, int speed);
result<std::uint32_t> validate_gb_answer(std::string_view body, std::uint8_t payload_type, std::uint32_t requested_ssrc, bool playback);
result<broadcast_peer> parse_broadcast_offer(std::string_view body, const boost::asio::ip::udp::endpoint& registered_source);
[[nodiscard]] std::string build_broadcast_answer(std::string_view source_id, const broadcast_endpoint& local, std::uint32_t ssrc);

}    // namespace media_server::signaling

#endif
