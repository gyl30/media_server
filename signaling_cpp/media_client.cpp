#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>

#include <ada.h>
#include <simdjson.h>

#include "signaling_cpp/core/json.h"
#include "signaling_cpp/core/text.h"
#include "signaling_cpp/media_client.h"

namespace media_server::signaling
{
namespace
{

namespace beast = boost::beast;
namespace http = boost::beast::http;
using tcp = boost::asio::ip::tcp;

constexpr std::size_t response_limit = 64 * 1024;
constexpr std::size_t receiver_list_limit = 16 * 1024 * 1024;

std::unexpected<error> transport_failure(std::string_view detail)
{
    return fail(failure::media_failed, "media server request failed: " + std::string(detail));
}

bool json_content(std::string_view content_type)
{
    const auto type = media_type(content_type);
    return type && *type == "application/json";
}

}    // namespace

bool is_media_rejection(const error& value) { return value.code == failure::media_rejected; }

bool is_media_not_found(const error& value) { return value.code == failure::media_rejected && value.status == 404; }

media_client::media_client(media_server_config server, std::chrono::nanoseconds timeout) : server_(std::move(server)), timeout_(timeout)
{
    const auto url = ada::parse<ada::url_aggregator>(server_.control_url);
    authority_ = std::string(url->get_host());
    auto hostname = std::string(url->get_hostname());
    if (hostname.starts_with('[') && hostname.ends_with(']'))
    {
        hostname = hostname.substr(1, hostname.size() - 2);
    }
    host_ = hostname;
    port_ = url->get_port().empty() ? "80" : std::string(url->get_port());
}

steady_clock::time_point media_client::deadline(std::optional<steady_clock::time_point> limit) const
{
    const auto own = steady_clock::now() + std::chrono::duration_cast<steady_clock::duration>(timeout_);
    return limit ? std::min(*limit, own) : own;
}

result<media_client::http_result> media_client::exchange(std::string_view method,
                                                         std::string_view path,
                                                         const std::string* body,
                                                         steady_clock::time_point deadline,
                                                         std::size_t body_limit,
                                                         const boost::asio::yield_context& yield) const
{
    const auto executor = yield.get_executor();
    deadline = std::min(deadline, this->deadline());
    if (steady_clock::now() >= deadline)
    {
        return fail(failure::deadline_exceeded, "media server request deadline exceeded");
    }
    boost::system::error_code ec;
    tcp::resolver resolver(executor);
    boost::asio::steady_timer resolve_timer(executor, deadline);
    resolve_timer.async_wait(
        [&resolver](const boost::system::error_code& wait_error)
        {
            if (!wait_error)
            {
                resolver.cancel();
            }
        });
    const auto endpoints = resolver.async_resolve(host_, port_, yield[ec]);
    resolve_timer.cancel();
    if (ec)
    {
        return transport_failure(ec.message());
    }
    beast::tcp_stream stream(executor);
    stream.expires_at(deadline);
    stream.async_connect(endpoints, yield[ec]);
    if (ec)
    {
        return transport_failure(ec.message());
    }
    http::request<http::string_body> request{method == "GET" ? http::verb::get : http::verb::post, path, 11};
    request.set(http::field::host, authority_);
    request.set(http::field::user_agent, "Go-http-client/1.1");
    if (!server_.control_token.empty())
    {
        request.set(http::field::authorization, "Bearer " + server_.control_token);
    }
    if (body != nullptr)
    {
        request.set(http::field::content_type, "application/json");
        request.body() = *body;
    }
    request.prepare_payload();
    http::async_write(stream, request, yield[ec]);
    if (ec)
    {
        return transport_failure(ec.message());
    }
    beast::flat_buffer buffer;
    http::response_parser<http::string_body> parser;
    parser.body_limit(body_limit);
    http::async_read(stream, buffer, parser, yield[ec]);
    if (ec && ec != http::error::body_limit)
    {
        return transport_failure(ec.message());
    }
    stream.socket().shutdown(tcp::socket::shutdown_both, ec);
    auto& response = parser.get();
    return http_result{static_cast<int>(response.result_int()), std::string(response[http::field::content_type]), std::move(response.body())};
}

result<media_client::http_result> media_client::send(std::string_view path,
                                                     const std::string& body,
                                                     int success_status,
                                                     steady_clock::time_point deadline,
                                                     const boost::asio::yield_context& yield) const
{
    auto response = exchange("POST", path, &body, deadline, response_limit, yield);
    if (!response || response->status == success_status)
    {
        return response;
    }
    if (!json_content(response->content_type))
    {
        return fail(failure::media_failed, "invalid media server response content type");
    }
    std::string code;
    simdjson::dom::parser parser;
    simdjson::dom::element element;
    std::string_view text;
    if (parser.parse(response->body).get(element) == simdjson::SUCCESS && element.is_object() &&
        element["error"].get_string().get(text) == simdjson::SUCCESS)
    {
        code = std::string(text);
    }
    if (code.empty())
    {
        code = "invalid_response";
    }
    return fail(failure::media_rejected, response->status, code);
}

result<void> media_client::post(std::string_view path,
                                const std::string& body,
                                int success_status,
                                steady_clock::time_point deadline,
                                const boost::asio::yield_context& yield) const
{
    const auto response = send(path, body, success_status, deadline, yield);
    if (!response)
    {
        return fail(response.error());
    }
    return {};
}

result<std::string> media_client::post_json(std::string_view path,
                                            const std::string& body,
                                            int success_status,
                                            steady_clock::time_point deadline,
                                            const boost::asio::yield_context& yield) const
{
    auto response = send(path, body, success_status, deadline, yield);
    if (!response)
    {
        return fail(response.error());
    }
    if (!json_content(response->content_type))
    {
        return fail(failure::media_failed, "invalid media server response content type");
    }
    return std::move(response->body);
}

result<std::uint16_t> media_client::post_port(std::string_view path,
                                              const std::string& body,
                                              steady_clock::time_point deadline,
                                              const boost::asio::yield_context& yield) const
{
    const auto response = post_json(path, body, 201, deadline, yield);
    if (!response)
    {
        return fail(response.error());
    }
    const auto object = json_object::parse(*response, {"rtp_port"});
    std::int64_t port = 0;
    if (!object || object->integer("rtp_port", port) == json_field_state::invalid || port < 0 || port > 65535)
    {
        return fail(failure::media_failed, "invalid media server response");
    }
    return static_cast<std::uint16_t>(port);
}

result<std::uint16_t> media_client::create_receiver(std::string_view stream_id,
                                                    std::uint8_t payload_type,
                                                    std::uint32_t ssrc,
                                                    receiver_kind kind,
                                                    steady_clock::time_point deadline,
                                                    const boost::asio::yield_context& yield) const
{
    json_writer writer;
    writer.begin_object()
        .field("stream_id", stream_id)
        .field("transport", kind == receiver_kind::playback ? "tcp_passive" : "udp")
        .field("payload_type", static_cast<unsigned>(payload_type))
        .field("ssrc", static_cast<std::uint64_t>(ssrc))
        .end_object();
    const auto path = kind == receiver_kind::playback ? "/gb28181/receiver/playback/create" : "/gb28181/receiver/create";
    const auto port = post_port(path, writer.text(), deadline, yield);
    if (!port)
    {
        return port;
    }
    if (*port == 0 || (kind == receiver_kind::live && *port % 2 != 0))
    {
        return fail(failure::media_failed, "invalid media server create response");
    }
    return port;
}

result<void> media_client::delete_receiver(std::string_view stream_id,
                                           steady_clock::time_point deadline,
                                           const boost::asio::yield_context& yield) const
{
    json_writer writer;
    writer.begin_object().field("stream_id", stream_id).end_object();
    return post("/receivers/delete", writer.text(), 204, deadline, yield);
}

result<void> media_client::update_receiver_ssrc(std::string_view stream_id,
                                                std::uint32_t ssrc,
                                                steady_clock::time_point deadline,
                                                const boost::asio::yield_context& yield) const
{
    json_writer writer;
    writer.begin_object().field("stream_id", stream_id).field("ssrc", static_cast<std::uint64_t>(ssrc)).end_object();
    return post("/gb28181/receiver/update", writer.text(), 204, deadline, yield);
}

result<std::vector<media_receiver>> media_client::list_receivers(steady_clock::time_point deadline, const boost::asio::yield_context& yield) const
{
    const auto response = exchange("GET", "/receivers", nullptr, deadline, receiver_list_limit, yield);
    if (!response)
    {
        return fail(response.error());
    }
    if (response->status != 200 || !json_content(response->content_type))
    {
        return fail(failure::media_failed, "invalid media server receiver list response: status=" + std::to_string(response->status));
    }
    simdjson::dom::parser parser;
    simdjson::dom::element document;
    if (parser.parse(response->body).get(document) != simdjson::SUCCESS || !document.is_object())
    {
        return fail(failure::media_failed, "invalid media server receiver list");
    }
    std::vector<media_receiver> receivers;
    simdjson::dom::element list;
    if (document["receivers"].get(list) != simdjson::SUCCESS || list.is_null())
    {
        return receivers;
    }
    simdjson::dom::array items;
    if (list.get_array().get(items) != simdjson::SUCCESS)
    {
        return fail(failure::media_failed, "invalid media server receiver list");
    }
    for (const auto item : items)
    {
        if (!item.is_object())
        {
            return fail(failure::media_failed, "invalid media server receiver list");
        }
        media_receiver receiver;
        simdjson::dom::element field;
        if (item["stream_id"].get(field) == simdjson::SUCCESS && !field.is_null())
        {
            std::string_view text;
            if (field.get_string().get(text) != simdjson::SUCCESS)
            {
                return fail(failure::media_failed, "invalid media server receiver list");
            }
            receiver.stream_id = std::string(text);
        }
        if (item["ready"].get(field) == simdjson::SUCCESS && !field.is_null())
        {
            if (field.get_bool().get(receiver.ready) != simdjson::SUCCESS)
            {
                return fail(failure::media_failed, "invalid media server receiver list");
            }
        }
        receivers.push_back(std::move(receiver));
    }
    return receivers;
}

}    // namespace media_server::signaling
