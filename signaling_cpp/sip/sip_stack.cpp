#include <array>
#include <cstdio>
#include <cstring>
#include <algorithm>

#include <boost/asio/ip/address.hpp>

#include <sip-uac.h>
#include <sip-uas.h>
#include <sip-agent.h>
#include <sip-dialog.h>
#include <sip-message.h>
#include <sip-transport.h>

#include "signaling_cpp/core/text.h"
#include "signaling_cpp/sip/sip_stack.h"

extern "C" sip_uac_transaction_t* sip_uac_dialog_custom(
    sip_agent_t* sip, const char* method, sip_dialog_t* dialog, sip_uac_onreply onreply, void* param);

namespace media_server::signaling
{
namespace
{

std::string_view view(const cstring_t& value) { return value.p != nullptr ? std::string_view(value.p, value.n) : std::string_view(); }

std::string_view header_alias(std::string_view name)
{
    if (iequals(name, "Content-Type"))
    {
        return "c";
    }
    if (iequals(name, "Subject"))
    {
        return "s";
    }
    if (iequals(name, "Contact"))
    {
        return "m";
    }
    if (iequals(name, "From"))
    {
        return "f";
    }
    if (iequals(name, "To"))
    {
        return "t";
    }
    return {};
}

std::vector<std::string_view> message_headers(const sip_message_t& message, std::string_view name)
{
    std::vector<std::string_view> result;
    const auto alias = header_alias(name);
    const auto count = sip_message_get_header_count(&message);
    for (int index = 0; index < count; ++index)
    {
        cstring_t header_name{};
        cstring_t header_value{};
        if (sip_message_get_header(&message, index, &header_name, &header_value) != 0)
        {
            continue;
        }
        const auto current = view(header_name);
        if (iequals(current, name) || (!alias.empty() && iequals(current, alias)))
        {
            result.push_back(trim(view(header_value)));
        }
    }
    return result;
}

struct uac_state
{
    async_event provisional;
    async_event done;
    bool received_provisional{};
    bool timed_out{};
    std::optional<sip_response> response;
};

struct uac_context
{
    sip_transport_t transport{};
    sip_stack* stack{};
    udp::endpoint destination;
    std::shared_ptr<uac_state> state;
};

sip_response make_response(const sip_message_t* reply, int code)
{
    sip_response response;
    response.code = code;
    if (reply != nullptr)
    {
        const auto content_type = message_headers(*reply, "Content-Type");
        if (!content_type.empty())
        {
            response.content_type = std::string(content_type.front());
        }
        if (reply->payload != nullptr && reply->size > 0)
        {
            response.body.assign(static_cast<const char*>(reply->payload), static_cast<std::size_t>(reply->size));
        }
    }
    return response;
}

void record_reply(uac_context* context, const sip_message_t* reply, int code, sip_dialog_t* dialog)
{
    auto& state = *context->state;
    if (code < 200)
    {
        state.received_provisional = true;
        state.provisional.set();
        return;
    }
    if (state.response)
    {
        return;
    }
    state.timed_out = reply == nullptr;
    state.response = make_response(reply, code);
    if (dialog != nullptr && code < 300)
    {
        state.response->dialog = sip_dialog_ref(dialog);
    }
    state.done.set();
}

int route_via(void* transport, const char*, char protocol[16], char local[128], char dns[128])
{
    const auto* context = static_cast<uac_context*>(transport);
    std::snprintf(protocol, 16, "UDP");
    std::snprintf(local, 128, "%s:%u", context->stack->advertise_host().c_str(), static_cast<unsigned>(context->stack->advertise_port()));
    std::snprintf(dns, 128, "%s", local);
    return 0;
}

int route_send(void* transport, const void* data, size_t bytes)
{
    auto* context = static_cast<uac_context*>(transport);
    return context->stack->send({static_cast<const char*>(data), bytes}, context->destination) ? 0 : -1;
}

void destroy_context(void* param) { delete static_cast<uac_context*>(param); }

int on_reply(void* param, const sip_message_t* reply, sip_uac_transaction_t*, int code)
{
    record_reply(static_cast<uac_context*>(param), reply, code, nullptr);
    return 0;
}

int on_invite_reply(void* param, const sip_message_t* reply, sip_uac_transaction_t* transaction, sip_dialog_t* dialog, const cstring_t*, int code)
{
    record_reply(static_cast<uac_context*>(param), reply, code, dialog);
    if (code >= 200 && code < 300 && dialog != nullptr)
    {
        sip_uac_ack(transaction, nullptr, 0, nullptr);
    }
    return 0;
}

uac_context* new_context(sip_stack& stack, const udp::endpoint& destination)
{
    auto* context = new uac_context;
    context->transport.via = route_via;
    context->transport.send = route_send;
    context->stack = &stack;
    context->destination = destination;
    context->state = std::make_shared<uac_state>();
    return context;
}

result<sip_response> await_response(const std::shared_ptr<uac_state>& state,
                                    steady_clock::time_point deadline,
                                    async_event* cancel,
                                    const boost::asio::yield_context& yield)
{
    wait_any({&state->done, cancel}, deadline, yield);
    if (state->response)
    {
        if (state->timed_out)
        {
            return fail(failure::deadline_exceeded, "SIP transaction timed out");
        }
        return *state->response;
    }
    if (cancel != nullptr && cancel->is_set())
    {
        return fail(failure::canceled, "canceled");
    }
    return fail(failure::deadline_exceeded, "SIP request timed out");
}

}    // namespace

std::string sip_uri::text() const
{
    std::string result = scheme + ":";
    if (!user.empty())
    {
        result += user + "@";
    }
    result += hostport;
    if (!parameters.empty())
    {
        result += ";" + parameters;
    }
    return result;
}

std::string sip_uri::address() const { return scheme + ":" + (user.empty() ? std::string() : user + "@") + hostport; }

std::string sip_uri::with_user(std::string_view value) const
{
    auto copy = *this;
    copy.user = std::string(value);
    return copy.text();
}

std::optional<sip_uri> parse_sip_uri(const sip_uri_t& uri)
{
    if (uri.scheme.p == nullptr || uri.host.p == nullptr)
    {
        return std::nullopt;
    }
    sip_uri result;
    result.scheme = std::string(view(uri.scheme));
    const auto host = view(uri.host);
    const auto at = host.rfind('@');
    if (at != std::string_view::npos)
    {
        result.user = std::string(host.substr(0, at));
        const auto colon = result.user.find(':');
        if (colon != std::string::npos)
        {
            result.user.resize(colon);
        }
        result.hostport = std::string(host.substr(at + 1));
    }
    else
    {
        result.hostport = std::string(host);
    }
    if (sip_params_count(&uri.parameters) > 0)
    {
        std::array<char, 1024> buffer{};
        const auto size = sip_params_write(&uri.parameters, buffer.data(), buffer.data() + buffer.size() - 1, ';');
        if (size > 0)
        {
            result.parameters.assign(buffer.data(), static_cast<std::size_t>(size));
        }
    }
    return result;
}

sip_dialog_ref::sip_dialog_ref(sip_dialog_t* dialog) : dialog_(dialog)
{
    if (dialog_ != nullptr)
    {
        sip_dialog_addref(dialog_);
    }
}

sip_dialog_ref::~sip_dialog_ref()
{
    if (dialog_ != nullptr)
    {
        sip_dialog_release(dialog_);
    }
}

sip_dialog_ref::sip_dialog_ref(const sip_dialog_ref& other) : sip_dialog_ref(other.dialog_) {}

sip_dialog_ref& sip_dialog_ref::operator=(sip_dialog_ref other)
{
    std::swap(dialog_, other.dialog_);
    return *this;
}

bool sip_dialog_ref::matches(const sip_message_t& request) const
{
    return dialog_ != nullptr && view(dialog_->callid) == view(request.callid) && view(dialog_->local.uri.tag) == view(request.to.tag) &&
           view(dialog_->remote.uri.tag) == view(request.from.tag);
}

std::uint32_t sip_dialog_ref::remote_cseq() const { return dialog_ != nullptr ? dialog_->remote.id : 0; }

std::uint32_t sip_dialog_ref::local_cseq() const { return dialog_ != nullptr ? dialog_->local.id : 0; }

sip_request::sip_request(const sip_message_t& message, sip_uas_transaction_t* transaction, udp::endpoint source, void* param)
    : message_(message), transaction_(transaction), source_(std::move(source)), param_(param)
{
}

std::string sip_request::method() const { return std::string(view(message_.u.c.method)); }

std::optional<sip_uri> sip_request::request_uri() const { return parse_sip_uri(message_.u.c.uri); }

std::optional<sip_uri> sip_request::from() const { return parse_sip_uri(message_.from.uri); }

std::optional<sip_uri> sip_request::to() const { return parse_sip_uri(message_.to.uri); }

std::optional<std::string_view> sip_request::header(std::string_view name) const
{
    const auto values = message_headers(message_, name);
    if (values.empty())
    {
        return std::nullopt;
    }
    return values.front();
}

std::vector<std::string_view> sip_request::headers(std::string_view name) const { return message_headers(message_, name); }

std::vector<sip_contact> sip_request::contacts() const
{
    std::vector<sip_contact> result;
    const auto count = sip_contacts_count(&message_.contacts);
    for (int index = 0; index < count; ++index)
    {
        const auto* contact = sip_contacts_get(&message_.contacts, index);
        sip_contact item;
        item.wildcard = view(contact->uri.host) == "*";
        if (!item.wildcard)
        {
            item.uri = parse_sip_uri(contact->uri);
        }
        if (const auto* expires = sip_params_find_string(&contact->params, "expires", 7); expires != nullptr)
        {
            item.expires = std::string(view(*expires));
        }
        result.push_back(std::move(item));
    }
    return result;
}

std::string_view sip_request::body() const
{
    if (message_.payload == nullptr || message_.size <= 0)
    {
        return {};
    }
    return {static_cast<const char*>(message_.payload), static_cast<std::size_t>(message_.size)};
}

std::uint32_t sip_request::cseq() const { return message_.cseq.id; }

std::string sip_request::cseq_method() const { return std::string(view(message_.cseq.method)); }

std::string sip_request::call_id() const { return std::string(view(message_.callid)); }

std::string sip_request::from_tag() const { return std::string(view(message_.from.tag)); }

std::string sip_request::to_tag() const { return std::string(view(message_.to.tag)); }

void sip_request::add_header(std::string_view name, std::string_view value)
{
    if (transaction_ != nullptr)
    {
        sip_uas_add_header(transaction_, std::string(name).c_str(), std::string(value).c_str());
    }
}

void sip_request::reply(int code, std::string_view body)
{
    if (transaction_ == nullptr || replied_)
    {
        return;
    }
    replied_ = true;
    sip_uas_reply(transaction_, code, body.empty() ? nullptr : body.data(), static_cast<int>(body.size()), param_);
}

struct sip_stack_callbacks
{
    static sip_stack* stack(void* param) { return static_cast<sip_stack*>(param); }

