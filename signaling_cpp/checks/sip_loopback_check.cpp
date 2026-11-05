#include <chrono>
#include <cstdio>
#include <string>
#include <cstring>
#include <cstdint>
#include <string_view>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>

#include <cstring.h>
#include <sip-uac.h>
#include <sip-uas.h>
#include <sip-agent.h>
#include <sip-dialog.h>
#include <sip-message.h>
#include <sip-transport.h>

#include "signaling_cpp/sip/sip_timer.h"
#include "signaling_cpp/sip/sip_udp_endpoint.h"

extern "C" void sip_gc_get(int32_t* uac, int32_t* uas, int32_t* dialog, int32_t* message, int32_t* subscribe);

namespace
{

using media_server::signaling::sip_udp_endpoint;
using udp = boost::asio::ip::udp;

struct party;

struct route
{
    sip_transport_t transport{};
    party* owner{};
    udp::endpoint destination;
};

struct party
{
    party(boost::asio::io_context& context, std::string user_name);

    std::string name;
    sip_udp_endpoint endpoint;
    sip_uas_handler_t handler{};
    sip_agent_t* agent{};
    route peer;
    int drop_messages{};
    int messages_received{};
    int acks{};
    int byes{};
    std::string last_message;

    std::string uri() const
    {
        const auto local = endpoint.local_endpoint();
        return "sip:" + name + "@" + local.address().to_string() + ":" + std::to_string(local.port());
    }
};

std::string text(const cstring_t* value) { return value != nullptr && value->p != nullptr ? std::string(value->p, value->n) : std::string(); }

int route_via(void* transport, const char*, char protocol[16], char local[128], char dns[128])
{
    auto* target = static_cast<route*>(transport);
    const auto address = target->owner->endpoint.local_endpoint();
    std::snprintf(protocol, 16, "UDP");
    std::snprintf(local, 128, "%s:%u", address.address().to_string().c_str(), static_cast<unsigned>(address.port()));
    std::snprintf(dns, 128, "%s", local);
    return 0;
}

int route_send(void* transport, const void* data, size_t bytes)
{
    auto* target = static_cast<route*>(transport);
    return target->owner->endpoint.send({static_cast<const std::uint8_t*>(data), bytes}, target->destination) ? 0 : -1;
}

int uas_send(void* param, const cstring_t*, const cstring_t*, const cstring_t* received, int rport, const void* data, int bytes)
{
    auto* self = static_cast<party*>(param);
    boost::system::error_code error;
    const auto address = boost::asio::ip::make_address(text(received), error);
    if (error || rport <= 0)
    {
        return -1;
    }
    const udp::endpoint destination(address, static_cast<std::uint16_t>(rport));
    return self->endpoint.send({static_cast<const std::uint8_t*>(data), static_cast<std::size_t>(bytes)}, destination) ? 0 : -1;
}

int uas_onmessage(void* param, const sip_message_t*, sip_uas_transaction_t* transaction, const void* data, int bytes)
{
    auto* self = static_cast<party*>(param);
    self->messages_received++;
    self->last_message.assign(static_cast<const char*>(data), static_cast<std::size_t>(bytes));
    return sip_uas_reply(transaction, 200, data, bytes, param);
}

int uas_oninvite(void* param, const sip_message_t*, sip_uas_transaction_t* transaction, sip_dialog_t*, const cstring_t*, const void*, int)
{
    static constexpr std::string_view answer = "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 9 RTP/AVP 8\r\n";
    sip_uas_add_header(transaction, "Content-Type", "application/sdp");
    return sip_uas_reply(transaction, 200, answer.data(), static_cast<int>(answer.size()), param);
}

int uas_onack(void* param, const sip_message_t*, sip_uas_transaction_t*, sip_dialog_t*, const cstring_t*, int code, const void*, int)
{
    if (code == 200)
    {
        static_cast<party*>(param)->acks++;
    }
    return 0;
}

int uas_onbye(void* param, const sip_message_t*, sip_uas_transaction_t* transaction, const cstring_t*)
{
    static_cast<party*>(param)->byes++;
    return sip_uas_reply(transaction, 200, nullptr, 0, param);
}

party::party(boost::asio::io_context& context, std::string user_name)
    : name(std::move(user_name)),
      endpoint(context,
               [this](sip_message_t* message, const udp::endpoint& source)
               {
                   if (message->mode == SIP_MESSAGE_REQUEST && sip_message_isack(message) == 0 && drop_messages > 0)
                   {
                       drop_messages--;
                       return;
                   }
                   sip_agent_set_rport(message, source.address().to_string().c_str(), source.port());
                   sip_agent_input(agent, message, this);
               })
{
    handler.send = uas_send;
    handler.onmessage = uas_onmessage;
    handler.oninvite = uas_oninvite;
    handler.onack = uas_onack;
    handler.onbye = uas_onbye;
    agent = sip_agent_create(&handler);
    peer.transport.via = route_via;
    peer.transport.send = route_send;
    peer.owner = this;
}

struct client_state
{
    int message_code{};
    int invite_code{};
    int bye_code{};
    sip_dialog_t* dialog{};
};

int on_message_reply(void* param, const sip_message_t*, sip_uac_transaction_t*, int code)
{
    static_cast<client_state*>(param)->message_code = code;
    return 0;
}

int on_invite_reply(void* param, const sip_message_t*, sip_uac_transaction_t* transaction, sip_dialog_t* dialog, const cstring_t*, int code)
{
    auto* state = static_cast<client_state*>(param);
    if (code >= 200 && code < 300 && state->dialog == nullptr)
    {
        state->invite_code = code;
        state->dialog = dialog;
        sip_dialog_addref(dialog);
        sip_uac_ack(transaction, nullptr, 0, nullptr);
    }
    return 0;
}

int on_bye_reply(void* param, const sip_message_t*, sip_uac_transaction_t*, int code)
{
    static_cast<client_state*>(param)->bye_code = code;
    return 0;
}

template <typename Predicate>
bool run_until(boost::asio::io_context& context, std::chrono::milliseconds limit, Predicate done)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!done() && std::chrono::steady_clock::now() < deadline)
    {
        context.run_for(std::chrono::milliseconds(10));
        context.restart();
    }
    return done();
}

