#ifndef SIGNALING_CPP_SIP_SIP_UDP_ENDPOINT_H
#define SIGNALING_CPP_SIP_SIP_UDP_ENDPOINT_H

#include <span>
#include <array>
#include <memory>
#include <cstdint>
#include <functional>

#include <boost/asio/ip/udp.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/system/error_code.hpp>

struct sip_message_t;
struct http_parser_t;

namespace media_server::signaling
{

class sip_udp_endpoint
{
   public:
    using message_handler = std::function<void(sip_message_t* message, const boost::asio::ip::udp::endpoint& source)>;

    sip_udp_endpoint(boost::asio::io_context& context, message_handler handler);
    ~sip_udp_endpoint();
    sip_udp_endpoint(const sip_udp_endpoint&) = delete;
    sip_udp_endpoint& operator=(const sip_udp_endpoint&) = delete;

    void startup(const boost::asio::ip::udp::endpoint& local, boost::system::error_code& error);
    bool send(std::span<const std::uint8_t> data, const boost::asio::ip::udp::endpoint& destination);
    boost::asio::ip::udp::endpoint local_endpoint() const;
    void shutdown();

   private:
    void receive();
    void dispatch(std::size_t bytes);

    boost::asio::ip::udp::socket socket_;
    message_handler handler_;
    std::unique_ptr<http_parser_t, int (*)(http_parser_t*)> request_parser_;
    std::unique_ptr<http_parser_t, int (*)(http_parser_t*)> reply_parser_;
    std::array<std::uint8_t, 65536> buffer_{};
    boost::asio::ip::udp::endpoint source_;
};

}    // namespace media_server::signaling

#endif