    static int send(void* param, const cstring_t*, const cstring_t* url, const cstring_t* received, int rport, const void* data, int bytes)
    {
        auto* self = stack(param);
        auto host = std::string(received != nullptr ? view(*received) : std::string_view());
        unsigned port = rport > 0 ? static_cast<unsigned>(rport) : 0;
        if (host.empty() || port == 0)
        {
            const auto sent_by = url != nullptr ? view(*url) : std::string_view();
            const auto colon = sent_by.rfind(':');
            const auto sent_host = colon == std::string_view::npos ? sent_by : sent_by.substr(0, colon);
            if (host.empty())
            {
                host = std::string(sent_host);
            }
            if (port == 0)
            {
                const auto parsed = colon == std::string_view::npos ? std::nullopt : parse_unsigned(sent_by.substr(colon + 1), 65535);
                port = parsed ? static_cast<unsigned>(*parsed) : SIP_PORT;
            }
        }
        boost::system::error_code error;
        const auto address = boost::asio::ip::make_address(host, error);
        if (error || port == 0)
        {
            return -1;
        }
        const udp::endpoint destination(address, static_cast<std::uint16_t>(port));
        return self->send({static_cast<const char*>(data), static_cast<std::size_t>(bytes)}, destination) ? 0 : -1;
    }

