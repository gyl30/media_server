#include <cstdio>

#include <spdlog/spdlog.h>
#include <boost/asio/ip/address.hpp>

#include "signaling_cpp/service.h"

namespace media_server::signaling
{
namespace
{

constexpr std::uint8_t live_payload_type = 96;
constexpr auto playback_completion_grace = std::chrono::minutes(1);
constexpr auto playback_drain_timeout = std::chrono::seconds(20);
constexpr auto playback_control_timeout = std::chrono::seconds(5);
constexpr auto forever = steady_clock::time_point::max();

error canceled_error() { return error{failure::canceled, 0, "context canceled"}; }

error join(error cause, const std::optional<error>& other)
{
    if (other)
    {
        cause.detail += "; " + describe(*other);
    }
    return cause;
}

steady_clock::duration as_steady(std::chrono::nanoseconds value) { return std::chrono::duration_cast<steady_clock::duration>(value); }

class event_guard
{
   public:
    explicit event_guard(async_event& event) : event_(event) {}
    ~event_guard() { event_.set(); }
    event_guard(const event_guard&) = delete;
    event_guard& operator=(const event_guard&) = delete;

   private:
    async_event& event_;
};

}    // namespace

std::string_view live_state_name(live_state state)
{
    switch (state)
    {
        case live_state::preparing:
            return "preparing";
        case live_state::inviting:
            return "inviting";
        case live_state::streaming:
            return "streaming";
        case live_state::stopping:
            return "stopping";
    }
    return "stopping";
}

device_stop_snapshot signaling_service::begin_device_stop(const std::string& device_id)
{
    stopping_devices_.insert(device_id);
    device_stop_snapshot stopped;
    if (const auto broadcast = broadcasts_.find(device_id); broadcast != broadcasts_.end())
    {
        stopped.broadcast = broadcast->second;
        stopped.broadcast->op->cancel(error{failure::device_offline, 0, "device is offline"});
    }
    for (const auto& [key, owner] : ptz_owners_)
    {
        if (key.device_id == device_id)
        {
            owner->cancel(canceled_error());
        }
    }
    for (const auto& [key, session] : sessions_)
    {
        if (key.device_id == device_id)
        {
            revoke_stream(session->stream_id);
            stopped.sessions.push_back(session);
        }
    }
    return stopped;
}

std::optional<error> signaling_service::stop_device_sessions(const device_stop_snapshot& stopped, const yield_context& yield)
{
    std::optional<error> result;
    const auto append = [&result](const error& value) { result = result ? join(*result, value) : value; };
    for (const auto& session : stopped.sessions)
    {
        if (const auto failed = stop_session(session, forever, yield))
        {
            append(*failed);
        }
    }
    if (stopped.broadcast)
    {
        wait_any({&stopped.broadcast->done}, forever, yield);
        if (stopped.broadcast->cleanup_error)
        {
            append(*stopped.broadcast->cleanup_error);
        }
    }
    return result;
}

void signaling_service::finish_device_offline(const std::string& device_id, const device_stop_snapshot& stopped, const yield_context& yield)
{
    if (const auto failed = stop_device_sessions(stopped, yield))
    {
        spdlog::warn("offline device cleanup failed device_id={} error={}", device_id, describe(*failed));
    }
    stopping_devices_.erase(device_id);
}

result<void> signaling_service::delete_device(const std::string& device_id, const yield_context& yield)
{
    if (const auto stored = store_->get_device(device_id); !stored)
    {
        return fail(stored.error());
    }
    if (stopping_device(device_id))
    {
        return fail(failure::device_stopping, "device is stopping");
    }
    const auto stopped = begin_device_stop(device_id);
    const auto failed = stop_device_sessions(stopped, yield);
    stopping_devices_.erase(device_id);
    if (failed)
    {
        return fail(*failed);
    }
    if (auto deleted = store_->delete_device(device_id); !deleted)
    {
        return deleted;
    }
    devices_.remove(device_id);
    channels_.remove_device(device_id);
    return {};
}

result<live_view> signaling_service::start_live(const std::string& device_id, const std::string& channel_id, const yield_context& yield)
{
    if (const auto stored = store_->get_device(device_id); !stored)
    {
        return fail(stored.error());
    }
    if (stopping_device(device_id))
    {
        return fail(failure::device_stopping, "device is stopping");
    }
    const auto device = devices_.get_online(device_id, now());
    if (!device)
    {
        return fail(failure::device_offline, "device is offline");
    }
    const auto* target = channels_.get(device_id, channel_id);
    if (target == nullptr)
    {
        return fail(failure::channel_not_found, "channel not found");
    }
    if (target->status != "ON")
    {
        return fail(failure::channel_offline, "channel is offline");
    }
    const live_key key{device_id, channel_id, {}};
    if (const auto existing = sessions_.find(key); existing != sessions_.end())
    {
        const auto session = existing->second;
        if (session->state == live_state::stopping)
        {
            return fail(failure::live_stopping, "live session is stopping");
        }
        wait_any({&session->established}, forever, yield);
        const auto current = sessions_.find(key);
        if (current == sessions_.end() || current->second != session || session->state != live_state::streaming)
        {
            return fail(failure::live_changed, "live session generation changed");
        }
        return live_view{session->stream_id, session->state};
    }
    const auto ssrc = ssrcs_.acquire(receiver_kind::live);
    if (!ssrc)
    {
        return fail(ssrc.error());
    }
    auto session = std::make_shared<live_session>();
    session->key = key;
    session->stream_id = new_uuid_v4();
    session->ssrc = *ssrc;
    session->op = operation::create(context_);
    sessions_[key] = session;
    event_guard established(session->established);
    const auto port = prepare_receiver(session, yield);
    if (!port)
    {
        return fail(port.error());
    }
    session->rtp_port = *port;
    if (session->state != live_state::preparing)
    {
        return fail(finish_failed_start(session, canceled_error(), false, yield));
    }
    session->state = live_state::inviting;
    const auto sdp = build_gb_sdp(
        live_sdp_parameters{channel_id, media_.server().media_ip, session->rtp_port, live_payload_type, *ssrc}, 0, 0, gb_session::play, 0);
    if (!sdp)
    {
        return fail(finish_failed_start(session, sdp.error(), false, yield));
    }
    return invite(session, *device, *sdp, yield);
}

result<std::uint16_t> signaling_service::prepare_receiver(const std::shared_ptr<live_session>& session, const yield_context& yield)
{
    const auto kind = session->key.history_id.empty() ? receiver_kind::live : receiver_kind::playback;
    auto port = media_.create_receiver(session->stream_id, live_payload_type, session->ssrc, kind, media_.deadline(session->op->deadline()), yield);
    if (!port)
    {
        remove(session);
    }
    return port;
}

result<live_view> signaling_service::invite(const std::shared_ptr<live_session>& session,
                                            const registered_device& device,
                                            const std::string& sdp,
                                            const yield_context& yield)
{
    const auto& channel_id = session->key.channel_id;
    std::array<char, 128> subject{};
    std::snprintf(subject.data(), subject.size(), "%s:%010u,%s:0", channel_id.c_str(), session->ssrc, cfg_.sip_id.c_str());
    sip_outgoing request;
    request.method = "INVITE";
    request.from = sip_from();
    request.to = "<" + device.contact.with_user(channel_id) + ">";
    request.headers = {
        {"Contact", sip_contact(cfg_.sip_id)},
        {"Subject", subject.data()},
        {"Content-Type", "application/sdp"},
        {"Allow", "INVITE, ACK, INFO, CANCEL, BYE, OPTIONS, MESSAGE"},
    };
    request.body = sdp;
    request.destination = device.remote_endpoint;
    auto transaction = sip_.invite(request);
    if (!transaction->started())
    {
        return fail(finish_failed_start(session, error{failure::sip_failed, 0, "INVITE send failed"}, false, yield));
    }
    auto invite_deadline = now() + as_steady(cfg_.invite_timeout);
    if (const auto limit = session->op->deadline())
    {
        invite_deadline = std::min(invite_deadline, *limit);
    }
    std::optional<error> invite_cause;
    steady_clock::time_point compensation;
    bool cancel_sent = false;
    while (transaction->final_response() == nullptr)
    {
        if (invite_cause && transaction->provisional() && !cancel_sent)
        {
            transaction->cancel();
            cancel_sent = true;
        }
        if (!invite_cause)
        {
            wait_any({transaction->final_event(), session->op->event()}, invite_deadline, yield);
        }
        else
        {
            wait_any({transaction->final_event(), cancel_sent ? nullptr : transaction->provisional_event()}, compensation, yield);
        }
        if (transaction->final_response() != nullptr)
        {
            break;
        }
        if (!invite_cause && (session->op->done() || now() >= invite_deadline))
        {
            invite_cause = session->op->done() ? *session->op->cause() : error{failure::deadline_exceeded, 0, "context deadline exceeded"};
            compensation = now() + as_steady(cfg_.bye_timeout);
            continue;
        }
        if (invite_cause && now() >= compensation)
        {
            return fail(finish_failed_start(session, *invite_cause, false, yield));
        }
    }
    const auto answer = *transaction->final_response();
    if (transaction->transaction_timed_out())
    {
        return fail(finish_failed_start(session, error{failure::deadline_exceeded, 0, "INVITE transaction timed out"}, false, yield));
    }
    if (answer.code < 200 || answer.code >= 300)
    {
        return fail(finish_failed_start(
            session, error{failure::sip_rejected, answer.code, "INVITE rejected with SIP " + std::to_string(answer.code)}, false, yield));
    }
    if (!answer.dialog)
    {
        return fail(finish_failed_start(session, error{failure::sip_failed, 0, "INVITE answer has no dialog"}, false, yield));
    }
    session->dialog = answer.dialog;
    session->remote = device.remote_endpoint;
    session->answered = true;
    if (invite_cause || session->op->done() || now() >= invite_deadline)
    {
        const auto cause =
            session->op->done() ? *session->op->cause() : invite_cause.value_or(error{failure::deadline_exceeded, 0, "context deadline exceeded"});
        return fail(finish_failed_start(session, cause, true, yield));
    }
    const auto type = media_type(answer.content_type);
    result<std::uint32_t> device_ssrc = fail(failure::invalid, "INVITE answer is not SDP");
    if (type && *type == "application/sdp")
    {
        device_ssrc = validate_gb_answer(answer.body, live_payload_type, session->ssrc, !session->key.history_id.empty());
    }
    result<void> answer_result;
    if (!device_ssrc)
    {
        answer_result = fail(device_ssrc.error());
    }
    else if (*device_ssrc != session->ssrc)
    {
        spdlog::info("device selected SSRC stream_id={} requested={} device={}", session->stream_id, session->ssrc, *device_ssrc);
        answer_result = media_.update_receiver_ssrc(session->stream_id, *device_ssrc, media_.deadline(session->op->deadline()), yield);
    }
    if (!answer_result)
    {
        auto cause = answer_result.error();
        cause.detail = "invalid INVITE answer: " + describe(cause);
        return fail(finish_failed_start(session, cause, true, yield));
    }
    if (session->state != live_state::inviting || session->op->done())
    {
        return fail(finish_failed_start(session, session->op->cause().value_or(canceled_error()), true, yield));
    }
    session->state = live_state::streaming;
    return live_view{session->stream_id, session->state};
}

error signaling_service::finish_failed_start(const std::shared_ptr<live_session>& session, error cause, bool send_bye, const yield_context& yield)
{
    return join(std::move(cause), cleanup(session, send_bye, yield));
}

std::optional<error> signaling_service::cleanup(const std::shared_ptr<live_session>& session, bool send_bye, const yield_context& yield)
{
    if (send_bye && session->answered)
    {
        this->send_bye(session, yield);
    }
    const auto deleted = media_.delete_receiver(session->stream_id, media_.deadline(), yield);
    remove(session);
    if (!deleted && !is_media_not_found(deleted.error()))
    {
        return deleted.error();
    }
    return std::nullopt;
}

void signaling_service::send_bye(const std::shared_ptr<live_session>& session, const yield_context& yield)
{
    session->dialog_lock.lock(yield);
    const auto response =
        sip_.dialog_request(session->dialog, "BYE", {}, {}, session->remote, now() + as_steady(cfg_.bye_timeout), nullptr, nullptr, yield);
    session->dialog_lock.unlock();
    if (!response)
    {
        spdlog::warn("live BYE failed stream_id={} error={}", session->stream_id, describe(response.error()));
    }
    else if (response->code != 200)
    {
        spdlog::warn("live BYE failed stream_id={} status={}", session->stream_id, response->code);
    }
}

void signaling_service::remove(const std::shared_ptr<live_session>& session)
{
    const auto current = sessions_.find(session->key);
    if (current == sessions_.end() || current->second != session)
    {
        return;
    }
    revoke_stream(session->stream_id);
    sessions_.erase(current);
    session->op->cancel(canceled_error());
    ssrcs_.release(session->ssrc);
    session->done.set();
}

std::optional<error> signaling_service::stop_session(const std::shared_ptr<live_session>& session,
                                                     steady_clock::time_point deadline,
                                                     const yield_context& yield)
{
    const auto current = sessions_.find(session->key);
    if (current == sessions_.end() || current->second != session)
    {
        return std::nullopt;
    }
    revoke_stream(session->stream_id);
    const bool streaming = session->state == live_state::streaming;
    session->state = live_state::stopping;
    session->op->cancel(canceled_error());
    if (streaming)
    {
        return cleanup(session, true, yield);
    }
    if (!wait_any({&session->done}, deadline, yield))
    {
        return error{failure::deadline_exceeded, 0, "context deadline exceeded"};
    }
    return std::nullopt;
}

void signaling_service::stop_matching(const std::function<bool(const live_session&)>& matches,
                                      steady_clock::time_point deadline,
                                      const yield_context& yield)
{
    std::vector<std::shared_ptr<live_session>> selected;
    for (const auto& [key, session] : sessions_)
    {
        if (matches(*session))
        {
            selected.push_back(session);
        }
    }
    if (selected.empty())
    {
        return;
    }
    auto remaining = std::make_shared<std::size_t>(selected.size());
    auto finished = std::make_shared<async_event>();
    for (const auto& session : selected)
    {
        spawn(
            [this, session, deadline, remaining, finished](const yield_context& stop_yield)
            {
                if (const auto failed = stop_session(session, deadline, stop_yield))
                {
                    spdlog::warn("live cleanup failed stream_id={} error={}", session->stream_id, describe(*failed));
                }
                if (--*remaining == 0)
                {
                    finished->set();
                }
            });
    }
    wait_any({finished.get()}, forever, yield);
}

void signaling_service::shutdown_live(const yield_context& yield)
{
    std::vector<std::shared_ptr<broadcast_session>> broadcasts;
    for (const auto& [device_id, session] : broadcasts_)
    {
        session->op->cancel(canceled_error());
        broadcasts.push_back(session);
    }
    stop_matching([](const live_session&) { return true; }, forever, yield);
    for (const auto& session : broadcasts)
    {
        wait_any({&session->done}, forever, yield);
    }
}

std::shared_ptr<live_session> signaling_service::dialog_session(const sip_request& request)
{
    std::shared_ptr<live_session> found;
    for (const auto& [key, candidate] : sessions_)
    {
        if (candidate->answered &&
            (candidate->state == live_state::streaming || (!candidate->key.history_id.empty() && candidate->state == live_state::inviting)) &&
            candidate->dialog.matches(request.message()))
        {
            found = candidate;
            break;
        }
    }
    if (!found || !devices_.registered_source(found->key.device_id, request.source(), now()))
    {
        return nullptr;
    }
    return found;
}

std::shared_ptr<live_session> signaling_service::find_session(std::string_view stream_id, bool history)
{
    std::shared_ptr<live_session> found;
    for (const auto& [key, session] : sessions_)
    {
        if (session->stream_id == stream_id && history != key.history_id.empty())
        {
            found = session;
        }
    }
    return found;
}

result<playback_ticket> signaling_service::start_playback(const std::string& device_id,
                                                          const std::string& channel_id,
                                                          std::int64_t start_time,
                                                          std::int64_t end_time,
                                                          gb_session purpose,
                                                          int speed,
                                                          const yield_context& yield)
{
    if (const auto stored = store_->get_device(device_id); !stored)
    {
        return fail(stored.error());
    }
    if (stopping_device(device_id))
    {
        return fail(failure::device_stopping, "device is stopping");
    }
    if (!devices_.get_online(device_id, now()))
    {
        return fail(failure::device_offline, "device is offline");
    }
    if (channels_.get(device_id, channel_id) == nullptr)
    {
        return fail(failure::channel_not_found, "channel not found");
    }
    const auto ssrc = ssrcs_.acquire(receiver_kind::playback);
    if (!ssrc)
    {
        return fail(ssrc.error());
    }
    const auto duration = end_time - start_time;
    const auto media_seconds = duration / speed + (duration % speed != 0 ? 1 : 0);
    const auto lifetime = std::chrono::seconds(media_seconds) + as_steady(cfg_.token_ttl) + playback_completion_grace;
    auto session = std::make_shared<live_session>();
    session->stream_id = new_uuid_v4();
    session->key = live_key{device_id, channel_id, session->stream_id};
    session->ssrc = *ssrc;
    session->op = operation::create(context_, now() + lifetime);
    if (purpose == gb_session::playback)
    {
        session->playback_duration = duration;
    }
    sessions_[session->key] = session;
    auto prepared = std::make_shared<std::optional<result<playback_ticket>>>();
    auto prepared_event = std::make_shared<async_event>();
    spawn([this, session, start_time, end_time, purpose, speed, prepared, prepared_event](const yield_context& run_yield)
          { run_playback(session, start_time, end_time, purpose, speed, prepared, prepared_event, run_yield); });
    wait_any({prepared_event.get()}, forever, yield);
    return **prepared;
}

void signaling_service::run_playback(std::shared_ptr<live_session> session,
                                     std::int64_t start_time,
                                     std::int64_t end_time,
                                     gb_session purpose,
                                     int speed,
                                     std::shared_ptr<std::optional<result<playback_ticket>>> prepared,
                                     std::shared_ptr<async_event> prepared_event,
                                     const yield_context& yield)
{
    event_guard established(session->established);
    const auto publish = [&](result<playback_ticket> value)
    {
        *prepared = std::move(value);
        prepared_event->set();
    };
    const auto port = prepare_receiver(session, yield);
    if (!port)
    {
        publish(fail(port.error()));
        return;
    }
    session->rtp_port = *port;
    if (session->state != live_state::preparing || session->op->done())
    {
        publish(fail(finish_failed_start(session, canceled_error(), false, yield)));
        return;
    }
    const auto value = new_stream_token();
    const auto ttl = as_steady(cfg_.token_ttl);
    tokens_[value] = stream_token{session->stream_id, now() + ttl};
    const auto wall = system_clock::now();
    const auto deadline = wall + std::chrono::duration_cast<system_clock::duration>(*session->op->deadline() - now());
    publish(playback_ticket{session->stream_id,
                            media_.server().public_http_origin() + "/play/gb28181/" + session->stream_id + "/" + value + ".ps",
                            wall + std::chrono::duration_cast<system_clock::duration>(ttl),
                            deadline});
    wait_any({&session->claimed, session->op->event()}, now() + ttl, yield);
    if (!session->claimed.is_set())
    {
        if (session->op->done())
        {
            finish_failed_start(session, *session->op->cause(), false, yield);
            return;
        }
        const auto failed = finish_failed_start(session, error{failure::invalid, 0, "playback ticket expired without claim"}, false, yield);
        spdlog::info("playback unclaimed receiver ended stream_id={} error={}", session->stream_id, describe(failed));
        return;
    }
    const auto device = devices_.get_online(session->key.device_id, now());
    const bool channel_exists = channels_.get(session->key.device_id, session->key.channel_id) != nullptr;
    if (session->state != live_state::preparing || session->op->done() || !device || !channel_exists)
    {
        const auto failed = finish_failed_start(session, error{failure::invalid, 0, "playback target changed before INVITE"}, false, yield);
        spdlog::warn("playback invite abandoned stream_id={} error={}", session->stream_id, describe(failed));
        return;
    }
    session->state = live_state::inviting;
    const auto sdp = build_gb_sdp(live_sdp_parameters{session->key.channel_id, media_.server().media_ip, *port, live_payload_type, session->ssrc},
                                  start_time,
                                  end_time,
                                  purpose,
                                  speed);
    result<live_view> started = sdp ? invite(session, *device, *sdp, yield) : fail(finish_failed_start(session, sdp.error(), false, yield));
    if (!started)
    {
        spdlog::warn("playback INVITE failed stream_id={} error={}", session->stream_id, describe(started.error()));
    }
}

result<void> signaling_service::control_playback(const std::string& id, const std::string& action, double value, const yield_context& yield)
{
    const auto session = find_session(id, true);
    if (!session)
    {
        return fail(failure::live_not_found, "live session does not exist");
    }
    if ((action == "seek" || action == "scale") &&
        (session->playback_duration == 0 || (action == "seek" && value > static_cast<double>(session->playback_duration))))
    {
        return fail(failure::playback_control_invalid, "invalid playback control");
    }
    if (!session->dialog_lock.try_lock())
    {
        return fail(failure::playback_control_busy, "playback control is in progress");
    }
    const auto current = sessions_.find(session->key);
    if (current == sessions_.end() || current->second != session || session->state != live_state::streaming || session->op->done())
    {
        session->dialog_lock.unlock();
        return fail(failure::playback_not_streaming, "playback is not streaming");
    }
    const auto sequence = std::to_string(session->dialog.local_cseq() + 1);
    std::string body = "PLAY RTSP/1.0\r\nCSeq: " + sequence + "\r\nRange: npt=now-\r\n\r\n";
    if (action == "pause")
    {
        body = "PAUSE RTSP/1.0\r\nCSeq: " + sequence + "\r\nPauseTime: now\r\n\r\n";
    }
    else if (action == "seek")
    {
        body = "PLAY RTSP/1.0\r\nCSeq: " + sequence + "\r\nRange: npt=" + format_float(value) + "-\r\n\r\n";
    }
    else if (action == "scale")
    {
        body = "PLAY RTSP/1.0\r\nCSeq: " + sequence + "\r\nScale: " + format_float(value) + "\r\n\r\n";
    }
    std::uint32_t sent_sequence = 0;
    const auto response = sip_.dialog_request(session->dialog,
                                              "INFO",
                                              {{"Content-Type", "Application/MANSRTSP"}},
                                              body,
                                              session->remote,
                                              now() + playback_control_timeout,
                                              session->op->event(),
                                              &sent_sequence,
                                              yield);
    session->dialog_lock.unlock();
    if (!response)
    {
        return fail(response.error());
    }
    if (response->code != 200)
    {
        return fail(failure::playback_rejected, response->code, "device rejected playback control: SIP " + std::to_string(response->code));
    }
    const auto inner = trim(response->body);
    if (!inner.empty())
    {
        const auto all = lines(inner);
        const auto status = fields(all.front());
        bool matched = false;
        for (std::size_t index = 1; index < all.size(); ++index)
        {
            const auto colon = all[index].find(':');
            if (colon != std::string_view::npos && iequals(trim(all[index].substr(0, colon)), "CSeq"))
            {
                matched = trim(all[index].substr(colon + 1)) == std::to_string(sent_sequence);
            }
        }
        if (status.size() < 2 || status[0] != "RTSP/1.0" || status[1] != "200" || !matched)
        {
            return fail(failure::playback_rejected, "MANSRTSP response " + std::string(all.front()));
        }
    }
    return {};
}

void signaling_service::finish_playback(const std::shared_ptr<live_session>& session, bool send_bye)
{
    spawn(
        [this, session, send_bye](const yield_context& yield)
        {
            wait_any({&session->established}, forever, yield);
            const auto current = sessions_.find(session->key);
            if (current == sessions_.end() || current->second != session || session->state != live_state::streaming)
            {
                return;
            }
            session->state = live_state::stopping;
            revoke_stream(session->stream_id);
            if (send_bye)
            {
                this->send_bye(session, yield);
            }
            if (!wait_any({session->op->event()}, now() + playback_drain_timeout, yield))
            {
                spdlog::warn("playback drain deadline reached; transfer may be incomplete stream_id={}", session->stream_id);
            }
            if (const auto failed = cleanup(session, false, yield))
            {
                spdlog::warn("playback end cleanup failed stream_id={} error={}", session->stream_id, describe(*failed));
            }
        });
}

result<std::pair<std::string, std::string>> signaling_service::start_broadcast(const std::string& device_id, const yield_context& yield)
{
    boost::system::error_code parse_error;
    const auto address = boost::asio::ip::make_address(media_.server().media_ip, parse_error);
    if (parse_error || !address.is_v4() || address.is_unspecified() || address.is_multicast())
    {
        return fail(failure::media_failed, "broadcast requires an IPv4 media address");
    }
    if (const auto stored = store_->get_device(device_id); !stored)
    {
        return fail(stored.error());
    }
    if (stopping_device(device_id))
    {
        return fail(failure::device_stopping, "device is stopping");
    }
    const auto device = devices_.get_online(device_id, now());
    if (!device)
    {
        return fail(failure::device_offline, "device is offline");
    }
    if (broadcasts_.contains(device_id))
    {
        return fail(failure::broadcast_busy, "device broadcast is occupied");
    }
    const auto source_id = store_->next_broadcast_id(cfg_.sip_domain);
    if (!source_id)
    {
        return fail(source_id.error());
    }
    auto session = std::make_shared<broadcast_session>();
    session->device_id = device_id;
    session->source_id = *source_id;
    session->media_id = new_stream_token();
    session->sn = next_sn();
    session->op = operation::create(context_);
    broadcasts_[device_id] = session;
    spawn([this, session, device = *device](const yield_context& run_yield) { run_broadcast(session, device, run_yield); });
    wait_any({&session->result_event}, forever, yield);
    if (!session->result_error && !session->op->done())
    {
        return std::pair{session->media_id, session->upload_token};
    }
    auto cause = session->result_error ? *session->result_error : session->op->cause().value_or(canceled_error());
    session->op->cancel(cause);
    wait_any({&session->done}, forever, yield);
    return fail(join(cause, session->cleanup_error));
}

void signaling_service::run_broadcast(std::shared_ptr<broadcast_session> session, registered_device device, const yield_context& yield)
{
    const auto address = boost::asio::ip::make_address(media_.server().media_ip);
    const auto setup_deadline = now() + as_steady(cfg_.invite_timeout);
    json_writer identity;
    identity.begin_object().field("session_id", session->media_id).end_object();
    const auto created = media_.post_port("/gb28181/audio/create", identity.text(), setup_deadline, yield);
    result<void> outcome;
    if (!created)
    {
        outcome = fail(created.error());
    }
    else if (*created == 0 || *created % 2 != 0)
    {
        outcome = fail(failure::media_failed, "invalid audio create port");
    }
    broadcast_peer peer;
    if (outcome)
    {
        session->local = broadcast_endpoint{udp::endpoint(address, *created), udp::endpoint(address, static_cast<std::uint16_t>(*created + 1))};
        auto prepared = prepare_broadcast(session, device, setup_deadline, yield);
        if (prepared)
        {
            peer = *prepared;
        }
        else
        {
            outcome = fail(prepared.error());
        }
    }
    std::string token;
    if (outcome)
    {
        token = new_stream_token();
        json_writer configure;
        configure.begin_object()
            .field("remote_address", peer.endpoint.rtp.address().to_string())
            .field("rtcp_port", static_cast<unsigned>(peer.endpoint.rtcp.port()))
            .field("rtp_port", static_cast<unsigned>(peer.endpoint.rtp.port()))
            .field("session_id", session->media_id)
            .field("ssrc", static_cast<std::uint64_t>(peer.ssrc))
            .field("upload_token", token)
            .end_object();
        outcome = media_.post("/gb28181/audio/configure", configure.text(), 204, setup_deadline, yield);
    }
    if (!outcome)
    {
        session->op->cancel(outcome.error());
        session->result_error = outcome.error();
    }
    session->upload_token = token;
    session->result_ready = true;
    session->result_event.set();
    wait_any({session->op->event()}, forever, yield);
    if (created || !is_media_rejection(created.error()))
    {
        const auto deleted = media_.post("/gb28181/audio/delete", identity.text(), 204, media_.deadline(), yield);
        if (!deleted && !is_media_not_found(deleted.error()))
        {
            session->cleanup_error = deleted.error();
        }
    }
    if (const auto dialog = session->dialog)
    {
        dialog->answer_done.set();
        const auto cause = session->op->cause();
        if ((!cause || cause->code != failure::broadcast_remote_bye) && dialog->answered && dialog->dialog)
        {
            const auto response = sip_.dialog_request(
                dialog->dialog, "BYE", {}, {}, device.remote_endpoint, now() + as_steady(cfg_.bye_timeout), nullptr, nullptr, yield);
            if (!response || response->code != 200)
            {
                spdlog::warn("broadcast BYE failed source_id={} error={}",
                             session->source_id,
                             response ? "SIP " + std::to_string(response->code) : describe(response.error()));
            }
        }
    }
    if (const auto current = broadcasts_.find(session->device_id); current != broadcasts_.end() && current->second == session)
    {
        broadcasts_.erase(current);
    }
    session->done.set();
}

result<broadcast_peer> signaling_service::prepare_broadcast(const std::shared_ptr<broadcast_session>& session,
                                                            const registered_device& device,
                                                            steady_clock::time_point deadline,
                                                            const yield_context& yield)
{
    const auto body = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n<Notify><CmdType>Broadcast</CmdType><SN>" + std::to_string(session->sn) +
                      "</SN><SourceID>" + session->source_id + "</SourceID><TargetID>" + session->device_id + "</TargetID></Notify>\r\n";
    if (auto sent = send_manscdp(device, body, deadline, session->op->event(), yield); !sent)
    {
        return fail(sent.error());
    }
    bool business = false;
    bool invited = false;
    while (true)
    {
        const auto dialog = session->dialog;
        if (!business && session->business_event.is_set())
        {
            if (*session->business)
            {
                return fail(**session->business);
            }
            business = true;
        }
        if (!invited && session->invited.is_set())
        {
            invited = true;
        }
        if (invited && dialog->answer_done.is_set() && dialog->answer_error)
        {
            return fail(*dialog->answer_error);
        }
        if (business && invited && dialog->acked.is_set() && dialog->answer_done.is_set())
        {
            return dialog->peer;
        }
        if (session->op->done())
        {
            return fail(canceled_error());
        }
        if (now() >= deadline)
        {
            return fail(failure::deadline_exceeded, "context deadline exceeded");
        }
        wait_any({business ? nullptr : &session->business_event,
                  invited ? nullptr : &session->invited,
                  invited && !dialog->acked.is_set() ? &dialog->acked : nullptr,
                  invited && !dialog->answer_done.is_set() ? &dialog->answer_done : nullptr,
                  session->op->event()},
                 deadline,
                 yield);
    }
}

result<void> signaling_service::stop_broadcast(const std::string& device_id, const std::string& media_id, const yield_context& yield)
{
    const auto found = broadcasts_.find(device_id);
    if (found == broadcasts_.end() || found->second->media_id != media_id)
    {
        return fail(failure::broadcast_not_found, "broadcast does not exist");
    }
    const auto session = found->second;
    session->op->cancel(canceled_error());
    wait_any({&session->done}, forever, yield);
    if (session->cleanup_error)
    {
        return fail(*session->cleanup_error);
    }
    return {};
}

}    // namespace media_server::signaling
