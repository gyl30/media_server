#ifndef SIGNALING_CPP_SIP_SIP_STACK_H
#define SIGNALING_CPP_SIP_SIP_STACK_H

#include <memory>
#include <string>
#include <vector>
#include <cstdint>
#include <utility>
#include <optional>
#include <string_view>

#include <boost/asio/spawn.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/io_context.hpp>

#include "signaling_cpp/core/error.h"
#include "signaling_cpp/core/async_event.h"
#include "signaling_cpp/sip/sip_udp_endpoint.h"

struct sip_agent_t;
struct sip_dialog_t;
struct sip_message_t;
struct sip_uri_t;
struct sip_uas_transaction_t;
struct sip_uac_transaction_t;
struct cstring_t;

namespace media_server::signaling
{

using udp = boost::asio::ip::udp;

struct sip_uri
{
    std::string scheme;
    std::string user;
    std::string hostport;
    std::string parameters;

    [[nodiscard]] std::string text() const;
    [[nodiscard]] std::string with_user(std::string_view value) const;
    [[nodiscard]] std::string address() const;
};

std::optional<sip_uri> parse_sip_uri(const sip_uri_t& uri);

struct sip_contact
{
    bool wildcard{};
    std::optional<sip_uri> uri;
    std::optional<std::string> expires;
};

class sip_dialog_ref
{
   public:
    sip_dialog_ref() = default;
    explicit sip_dialog_ref(sip_dialog_t* dialog);
    ~sip_dialog_ref();
    sip_dialog_ref(const sip_dialog_ref& other);
    sip_dialog_ref& operator=(sip_dialog_ref other);

    [[nodiscard]] sip_dialog_t* get() const { return dialog_; }
    explicit operator bool() const { return dialog_ != nullptr; }
    [[nodiscard]] bool matches(const sip_message_t& request) const;
    [[nodiscard]] std::uint32_t remote_cseq() const;
    [[nodiscard]] std::uint32_t local_cseq() const;

   private:
    sip_dialog_t* dialog_{};
};

class sip_request
{
   public:
    sip_request(const sip_message_t& message, sip_uas_transaction_t* transaction, udp::endpoint source, void* param);

    [[nodiscard]] const sip_message_t& message() const { return message_; }
    [[nodiscard]] const udp::endpoint& source() const { return source_; }
    [[nodiscard]] const void* transaction() const { return transaction_; }
    [[nodiscard]] std::string method() const;
    [[nodiscard]] std::optional<sip_uri> request_uri() const;
    [[nodiscard]] std::optional<sip_uri> from() const;
    [[nodiscard]] std::optional<sip_uri> to() const;
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const;
    [[nodiscard]] std::vector<std::string_view> headers(std::string_view name) const;
    [[nodiscard]] std::vector<sip_contact> contacts() const;
    [[nodiscard]] std::string_view body() const;
    [[nodiscard]] std::uint32_t cseq() const;
    [[nodiscard]] std::string cseq_method() const;
    [[nodiscard]] std::string call_id() const;
    [[nodiscard]] std::string from_tag() const;
    [[nodiscard]] std::string to_tag() const;

    void add_header(std::string_view name, std::string_view value);
    void reply(int code, std::string_view body = {});
    [[nodiscard]] bool replied() const { return replied_; }

   private:
    const sip_message_t& message_;
    sip_uas_transaction_t* transaction_;
    udp::endpoint source_;
    void* param_;
    bool replied_{};
};

class sip_request_handler
{
   public:
    virtual ~sip_request_handler() = default;
    virtual void on_register(sip_request& request) = 0;
    virtual void on_message(sip_request& request) = 0;
    virtual void on_invite(sip_request& request) = 0;
    virtual void on_ack(const sip_request* request, const void* transaction, const sip_dialog_ref& dialog, int code) = 0;
    virtual void on_bye(sip_request& request) = 0;
};

struct sip_response
{
    int code{};
    std::string content_type;
    std::string body;
    sip_dialog_ref dialog;
};

struct sip_outgoing
{
    std::string method;
    std::string from;
    std::string to;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    udp::endpoint destination;
};

class sip_invite;

class sip_stack
{
   public:
    sip_stack(boost::asio::io_context& context, sip_request_handler& handler, std::string advertise_host, std::uint16_t advertise_port);
    ~sip_stack();
    sip_stack(const sip_stack&) = delete;
    sip_stack& operator=(const sip_stack&) = delete;

    void startup(const udp::endpoint& local, boost::system::error_code& error);
    void shutdown();

    result<sip_response> request(const sip_outgoing& request,
                                 steady_clock::time_point deadline,
                                 async_event* cancel,
                                 const boost::asio::yield_context& yield);
    result<sip_response> dialog_request(const sip_dialog_ref& dialog,
                                        std::string_view method,
                                        const std::vector<std::pair<std::string, std::string>>& headers,
                                        std::string_view body,
                                        const udp::endpoint& destination,
                                        steady_clock::time_point deadline,
                                        async_event* cancel,
                                        std::uint32_t* cseq,
                                        const boost::asio::yield_context& yield);
    std::shared_ptr<sip_invite> invite(const sip_outgoing& request);

    [[nodiscard]] sip_agent_t* agent() const { return agent_; }
    [[nodiscard]] const std::string& advertise_host() const { return advertise_host_; }
    [[nodiscard]] std::uint16_t advertise_port() const { return advertise_port_; }
    [[nodiscard]] boost::asio::io_context& context() { return context_; }
    bool send(std::string_view data, const udp::endpoint& destination);

   private:
    friend struct sip_stack_callbacks;

    void receive(sip_message_t* message, const udp::endpoint& source);

    boost::asio::io_context& context_;
    sip_request_handler& handler_;
    std::string advertise_host_;
    std::uint16_t advertise_port_;
    sip_udp_endpoint endpoint_;
    sip_agent_t* agent_{};
    udp::endpoint current_source_;
};

class sip_invite
{
   public:
    struct state;

    sip_invite(sip_stack& stack, std::shared_ptr<state> shared);
    ~sip_invite();
    sip_invite(const sip_invite&) = delete;
    sip_invite& operator=(const sip_invite&) = delete;

    [[nodiscard]] bool started() const;
    [[nodiscard]] bool provisional() const;
    [[nodiscard]] bool transaction_timed_out() const;
    [[nodiscard]] const sip_response* final_response() const;
    async_event* provisional_event();
    async_event* final_event();
    void cancel();

   private:
    sip_stack& stack_;
    std::shared_ptr<state> state_;
};

}    // namespace media_server::signaling

#endif