    static int onregister(void* param, const sip_message_t* message, sip_uas_transaction_t* transaction, const char*, const char*, int)
    {
        sip_request request(*message, transaction, stack(param)->current_source_, param);
        stack(param)->handler_.on_register(request);
        return 0;
    }

    static int onmessage(void* param, const sip_message_t* message, sip_uas_transaction_t* transaction, const void*, int)
    {
        sip_request request(*message, transaction, stack(param)->current_source_, param);
        stack(param)->handler_.on_message(request);
        return 0;
    }

    static int oninvite(
        void* param, const sip_message_t* message, sip_uas_transaction_t* transaction, sip_dialog_t*, const cstring_t*, const void*, int)
    {
        sip_request request(*message, transaction, stack(param)->current_source_, param);
        stack(param)->handler_.on_invite(request);
        return 0;
    }

    static int onack(void* param,
                     const sip_message_t* message,
                     sip_uas_transaction_t* transaction,
                     sip_dialog_t* dialog,
                     const cstring_t*,
                     int code,
                     const void*,
                     int)
    {
        if (message == nullptr)
        {
            stack(param)->handler_.on_ack(nullptr, transaction, sip_dialog_ref(dialog), code);
            return 0;
        }
        sip_request request(*message, nullptr, stack(param)->current_source_, param);
        stack(param)->handler_.on_ack(&request, transaction, sip_dialog_ref(dialog), code);
        return 0;
    }

