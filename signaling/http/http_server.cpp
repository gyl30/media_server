#include <set>
#include <algorithm>

#include <spdlog/spdlog.h>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/asio/detached.hpp>

#include "signaling/core/text.h"
#include "signaling/http/http_server.h"

namespace media_server::signaling
{
namespace
{

namespace beast = boost::beast;
namespace http = boost::beast::http;

constexpr std::size_t request_body_limit = 512 * 1024;
constexpr auto accept_retry_interval = std::chrono::seconds(3);
constexpr auto header_timeout = std::chrono::seconds(5);
constexpr auto shutdown_timeout = std::chrono::seconds(5);

std::vector<std::string> path_segments(std::string_view path)
{
    std::vector<std::string> result;
    if (path.starts_with('/'))
    {
        path.remove_prefix(1);
    }
    for (const auto segment : split(path, '/'))
    {
        result.emplace_back(segment);
    }
    return result;
}

void plain_error(http_response& response, int status, std::string_view text)
{
    response.status = status;
    response.headers.clear();
    response.set_header("Content-Type", "text/plain; charset=utf-8");
    response.set_header("X-Content-Type-Options", "nosniff");
    response.body = std::string(text) + "\n";
}

}    // namespace

std::string http_request::path_value(std::string_view name) const
{
    for (const auto& [key, value] : path_values)
    {
        if (key == name)
        {
            return value;
        }
    }
    return {};
}

void http_response::set_header(std::string_view name, std::string_view value)
{
    for (auto& [key, current] : headers)
    {
        if (iequals(key, name))
        {
            current = std::string(value);
            return;
        }
    }
    headers.emplace_back(name, value);
}

std::optional<json_object> decode_json(const http_request& request, std::initializer_list<std::string_view> allowed)
{
    const auto type = media_type(request.content_type);
    if (!type || *type != "application/json")
    {
        return std::nullopt;
    }
    if (trim(request.body) == "null")
    {
        return json_object::parse("{}", allowed);
    }
    return json_object::parse(request.body, allowed);
}

void write_json(http_response& response, int status, const json_writer& value)
{
    response.status = status;
    response.set_header("Content-Type", "application/json");
    response.body = value.finish();
}

void write_http_error(http_response& response, int status, std::string_view code)
{
    json_writer writer;
    writer.begin_object().field("error", code).end_object();
    write_json(response, status, writer);
}

void write_status(http_response& response, int status)
{
    response.status = status;
    response.body.clear();
}

http_server::http_server(boost::asio::io_context& context) : context_(context), acceptor_(context) {}

void http_server::handle(std::string_view pattern, http_handler handler)
{
    const auto space = pattern.find(' ');
    route entry;
    entry.method = std::string(pattern.substr(0, space));
    const auto path = pattern.substr(space + 1);
    entry.exact_root = path == "/{$}";
    if (!entry.exact_root)
    {
        entry.segments = path_segments(path);
    }
    entry.handler = std::move(handler);
    routes_.push_back(std::move(entry));
}

void http_server::startup(const tcp::endpoint& endpoint, boost::system::error_code& error)
{
    acceptor_.open(endpoint.protocol(), error);
    if (error)
    {
        return;
    }
    acceptor_.set_option(tcp::acceptor::reuse_address(true), error);
    if (error)
    {
        return;
    }
    acceptor_.bind(endpoint, error);
    if (error)
    {
        return;
    }
    acceptor_.listen(boost::asio::socket_base::max_listen_connections, error);
    if (error)
    {
        return;
    }
    boost::asio::spawn(context_, [this](const boost::asio::yield_context& yield) { accept(yield); }, boost::asio::detached);
}

void http_server::accept(const boost::asio::yield_context& yield)
{
    while (!closing_)
    {
        boost::system::error_code error;
        tcp::socket socket(context_);
        acceptor_.async_accept(socket, yield[error]);
        if (error)
        {
            if (closing_ || error == boost::asio::error::operation_aborted)
            {
                return;
            }
            spdlog::warn("signaling HTTP accept failed error={}", error.message());
            boost::asio::steady_timer retry(context_, accept_retry_interval);
            retry.async_wait(yield[error]);
            continue;
        }
        auto client = std::make_shared<connection>(connection{beast::tcp_stream(std::move(socket)), false});
        connections_.push_back(client);
        boost::asio::spawn(
            context_, [this, client](const boost::asio::yield_context& serve_yield) { serve(client, serve_yield); }, boost::asio::detached);
    }
}

void http_server::serve(std::shared_ptr<connection> client, const boost::asio::yield_context& yield)
{
    beast::flat_buffer buffer;
    boost::system::error_code error;
    while (!closing_)
    {
        if (buffer.size() == 0)
        {
            client->stream.socket().async_wait(tcp::socket::wait_read, yield[error]);
            if (error || closing_)
            {
                break;
            }
        }
        client->active = true;
        http::request_parser<http::string_body> parser;
        parser.header_limit(1 << 20);
        parser.body_limit(request_body_limit);
        client->stream.expires_after(header_timeout);
        http::async_read_header(client->stream, buffer, parser, yield[error]);
        client->stream.expires_never();
        if (!error && !parser.is_done())
        {
            http::async_read(client->stream, buffer, parser, yield[error]);
        }
        const bool too_large = error == http::error::body_limit;
        if (error && !too_large)
        {
            break;
        }
        auto& message = parser.get();
        const bool keep_alive = !too_large && message.keep_alive();
        const bool head = message.method() == http::verb::head;
        http_response response;
        if (too_large)
        {
            write_http_error(response, 413, "request_too_large");
        }
        else
        {
            http_request request;
            request.method = std::string(message.method_string());
            const auto target = std::string_view(message.target());
            request.path = std::string(target.substr(0, target.find('?')));
            request.content_type = std::string(message[http::field::content_type]);
            request.authorization = std::string(message[http::field::authorization]);
            request.body = std::move(message.body());
            request.remote = client->stream.socket().remote_endpoint(error);
            dispatch(request, response, yield);
        }

        http::response<http::string_body> reply{static_cast<http::status>(response.status), message.version()};
        for (const auto& [name, value] : response.headers)
        {
            reply.set(name, value);
        }
        reply.set(http::field::date, format_http_date(system_clock::now()));
        reply.keep_alive(keep_alive && !closing_);
        const auto length = response.body.size();
        if (response.status != 204 && response.status != 304)
        {
            reply.content_length(length);
        }
        if (!head)
        {
            reply.body() = std::move(response.body);
        }
        http::response_serializer<http::string_body> serializer(reply);
        if (head)
        {
            http::async_write_header(client->stream, serializer, yield[error]);
        }
        else
        {
            http::async_write(client->stream, serializer, yield[error]);
        }
        client->active = false;
        idle_.set();
        idle_ = async_event();
        if (error)
        {
            if (response.on_write_failure)
            {
                response.on_write_failure(yield);
            }
            break;
        }
        if (!reply.keep_alive())
        {
            break;
        }
    }
    boost::system::error_code ignored;
    client->stream.socket().shutdown(tcp::socket::shutdown_both, ignored);
    client->stream.socket().close(ignored);
    client->active = false;
    connections_.remove(client);
    idle_.set();
    idle_ = async_event();
}

void http_server::dispatch(http_request& request, http_response& response, const boost::asio::yield_context& yield)
{
    const auto segments = path_segments(request.path);
    const auto method = request.method == "HEAD" ? std::string("GET") : request.method;
    const route* selected = nullptr;
    std::size_t selected_literals = 0;
    std::set<std::string> allowed;
    std::vector<std::pair<std::string, std::string>> selected_values;
    for (const auto& entry : routes_)
    {
        std::vector<std::pair<std::string, std::string>> values;
        bool matched = false;
        std::size_t literals = 0;
        if (entry.exact_root)
        {
            matched = request.path == "/";
            literals = 1;
        }
        else if (entry.segments.size() == segments.size())
        {
            matched = true;
            for (std::size_t index = 0; index < segments.size() && matched; ++index)
            {
                const auto& pattern = entry.segments[index];
                if (pattern.starts_with('{') && pattern.ends_with('}'))
                {
                    matched = !segments[index].empty();
                    values.emplace_back(pattern.substr(1, pattern.size() - 2), segments[index]);
                }
                else
                {
                    matched = pattern == segments[index];
                    ++literals;
                }
            }
        }
        if (!matched)
        {
            continue;
        }
        allowed.insert(entry.method);
        if (entry.method == "GET")
        {
            allowed.insert("HEAD");
        }
        if (entry.method == method && (selected == nullptr || literals > selected_literals))
        {
            selected = &entry;
            selected_literals = literals;
            selected_values = std::move(values);
        }
    }
    if (selected != nullptr)
    {
        request.path_values = std::move(selected_values);
        selected->handler(request, response, yield);
        return;
    }
    if (allowed.empty())
    {
        plain_error(response, 404, "404 page not found");
        return;
    }
    std::string allow;
    for (const auto& value : allowed)
    {
        if (!allow.empty())
        {
            allow += ", ";
        }
        allow += value;
    }
    plain_error(response, 405, "Method Not Allowed");
    response.set_header("Allow", allow);
}

void http_server::shutdown(const boost::asio::yield_context& yield)
{
    closing_ = true;
    boost::system::error_code ignored;
    acceptor_.close(ignored);
    const auto deadline = steady_clock::now() + shutdown_timeout;
    while (true)
    {
        bool active = false;
        for (const auto& client : connections_)
        {
            if (client->active)
            {
                active = true;
            }
            else
            {
                client->stream.socket().cancel(ignored);
            }
        }
        if (!active || steady_clock::now() >= deadline)
        {
            break;
        }
        wait_any({&idle_}, std::min(deadline, steady_clock::now() + std::chrono::milliseconds(500)), yield);
    }
    for (const auto& client : connections_)
    {
        client->stream.socket().close(ignored);
    }
}

}    // namespace media_server::signaling
