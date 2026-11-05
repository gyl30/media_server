#include <cstring>
#include <strings.h>

#include <boost/asio/buffer.hpp>

#include <http-parser.h>
#include <sip-message.h>

#include "signaling_cpp/sip/sip_udp_endpoint.h"

namespace media_server::signaling
{

sip_udp_endpoint::sip_udp_endpoint(boost::asio::io_context& context, message_handler handler)
    : socket_(context),
      handler_(std::move(handler)),
      request_parser_(http_parser_create(HTTP_PARSER_REQUEST, nullptr, nullptr), http_parser_destroy),
      reply_parser_(http_parser_create(HTTP_PARSER_RESPONSE, nullptr, nullptr), http_parser_destroy)
{
}

sip_udp_endpoint::~sip_udp_endpoint() { shutdown(); }

void sip_udp_endpoint::startup(const boost::asio::ip::udp::endpoint& local, boost::system::error_code& error)
{
    socket_.open(local.protocol(), error);
    if (error)
    {
        return;
    }
    socket_.bind(local, error);
    if (error)
    {
        boost::system::error_code ignored;
        socket_.close(ignored);
        return;
    }
    receive();
}

bool sip_udp_endpoint::send(std::span<const std::uint8_t> data, const boost::asio::ip::udp::endpoint& destination)
{
    boost::system::error_code error;
    const auto sent = socket_.send_to(boost::asio::buffer(data.data(), data.size()), destination, 0, error);
    return !error && sent == data.size();
}

boost::asio::ip::udp::endpoint sip_udp_endpoint::local_endpoint() const
{
    boost::system::error_code error;
    return socket_.local_endpoint(error);
}

void sip_udp_endpoint::shutdown()
{
    boost::system::error_code ignored;
    socket_.close(ignored);
}

void sip_udp_endpoint::receive()
{
    socket_.async_receive_from(boost::asio::buffer(buffer_),
                               source_,
                               [this](boost::system::error_code error, std::size_t bytes)
                               {
                                   if (error == boost::asio::error::operation_aborted || !socket_.is_open())
                                   {
                                       return;
                                   }
                                   if (!error)
                                   {
                                       dispatch(bytes);
                                   }
                                   receive();
                               });
}

void sip_udp_endpoint::dispatch(std::size_t bytes)
{
    const bool reply = bytes >= 4 && strncasecmp(reinterpret_cast<const char*>(buffer_.data()), "SIP/", 4) == 0;
    http_parser_t* parser = reply ? reply_parser_.get() : request_parser_.get();
    std::size_t remaining = bytes;
    const int parsed = http_parser_input(parser, buffer_.data(), &remaining);
    if (parsed == 0)
    {
        sip_message_t* message = sip_message_create(reply ? SIP_MESSAGE_REPLY : SIP_MESSAGE_REQUEST);
        if (sip_message_load(message, parser) == 0)
        {
            handler_(message, source_);
        }
        sip_message_destroy(message);
    }
    http_parser_clear(parser);
}

}    // namespace media_server::signaling