    static int onbye(void* param, const sip_message_t* message, sip_uas_transaction_t* transaction, const cstring_t*)
    {
        sip_request request(*message, transaction, stack(param)->current_source_, param);
        stack(param)->handler_.on_bye(request);
        return 0;
    }

    static int oncancel(void* param, const sip_message_t*, sip_uas_transaction_t* transaction, const cstring_t*)
    {
        return sip_uas_reply(transaction, 200, nullptr, 0, param);
    }

    static int reject_dialog(void* param, const sip_message_t*, sip_uas_transaction_t* transaction, const cstring_t*, const void*, int)
    {
        return sip_uas_reply(transaction, 405, nullptr, 0, param);
    }

    static int oninfo(void* param, const sip_message_t*, sip_uas_transaction_t* transaction, const cstring_t*, const cstring_t*, const void*, int)
    {
        return sip_uas_reply(transaction, 405, nullptr, 0, param);
    }

    static int onsubscribe(void* param, const sip_message_t*, sip_uas_transaction_t* transaction, sip_subscribe_t*, const cstring_t*)
    {
        return sip_uas_reply(transaction, 405, nullptr, 0, param);
    }

    static int onevent(void* param, const sip_message_t*, sip_uas_transaction_t* transaction, const sip_event_t*)
    {
        return sip_uas_reply(transaction, 405, nullptr, 0, param);
    }

