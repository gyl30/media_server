#ifndef SIGNALING_CPP_HTTP_HTTP_SERVER_H
#define SIGNALING_CPP_HTTP_HTTP_SERVER_H

#include <list>
#include <memory>
#include <string>
#include <vector>
#include <utility>
#include <optional>
#include <functional>
#include <string_view>

#include <boost/asio/spawn.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/beast/core/tcp_stream.hpp>

#include "signaling_cpp/core/json.h"
#include "signaling_cpp/core/async_event.h"

namespace media_server::signaling
{

using tcp = boost::asio::ip::tcp;

struct http_request
{
    std::string method;
    std::string path;
    std::string content_type;
    std::string authorization;
    std::string body;
    bool body_too_large{};
    tcp::endpoint remote;
    std::vector<std::pair<std::string, std::string>> path_values;

    [[nodiscard]] std::string path_value(std::string_view name) const;
};

struct http_response
{
    int status{200};
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::function<void(const boost::asio::yield_context&)> on_write_failure;

    void set_header(std::string_view name, std::string_view value);
};

using http_handler = std::function<void(const http_request&, http_response&, const boost::asio::yield_context&)>;

std::optional<json_object> decode_json(const http_request& request, std::initializer_list<std::string_view> allowed);
void write_json(http_response& response, int status, const json_writer& value);
void write_http_error(http_response& response, int status, std::string_view code);
void write_status(http_response& response, int status);

class http_server
{
   public:
    explicit http_server(boost::asio::io_context& context);

    void handle(std::string_view pattern, http_handler handler);
    void startup(const tcp::endpoint& endpoint, boost::system::error_code& error);
    void shutdown(const boost::asio::yield_context& yield);

   private:
    struct route
    {
        std::string method;
        std::vector<std::string> segments;
        bool exact_root{};
        http_handler handler;
    };

    struct connection
    {
        boost::beast::tcp_stream stream;
        bool active{};
    };

    void accept(const boost::asio::yield_context& yield);
    void serve(std::shared_ptr<connection> client, const boost::asio::yield_context& yield);
    void dispatch(http_request& request, http_response& response, const boost::asio::yield_context& yield);

    boost::asio::io_context& context_;
    tcp::acceptor acceptor_;
    std::vector<route> routes_;
    std::list<std::shared_ptr<connection>> connections_;
    bool closing_{};
    async_event idle_;
};

}    // namespace media_server::signaling

#endif
