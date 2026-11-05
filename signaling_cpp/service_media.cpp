#include <spdlog/spdlog.h>

#include "signaling_cpp/service.h"

namespace media_server::signaling
{
namespace
{

constexpr auto media_reconcile_interval = std::chrono::seconds(5);
constexpr auto push_registration_grace = std::chrono::seconds(3);

class mutex_guard
{
   public:
    mutex_guard(async_mutex& mutex, const boost::asio::yield_context& yield) : mutex_(mutex) { mutex_.lock(yield); }
    ~mutex_guard() { mutex_.unlock(); }
    mutex_guard(const mutex_guard&) = delete;
    mutex_guard& operator=(const mutex_guard&) = delete;

   private:
    async_mutex& mutex_;
};

}    // namespace

bool signaling_service::media_ready(const std::string& stream_id) const { return ready_streams_.contains(stream_id); }

bool signaling_service::stream_running(const std::string& stream_id) const
{
    for (const auto& [key, session] : sessions_)
    {
        if (session->stream_id == stream_id && key.history_id.empty() && session->state == live_state::streaming)
        {
            return !stopping_device(key.device_id);
        }
    }
    for (const auto& [source_id, pull] : rtsp_pulls_)
    {
        if (pull.stream_id == stream_id && !pull.starting)
        {
            return true;
        }
    }
    for (const auto& [device_id, run] : push_runs_)
    {
        if (run.stream_id == stream_id)
        {
            return true;
        }
    }
    return false;
}

void signaling_service::revoke_stream(const std::string& stream_id)
{
    std::erase_if(tokens_, [&stream_id](const auto& entry) { return entry.second.stream_id == stream_id; });
}

void signaling_service::expire_tokens(steady_clock::time_point current)
{
    std::erase_if(tokens_, [current](const auto& entry) { return current >= entry.second.expires_at; });
    std::erase_if(prepared_, [current](const auto& entry) { return current >= entry.second; });
}

void signaling_service::run_token_expiry(const yield_context& yield)
{
    while (!run_->done())
    {
        wait_any({run_->event()}, now() + std::chrono::seconds(1), yield);
        if (!run_->done())
        {
            expire_tokens(now());
        }
    }
}

result<playback_urls> signaling_service::new_playback_urls(std::string_view live_id, std::string_view source_id, std::string_view push_device_id)
{
    std::string stream_id;
    if (!live_id.empty())
    {
        if (const auto session = find_session(live_id, false))
        {
            stream_id = session->stream_id;
        }
    }
    else if (!source_id.empty())
    {
        if (const auto pull = rtsp_pulls_.find(source_id); pull != rtsp_pulls_.end())
        {
            stream_id = pull->second.stream_id;
        }
    }
    else if (!push_device_id.empty())
    {
        if (const auto run = push_runs_.find(push_device_id); run != push_runs_.end())
        {
            stream_id = run->second.stream_id;
        }
    }
    if (stream_id.empty() || !stream_running(stream_id))
    {
        return fail(failure::source_not_running, "source is not running");
    }
    if (live_id.empty() && !media_ready(stream_id))
    {
        return fail(failure::media_not_ready, "media source is not ready");
    }
    const auto value = new_stream_token();
    const auto ttl = std::chrono::duration_cast<steady_clock::duration>(cfg_.token_ttl);
    tokens_[value] = stream_token{stream_id, now() + ttl};
    const auto& server = media_.server();
    const auto origin = server.public_http_origin();
    const auto path = "/" + stream_id + "/" + value;
    playback_urls urls{
        stream_id,
        value,
        system_clock::now() + std::chrono::duration_cast<system_clock::duration>(ttl),
        "rtmp://" + server.host_port(server.rtmp_port) + path,
        "rtsp://" + server.host_port(server.rtsp_port) + path,
        origin + path + ".flv",
        origin + "/play/hls" + path + "/index.m3u8",
        origin + "/play/whep" + path,
    };
    spdlog::info("play URLs issued stream_id={} token={} expires_at={} rtmp_url={} rtsp_url={} flv_url={} hls_url={} whep_url={}",
                 stream_id,
                 value,
                 format_rfc3339(urls.expires_at),
                 urls.rtmp_url,
                 urls.rtsp_url,
                 urls.flv_url,
                 urls.hls_url,
                 urls.whep_url);
    return urls;
}

std::string signaling_service::consume_stream_token(const std::string& value, const std::string& operation, const std::string& stream_id)
{
    if (operation == "publish")
    {
        if (value != stream_id)
        {
            return "publish_identity_mismatch";
        }
        const auto device_id = store_->consume_push_credential(value, unix_milli(system_clock::now()));
        if (!device_id)
        {
            spdlog::error("push credential consume failed error={}", describe(device_id.error()));
            return "credential_store_failed";
        }
        if (device_id->empty())
        {
            return "push_credential_unavailable";
        }
        push_runs_[*device_id] = push_run{value, now()};
        return {};
    }
    const auto token = tokens_.find(value);
    if (token == tokens_.end())
    {
        return "token_not_found";
    }
    if (now() >= token->second.expires_at)
    {
        return "token_expired";
    }
    if (token->second.stream_id != stream_id)
    {
        return "stream_id_mismatch";
    }
    for (const auto& [key, session] : sessions_)
    {
        if (key.history_id != stream_id)
        {
            continue;
        }
        if (stopping_device(key.device_id) || session->state != live_state::preparing || session->op->done())
        {
            return "playback_not_prepared";
        }
        tokens_.erase(token);
        session->claimed.set();
        return {};
    }
    if (!stream_running(stream_id))
    {
        return "source_not_running";
    }
    tokens_.erase(token);
    return {};
}

result<std::string> signaling_service::start_source(const std::string& source_id, const yield_context& yield)
{
    mutex_guard operation(source_operation_, yield);
    const auto source = store_->set_desired_state(source_id, source_running);
    if (!source)
    {
        return fail(source.error());
    }
    if (rtsp_pulls_.contains(source_id))
    {
        return fail(failure::rtsp_pull_exists, "RTSP pull already exists");
    }
    const rtsp_pull pull{source_id, new_uuid_v4(), source->stream_name, true};
    rtsp_pulls_[source_id] = pull;
    json_writer command;
    command.begin_object().field("stream_id", pull.stream_id).field("url", source->url);
    if (source->url.starts_with("http://") && !source->password.empty())
    {
        command.field("token", source->password);
    }
    else if (!source->username.empty())
    {
        command.field("username", source->username).field("password", source->password);
    }
    command.end_object();
    const auto created = media_.post("/pull/create", command.text(), 201, media_.deadline(), yield);
    if (!created)
    {
        if (const auto current = rtsp_pulls_.find(source_id); current != rtsp_pulls_.end())
        {
            revoke_stream(current->second.stream_id);
            rtsp_pulls_.erase(current);
        }
        return fail(created.error());
    }
    if (const auto current = rtsp_pulls_.find(source_id); current != rtsp_pulls_.end())
    {
        current->second.starting = false;
    }
    spdlog::info("rtsp pull started source_id={} stream_name={} stream_id={}", source_id, pull.stream_name, pull.stream_id);
    return pull.stream_id;
}

result<void> signaling_service::stop_source(const std::string& source_id, std::string_view desired, const yield_context& yield)
{
    mutex_guard operation(source_operation_, yield);
    if (const auto source = store_->set_desired_state(source_id, desired); !source)
    {
        return fail(source.error());
    }
    const auto found = rtsp_pulls_.find(source_id);
    if (found == rtsp_pulls_.end())
    {
        return {};
    }
    const auto pull = found->second;
    rtsp_pulls_.erase(found);
    revoke_stream(pull.stream_id);
    if (auto deleted = media_.delete_receiver(pull.stream_id, media_.deadline(), yield); !deleted && !is_media_not_found(deleted.error()))
    {
        return deleted;
    }
    spdlog::info("rtsp pull stopped source_id={} stream_name={} stream_id={}", source_id, pull.stream_name, pull.stream_id);
    return {};
}

void signaling_service::resume_sources(const yield_context& yield)
{
    if (source_control_closed_)
    {
        return;
    }
    ++source_controls_;
    const auto sources = store_->list_sources();
    if (!sources)
    {
        spdlog::warn("resume sources failed error={}", describe(sources.error()));
    }
    else
    {
        for (const auto& source : *sources)
        {
            if (source.desired_state != source_running)
            {
                continue;
            }
            if (const auto started = start_source(source.source_id, yield); !started)
            {
                spdlog::warn(
                    "resume source failed source_id={} stream_name={} error={}", source.source_id, source.stream_name, describe(started.error()));
            }
        }
    }
    if (--source_controls_ == 0)
    {
        source_controls_done_.set();
    }
}

void signaling_service::shutdown_rtsp_pulls(const yield_context& yield)
{
    source_control_closed_ = true;
    while (source_controls_ != 0)
    {
        source_controls_done_ = async_event();
        wait_any({&source_controls_done_}, steady_clock::time_point::max(), yield);
    }
    auto pulls = std::move(rtsp_pulls_);
    rtsp_pulls_.clear();
    for (const auto& [source_id, pull] : pulls)
    {
        revoke_stream(pull.stream_id);
    }
    if (pulls.empty())
    {
        return;
    }
    auto remaining = std::make_shared<std::size_t>(pulls.size());
    auto finished = std::make_shared<async_event>();
    for (const auto& [source_id, pull] : pulls)
    {
        spawn(
            [this, pull, remaining, finished](const yield_context& delete_yield)
            {
                if (const auto deleted = media_.delete_receiver(pull.stream_id, media_.deadline(), delete_yield); !deleted)
                {
                    spdlog::warn("rtsp pull shutdown failed stream_name={} source_id={} error={}",
                                 pull.stream_name,
                                 pull.source_id,
                                 describe(deleted.error()));
                }
                if (--*remaining == 0)
                {
                    finished->set();
                }
            });
    }
    wait_any({finished.get()}, steady_clock::time_point::max(), yield);
}

result<void> signaling_service::stop_push_device(const std::string& device_id, bool remove_device, const yield_context& yield)
{
    const auto operation_name = remove_device ? "delete" : "stop";
    const auto outcome = [&]() -> result<void>
    {
        mutex_guard operation(source_operation_, yield);
        if (const auto device = store_->get_push_device(device_id); !device)
        {
            return fail(device.error());
        }
        if (remove_device)
        {
            if (auto deleted = store_->delete_push_device(device_id); !deleted)
            {
                return deleted;
            }
        }
        const auto found = push_runs_.find(device_id);
        if (found == push_runs_.end())
        {
            return {};
        }
        const auto run = found->second;
        push_runs_.erase(found);
        revoke_stream(run.stream_id);
        spdlog::info("push run stopping device_id={} stream_id={}", device_id, run.stream_id);
        if (auto deleted = media_.delete_receiver(run.stream_id, media_.deadline(), yield); !deleted && !is_media_not_found(deleted.error()))
        {
            return deleted;
        }
        return {};
    }();
    if (!outcome)
    {
        spdlog::warn("push device operation failed operation={} device_id={} error={}", operation_name, device_id, describe(outcome.error()));
    }
    else
    {
        spdlog::info("push device operation completed operation={} device_id={}", operation_name, device_id);
    }
    return outcome;
}

void signaling_service::shutdown_push_runs(const yield_context& yield)
{
    std::vector<std::string> devices;
    for (const auto& [device_id, run] : push_runs_)
    {
        devices.push_back(device_id);
    }
    for (const auto& device_id : devices)
    {
        if (const auto stopped = stop_push_device(device_id, false, yield); !stopped)
        {
            spdlog::warn("push shutdown failed device_id={} error={}", device_id, describe(stopped.error()));
        }
    }
}

void signaling_service::run_media_reconcile(const yield_context& yield)
{
    while (!run_->done())
    {
        wait_any({run_->event()}, now() + media_reconcile_interval, yield);
        if (run_->done())
        {
            return;
        }
        reconcile_media(now() + media_reconcile_interval, yield);
    }
}

void signaling_service::reconcile_media(steady_clock::time_point deadline, const yield_context& yield)
{
    stop_matching(
        [](const live_session& session)
        {
            if (!session.key.history_id.empty() && session.state == live_state::streaming && session.op->done())
            {
                spdlog::warn("playback application deadline reached; transfer may be incomplete stream_id={} error={}",
                             session.stream_id,
                             describe(*session.op->cause()));
                return true;
            }
            return false;
        },
        deadline,
        yield);
    std::vector<std::shared_ptr<broadcast_session>> broadcasts;
    for (const auto& [device_id, session] : broadcasts_)
    {
        if (session->local && !session->op->done())
        {
            broadcasts.push_back(session);
        }
    }
    for (const auto& session : broadcasts)
    {
        json_writer identity;
        identity.begin_object().field("session_id", session->media_id).end_object();
        const auto status = media_.post("/gb28181/audio/status", identity.text(), 204, media_.deadline(deadline), yield);
        if (status)
        {
            continue;
        }
        if (const auto current = broadcasts_.find(session->device_id); current != broadcasts_.end() && current->second == session)
        {
            session->op->cancel(status.error());
        }
        spdlog::warn("talk control lease failed talk_id={} error={}", session->media_id, describe(status.error()));
    }
    const auto current = now();
    std::vector<std::shared_ptr<live_session>> lives;
    for (const auto& [key, session] : sessions_)
    {
        if (session->state == live_state::streaming || (!key.history_id.empty() && session->state == live_state::stopping))
        {
            lives.push_back(session);
        }
    }
    std::vector<rtsp_pull> pulls;
    for (const auto& [source_id, pull] : rtsp_pulls_)
    {
        if (!pull.starting)
        {
            pulls.push_back(pull);
        }
    }
    std::map<std::string, push_run> pushes;
    for (const auto& [device_id, run] : push_runs_)
    {
        if (current - run.verified_at > push_registration_grace)
        {
            pushes.emplace(device_id, run);
        }
    }
    const auto receivers = media_.list_receivers(media_.deadline(deadline), yield);
    if (!receivers)
    {
        if (!run_->done())
        {
            spdlog::warn("media reconcile failed error={}", describe(receivers.error()));
        }
        return;
    }
    std::set<std::string, std::less<>> running;
    std::set<std::string, std::less<>> ready;
    for (const auto& receiver : *receivers)
    {
        running.insert(receiver.stream_id);
        if (receiver.ready)
        {
            ready.insert(receiver.stream_id);
        }
    }
    ready_streams_ = std::move(ready);
    std::set<const live_session*> ended;
    for (const auto& session : lives)
    {
        if (!running.contains(session->stream_id))
        {
            ended.insert(session.get());
        }
    }
    if (!ended.empty())
    {
        stop_matching(
            [&ended](const live_session& session)
            {
                if (ended.contains(&session))
                {
                    spdlog::info("live ended on media server stream_id={}", session.stream_id);
                    return true;
                }
                return false;
            },
            deadline,
            yield);
    }
    for (const auto& pull : pulls)
    {
        if (running.contains(pull.stream_id))
        {
            continue;
        }
        const auto found = rtsp_pulls_.find(pull.source_id);
        if (found == rtsp_pulls_.end() || found->second.stream_id != pull.stream_id || found->second.starting)
        {
            continue;
        }
        rtsp_pulls_.erase(found);
        revoke_stream(pull.stream_id);
        spdlog::info("rtsp pull ended on media server source_id={} stream_name={}", pull.source_id, pull.stream_name);
    }
    for (const auto& [device_id, expected] : pushes)
    {
        if (running.contains(expected.stream_id))
        {
            continue;
        }
        if (const auto found = push_runs_.find(device_id); found != push_runs_.end() && found->second.stream_id == expected.stream_id)
        {
            push_runs_.erase(found);
            revoke_stream(expected.stream_id);
            spdlog::info("push ended on media server device_id={} stream_id={}", device_id, expected.stream_id);
        }
    }
    std::set<std::string, std::less<>> known;
    for (const auto& [key, session] : sessions_)
    {
        known.insert(session->stream_id);
    }
    for (const auto& [source_id, pull] : rtsp_pulls_)
    {
        known.insert(pull.stream_id);
    }
    for (const auto& [device_id, run] : push_runs_)
    {
        known.insert(run.stream_id);
    }
    for (const auto& receiver : *receivers)
    {
        if (known.contains(receiver.stream_id))
        {
            continue;
        }
        spdlog::warn("deleting orphan media receiver stream_id={}", receiver.stream_id);
        if (const auto deleted = media_.delete_receiver(receiver.stream_id, media_.deadline(deadline), yield);
            !deleted && !is_media_not_found(deleted.error()))
        {
            spdlog::warn("orphan media receiver delete failed stream_id={} error={}", receiver.stream_id, describe(deleted.error()));
        }
    }
}

}    // namespace media_server::signaling