int failures = 0;

void check(bool condition, const char* name)
{
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", name);
    failures += condition ? 0 : 1;
}

}    // namespace

int main()
{
    boost::asio::io_context context;
    media_server::signaling::bind_sip_timers(context);
    party alice(context, "34020000002000000001");
    party bob(context, "34020000001320000001");
    const udp::endpoint loopback(boost::asio::ip::make_address("127.0.0.1"), 0);
    boost::system::error_code error;
    alice.endpoint.startup(loopback, error);
    bob.endpoint.startup(loopback, error);
    alice.peer.destination = bob.endpoint.local_endpoint();
    bob.peer.destination = alice.endpoint.local_endpoint();

    client_state state;
    const std::string body = "<?xml version=\"1.0\"?>\r\n<Notify><CmdType>Keepalive</CmdType><SN>1</SN></Notify>\r\n";
    auto* message = sip_uac_message(alice.agent, alice.uri().c_str(), bob.uri().c_str(), on_message_reply, &state);
    sip_uac_add_header(message, "Content-Type", "Application/MANSCDP+xml");
    sip_uac_send(message, body.data(), static_cast<int>(body.size()), &alice.peer.transport, &alice.peer);
    sip_uac_transaction_release(message);
    check(run_until(context, std::chrono::seconds(2), [&] { return state.message_code != 0; }) && state.message_code == 200, "MESSAGE 200");
    check(bob.messages_received == 1 && bob.last_message == body, "MESSAGE body delivered once");

    state.message_code = 0;
    bob.drop_messages = 2;
    const auto lossy_started = std::chrono::steady_clock::now();
    message = sip_uac_message(alice.agent, alice.uri().c_str(), bob.uri().c_str(), on_message_reply, &state);
    sip_uac_send(message, body.data(), static_cast<int>(body.size()), &alice.peer.transport, &alice.peer);
    sip_uac_transaction_release(message);
    const bool retransmitted = run_until(context, std::chrono::seconds(5), [&] { return state.message_code != 0; });
    const auto lossy_elapsed = std::chrono::steady_clock::now() - lossy_started;
    check(retransmitted && state.message_code == 200 && bob.drop_messages == 0, "MESSAGE delivered by timer E retransmission after 2 drops");
    check(lossy_elapsed >= std::chrono::milliseconds(1400) && lossy_elapsed < std::chrono::milliseconds(2500),
          "retransmissions at 500 ms and 1000 ms intervals");

    static constexpr std::string_view offer = "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\nm=audio 9 RTP/AVP 8\r\n";
    auto* invite = sip_uac_invite(alice.agent, alice.uri().c_str(), bob.uri().c_str(), on_invite_reply, &state);
    sip_uac_add_header(invite, "Content-Type", "application/sdp");
    sip_uac_send(invite, offer.data(), static_cast<int>(offer.size()), &alice.peer.transport, &alice.peer);
    sip_uac_transaction_release(invite);
    check(run_until(context, std::chrono::seconds(2), [&] { return state.dialog != nullptr && bob.acks == 1; }), "INVITE 200 and ACK");

    auto* bye = sip_uac_bye(alice.agent, state.dialog, on_bye_reply, &state);
    sip_uac_send(bye, nullptr, 0, &alice.peer.transport, &alice.peer);
    sip_uac_transaction_release(bye);
    check(run_until(context, std::chrono::seconds(2), [&] { return state.bye_code != 0; }) && state.bye_code == 200 && bob.byes == 1, "BYE 200");
    sip_dialog_release(state.dialog);

    int32_t uac = 0;
    int32_t uas = 0;
    int32_t dialogs = 0;
    int32_t messages = 0;
    int32_t subscribes = 0;
    const bool drained = run_until(context,
                                   std::chrono::seconds(40),
                                   [&]
                                   {
                                       sip_gc_get(&uac, &uas, &dialogs, &messages, &subscribes);
                                       return uac == 0 && uas == 0 && dialogs == 0;
                                   });
    std::printf("libsip objects uac=%d uas=%d dialog=%d message=%d\n", uac, uas, dialogs, messages);
    check(drained, "all transactions and dialogs released after their timers");

    sip_agent_destroy(alice.agent);
    sip_agent_destroy(bob.agent);
    std::printf("%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