    static int onrefer(void* param, const sip_message_t*, sip_uas_transaction_t* transaction)
    {
        return sip_uas_reply(transaction, 405, nullptr, 0, param);
    }
};

namespace
{

sip_uas_handler_t make_handler()
{
    sip_uas_handler_t handler{};
    handler.send = sip_stack_callbacks::send;
    handler.onregister = sip_stack_callbacks::onregister;
    handler.oninvite = sip_stack_callbacks::oninvite;
    handler.onack = sip_stack_callbacks::onack;
    handler.onprack = sip_stack_callbacks::reject_dialog;
    handler.onupdate = sip_stack_callbacks::reject_dialog;
    handler.oninfo = sip_stack_callbacks::oninfo;
    handler.onbye = sip_stack_callbacks::onbye;
    handler.oncancel = sip_stack_callbacks::oncancel;
    handler.onsubscribe = sip_stack_callbacks::onsubscribe;
    handler.onnotify = sip_stack_callbacks::onevent;
    handler.onpublish = sip_stack_callbacks::onevent;
    handler.onrefer = sip_stack_callbacks::onrefer;
    handler.onmessage = sip_stack_callbacks::onmessage;
    return handler;
}

sip_uas_handler_t uas_handler = make_handler();

}    // namespace

sip_stack::sip_stack(boost::asio::io_context& context, sip_request_handler& handler, std::string advertise_host, std::uint16_t advertise_port)
    : context_(context),
      handler_(handler),
      advertise_host_(std::move(advertise_host)),
      advertise_port_(advertise_port),
      endpoint_(context, [this](sip_message_t* message, const udp::endpoint& source) { receive(message, source); }),
      agent_(sip_agent_create(&uas_handler))
{
}

sip_stack::~sip_stack()
{
    endpoint_.shutdown();
    sip_agent_destroy(agent_);
}

void sip_stack::startup(const udp::endpoint& local, boost::system::error_code& error) { endpoint_.startup(local, error); }

void sip_stack::shutdown() { endpoint_.shutdown(); }

bool sip_stack::send(std::string_view data, const udp::endpoint& destination)
{
    return endpoint_.send({reinterpret_cast<const std::uint8_t*>(data.data()), data.size()}, destination);
}

void sip_stack::receive(sip_message_t* message, const udp::endpoint& source)
{
    if (message->mode == SIP_MESSAGE_REQUEST)
    {
        sip_agent_set_rport(message, source.address().to_string().c_str(), source.port());
    }
    current_source_ = source;
    sip_agent_input(agent_, message, this);
}

result<sip_response> sip_stack::request(const sip_outgoing& request,
                                        steady_clock::time_point deadline,
                                        async_event* cancel,
                                        const boost::asio::yield_context& yield)
{
    auto* context = new_context(*this, request.destination);
    auto state = context->state;
    auto* transaction = sip_uac_message(agent_, request.from.c_str(), request.to.c_str(), on_reply, context);
    if (transaction == nullptr)
    {
        delete context;
        return fail(failure::sip_failed, "invalid SIP request");
    }
    sip_uac_transaction_ondestroy(transaction, destroy_context, context);
    for (const auto& [name, value] : request.headers)
    {
        sip_uac_add_header(transaction, name.c_str(), value.c_str());
    }
    const auto sent = sip_uac_send(transaction, request.body.data(), static_cast<int>(request.body.size()), &context->transport, context);
    sip_uac_transaction_release(transaction);
    if (sent != 0)
    {
        return fail(failure::sip_failed, "SIP request send failed");
    }
    return await_response(state, deadline, cancel, yield);
}

result<sip_response> sip_stack::dialog_request(const sip_dialog_ref& dialog,
                                               std::string_view method,
                                               const std::vector<std::pair<std::string, std::string>>& headers,
                                               std::string_view body,
                                               const udp::endpoint& destination,
                                               steady_clock::time_point deadline,
                                               async_event* cancel,
                                               std::uint32_t* cseq,
                                               const boost::asio::yield_context& yield)
{
    if (!dialog)
    {
        return fail(failure::sip_failed, "dialog missing");
    }
    auto* context = new_context(*this, destination);
    auto state = context->state;
    auto* transaction = sip_uac_dialog_custom(agent_, std::string(method).c_str(), dialog.get(), on_reply, context);
    if (transaction == nullptr)
    {
        delete context;
        return fail(failure::sip_failed, "invalid dialog request");
    }
    sip_uac_transaction_ondestroy(transaction, destroy_context, context);
    if (cseq != nullptr)
    {
        *cseq = dialog.get()->local.id;
    }
    for (const auto& [name, value] : headers)
    {
        sip_uac_add_header(transaction, name.c_str(), value.c_str());
    }
    const auto sent = sip_uac_send(transaction, body.empty() ? nullptr : body.data(), static_cast<int>(body.size()), &context->transport, context);
    sip_uac_transaction_release(transaction);
    if (sent != 0)
    {
        return fail(failure::sip_failed, "SIP dialog request send failed");
    }
    return await_response(state, deadline, cancel, yield);
}

struct sip_invite::state
{
    uac_context* context{};
    std::shared_ptr<uac_state> replies;
    sip_uac_transaction_t* transaction{};
    bool started{};
    bool canceled{};
};

std::shared_ptr<sip_invite> sip_stack::invite(const sip_outgoing& request)
{
    auto shared = std::make_shared<sip_invite::state>();
    auto* context = new_context(*this, request.destination);
    shared->context = context;
    shared->replies = context->state;
    auto* transaction = sip_uac_invite(agent_, request.from.c_str(), request.to.c_str(), on_invite_reply, context);
    if (transaction == nullptr)
    {
        delete context;
        return std::make_shared<sip_invite>(*this, shared);
    }
    sip_uac_transaction_ondestroy(transaction, destroy_context, context);
    for (const auto& [name, value] : request.headers)
    {
        sip_uac_add_header(transaction, name.c_str(), value.c_str());
    }
    shared->transaction = transaction;
    shared->started = sip_uac_send(transaction, request.body.data(), static_cast<int>(request.body.size()), &context->transport, context) == 0;
    return std::make_shared<sip_invite>(*this, shared);
}

sip_invite::sip_invite(sip_stack& stack, std::shared_ptr<state> shared) : stack_(stack), state_(std::move(shared)) {}

sip_invite::~sip_invite()
{
    if (state_->transaction != nullptr)
    {
        sip_uac_transaction_release(state_->transaction);
    }
}

bool sip_invite::started() const { return state_->started; }

bool sip_invite::provisional() const { return state_->replies->received_provisional; }

bool sip_invite::transaction_timed_out() const { return state_->replies->timed_out; }

const sip_response* sip_invite::final_response() const { return state_->replies->response ? &*state_->replies->response : nullptr; }

async_event* sip_invite::provisional_event() { return &state_->replies->provisional; }

async_event* sip_invite::final_event() { return &state_->replies->done; }

void sip_invite::cancel()
{
    if (state_->transaction == nullptr || state_->canceled || state_->replies->response)
    {
        return;
    }
    state_->canceled = true;
    auto* context = new_context(stack_, state_->context->destination);
    auto* transaction = sip_uac_cancel(stack_.agent(), state_->transaction, on_reply, context);
    if (transaction == nullptr)
    {
        delete context;
        return;
    }
    sip_uac_transaction_ondestroy(transaction, destroy_context, context);
    sip_uac_send(transaction, nullptr, 0, &context->transport, context);
    sip_uac_transaction_release(transaction);
}

}    // namespace media_server::signaling
