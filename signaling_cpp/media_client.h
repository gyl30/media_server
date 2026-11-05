#ifndef SIGNALING_CPP_MEDIA_CLIENT_H
#define SIGNALING_CPP_MEDIA_CLIENT_H

#include <chrono>
#include <string>
#include <vector>
#include <cstdint>
#include <optional>
#include <string_view>

#include <boost/asio/spawn.hpp>

#include "signaling_cpp/config.h"
#include "signaling_cpp/core/error.h"
#include "signaling_cpp/gb/registry.h"
#include "signaling_cpp/core/async_event.h"

namespace media_server::signaling
{

struct media_receiver
{
    std::string stream_id;
    bool ready{};
};

[[nodiscard]] bool is_media_not_found(const error& value);
[[nodiscard]] bool is_media_rejection(const error& value);

class media_client
{
   public:
    media_client(media_server_config server, std::chrono::nanoseconds timeout);

    [[nodiscard]] const media_server_config& server() const { return server_; }
    [[nodiscard]] std::chrono::nanoseconds timeout() const { return timeout_; }
    [[nodiscard]] steady_clock::time_point deadline(std::optional<steady_clock::time_point> limit = std::nullopt) const;

    result<void> post(std::string_view path,
                      const std::string& body,
                      int success_status,
                      steady_clock::time_point deadline,
                      const boost::asio::yield_context& yield) const;
    result<std::string> post_json(std::string_view path,
                                  const std::string& body,
                                  int success_status,
                                  steady_clock::time_point deadline,
                                  const boost::asio::yield_context& yield) const;
    result<std::uint16_t> post_port(std::string_view path,
                                    const std::string& body,
                                    steady_clock::time_point deadline,
                                    const boost::asio::yield_context& yield) const;

    result<std::uint16_t> create_receiver(std::string_view stream_id,
                                          std::uint8_t payload_type,
                                          std::uint32_t ssrc,
                                          receiver_kind kind,
                                          steady_clock::time_point deadline,
                                          const boost::asio::yield_context& yield) const;
    result<void> delete_receiver(std::string_view stream_id, steady_clock::time_point deadline, const boost::asio::yield_context& yield) const;
    result<std::vector<media_receiver>> list_receivers(steady_clock::time_point deadline, const boost::asio::yield_context& yield) const;
    result<void> update_receiver_ssrc(std::string_view stream_id,
                                      std::uint32_t ssrc,
                                      steady_clock::time_point deadline,
                                      const boost::asio::yield_context& yield) const;

   private:
    struct http_result
    {
        int status{};
        std::string content_type;
        std::string body;
    };

    result<http_result> send(std::string_view path,
                             const std::string& body,
                             int success_status,
                             steady_clock::time_point deadline,
                             const boost::asio::yield_context& yield) const;
    result<http_result> exchange(std::string_view method,
                                 std::string_view path,
                                 const std::string* body,
                                 steady_clock::time_point deadline,
                                 std::size_t body_limit,
                                 const boost::asio::yield_context& yield) const;

    media_server_config server_;
    std::chrono::nanoseconds timeout_;
    std::string host_;
    std::string port_;
    std::string authority_;
};

}    // namespace media_server::signaling

#endif
