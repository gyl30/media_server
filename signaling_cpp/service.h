#ifndef SIGNALING_CPP_SERVICE_H
#define SIGNALING_CPP_SERVICE_H

#include <map>
#include <set>
#include <deque>
#include <memory>
#include <string>
#include <vector>
#include <cstdint>
#include <utility>
#include <optional>
#include <functional>
#include <string_view>

#include <boost/asio/spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>

#include "signaling_cpp/config.h"
#include "signaling_cpp/gb/sdp.h"
#include "signaling_cpp/media_client.h"
#include "signaling_cpp/gb/manscdp.h"
#include "signaling_cpp/gb/registry.h"
#include "signaling_cpp/sip/sip_stack.h"
#include "signaling_cpp/gb/digest_auth.h"
#include "signaling_cpp/store/database.h"
#include "signaling_cpp/http/http_server.h"

namespace media_server::signaling
{

using yield_context = boost::asio::yield_context;

struct live_key
{
    std::string device_id;
    std::string channel_id;
    std::string history_id;

    auto operator<=>(const live_key&) const = default;
};

enum class live_state : std::uint8_t
{
    preparing,
    inviting,
    streaming,
    stopping,
};

[[nodiscard]] std::string_view live_state_name(live_state state);

struct live_session
{
    live_key key;
    std::string stream_id;
    std::uint16_t rtp_port{};
    std::uint32_t ssrc{};
    live_state state{live_state::preparing};
    std::shared_ptr<operation> op;
    async_event claimed;
    async_event established;
    async_event done;
    std::int64_t playback_duration{};
    async_mutex dialog_lock;
    sip_dialog_ref dialog;
    udp::endpoint remote;
    bool answered{};
};

struct live_view
{
    std::string stream_id;
    live_state state{};
};

struct broadcast_dialog
{
    const void* transaction{};
    broadcast_peer peer;
    std::uint32_t invite_cseq{};
    sip_dialog_ref dialog;
    bool answered{};
    std::optional<error> answer_error;
    async_event acked;
    async_event answer_done;
};

struct broadcast_session
{
    std::string device_id;
    std::string source_id;
    std::string media_id;
    std::int64_t sn{};
    std::optional<broadcast_endpoint> local;
    std::shared_ptr<operation> op;
    std::optional<std::optional<error>> business;
    async_event business_event;
    std::shared_ptr<broadcast_dialog> dialog;
    async_event invited;
    bool result_ready{};
    std::optional<error> result_error;
    std::string upload_token;
    async_event result_event;
    std::optional<error> cleanup_error;
    async_event done;
};

struct device_stop_snapshot
{
    std::vector<std::shared_ptr<live_session>> sessions;
    std::shared_ptr<broadcast_session> broadcast;
};

struct stream_token
{
    std::string stream_id;
    steady_clock::time_point expires_at;
};

struct push_run
{
    std::string stream_id;
    steady_clock::time_point verified_at;
};

struct rtsp_pull
{
    std::string source_id;
    std::string stream_id;
    std::string stream_name;
    bool starting{};
};

struct device_record
{
    std::string device_id;
    std::string name;
    std::string file_path;
    std::string address;
    std::string start_time;
    std::string end_time;
    std::string secrecy;
    std::string type;
    std::string recorder_id;
    std::string file_size;
};

struct device_query_result
{
    std::string failure;
    std::string body;
};

struct pending_device_query
{
    std::string device_id;
    std::string target_id;
    std::string command;
    std::optional<device_query_result> response;
    async_event response_event;
    std::int64_t expected{};
    std::optional<std::vector<device_record>> records;
};

struct playback_ticket
{
    std::string playback_id;
    std::string ps_url;
    system_clock::time_point expires_at;
    system_clock::time_point deadline;
};

struct playback_urls
{
    std::string stream_id;
    std::string token;
    system_clock::time_point expires_at;
    std::string rtmp_url;
    std::string rtsp_url;
    std::string flv_url;
    std::string hls_url;
    std::string whep_url;
};

class signaling_service final : public sip_request_handler
{
   public:
    signaling_service(boost::asio::io_context& context, config cfg, std::unique_ptr<database> store);

    void run(const yield_context& yield);
    void request_stop();
    [[nodiscard]] bool failed() const { return failed_; }

    void on_register(sip_request& request) override;
    void on_message(sip_request& request) override;
    void on_invite(sip_request& request) override;
    void on_ack(const sip_request* request, const void* transaction, const sip_dialog_ref& dialog, int code) override;
    void on_bye(sip_request& request) override;

   private:
    template <typename Function>
    void spawn(Function&& function);
    template <typename Function>
    void spawn_task(std::size_t& count, async_event& done, Function&& function);

    steady_clock::time_point now() const { return steady_clock::now(); }
    std::int64_t next_sn();
    bool stopping_device(std::string_view device_id) const;
    std::string sip_from() const;
    std::string sip_contact(std::string_view user) const;
    result<void> send_manscdp(
        const registered_device& device, const std::string& body, steady_clock::time_point deadline, async_event* cancel, const yield_context& yield);

    void handle_catalog(sip_request& request, const manscdp_document& document);
    void handle_device_query_response(sip_request& request, const manscdp_document& document);
    void handle_alarm(sip_request& request, const manscdp_document& document);
    void handle_broadcast_response(sip_request& request, const manscdp_document& document);
    void handle_playback_end(sip_request& request, std::string_view channel_id);
    void handle_remote_bye(sip_request& request);
    void enqueue_catalog(const registered_device& device);
    void run_catalog_queries(const yield_context& yield);
    void run_device_expiry(const yield_context& yield);
    void run_token_expiry(const yield_context& yield);
    void run_media_reconcile(const yield_context& yield);
    void reconcile_media(steady_clock::time_point deadline, const yield_context& yield);

    device_stop_snapshot begin_device_stop(const std::string& device_id);
    std::optional<error> stop_device_sessions(const device_stop_snapshot& stopped, const yield_context& yield);
    void finish_device_offline(const std::string& device_id, const device_stop_snapshot& stopped, const yield_context& yield);
    result<void> delete_device(const std::string& device_id, const yield_context& yield);

    result<live_view> start_live(const std::string& device_id, const std::string& channel_id, const yield_context& yield);
    result<std::uint16_t> prepare_receiver(const std::shared_ptr<live_session>& session, const yield_context& yield);
    result<live_view> invite(const std::shared_ptr<live_session>& session,
                             const registered_device& device,
                             const std::string& sdp,
                             const yield_context& yield);
    error finish_failed_start(const std::shared_ptr<live_session>& session, error cause, bool send_bye, const yield_context& yield);
    std::optional<error> cleanup(const std::shared_ptr<live_session>& session, bool send_bye, const yield_context& yield);
    void send_bye(const std::shared_ptr<live_session>& session, const yield_context& yield);
    void remove(const std::shared_ptr<live_session>& session);
    std::optional<error> stop_session(const std::shared_ptr<live_session>& session, steady_clock::time_point deadline, const yield_context& yield);
    void stop_matching(const std::function<bool(const live_session&)>& matches, steady_clock::time_point deadline, const yield_context& yield);
    void shutdown_live(const yield_context& yield);
    std::shared_ptr<live_session> dialog_session(const sip_request& request);
    std::shared_ptr<live_session> find_session(std::string_view stream_id, bool history);
    result<playback_ticket> start_playback(const std::string& device_id,
                                           const std::string& channel_id,
                                           std::int64_t start_time,
                                           std::int64_t end_time,
                                           gb_session purpose,
                                           int speed,
                                           const yield_context& yield);
    void run_playback(std::shared_ptr<live_session> session,
                      std::int64_t start_time,
                      std::int64_t end_time,
                      gb_session purpose,
                      int speed,
                      std::shared_ptr<std::optional<result<playback_ticket>>> prepared,
                      std::shared_ptr<async_event> prepared_event,
                      const yield_context& yield);
    result<void> control_playback(const std::string& id, const std::string& action, double value, const yield_context& yield);
    void finish_playback(const std::shared_ptr<live_session>& session, bool send_bye);

    result<std::pair<std::string, std::string>> start_broadcast(const std::string& device_id, const yield_context& yield);
    void run_broadcast(std::shared_ptr<broadcast_session> session, registered_device device, const yield_context& yield);
    result<broadcast_peer> prepare_broadcast(const std::shared_ptr<broadcast_session>& session,
                                             const registered_device& device,
                                             steady_clock::time_point deadline,
                                             const yield_context& yield);
    result<void> stop_broadcast(const std::string& device_id, const std::string& media_id, const yield_context& yield);

    bool media_ready(const std::string& stream_id) const;
    bool stream_running(const std::string& stream_id) const;
    void revoke_stream(const std::string& stream_id);
    void expire_tokens(steady_clock::time_point now);
    result<playback_urls> new_playback_urls(std::string_view live_id, std::string_view source_id, std::string_view push_device_id);
    std::string consume_stream_token(const std::string& value, const std::string& operation, const std::string& stream_id);

    result<std::string> start_source(const std::string& source_id, const yield_context& yield);
    result<void> stop_source(const std::string& source_id, std::string_view desired, const yield_context& yield);
    void resume_sources(const yield_context& yield);
    void shutdown_rtsp_pulls(const yield_context& yield);
    result<void> stop_push_device(const std::string& device_id, bool remove, const yield_context& yield);
    void shutdown_push_runs(const yield_context& yield);

    void register_routes();
    void write_device_error(http_response& response, const error& value);
    void write_source_error(http_response& response, std::string_view operation, std::string_view source_id, const error& value);
    void write_source_session_error(
        http_response& response, std::string_view operation, std::string_view source_id, std::string_view stream_name, const error& value);
    void write_device(json_writer& writer, const gb_device& device) const;
    void write_source(json_writer& writer, const rtsp_source& source) const;
    void write_push_device(json_writer& writer, const push_device& device, system_clock::time_point now) const;
    void write_push_urls(json_writer& writer, const std::string& credential) const;
    void write_playback_urls(json_writer& writer, const playback_urls& urls) const;
    void respond_push_device(http_response& response, const std::string& device_id, int status);

    void http_device_list(const http_request& request, http_response& response, const yield_context& yield);
    void http_device_create(const http_request& request, http_response& response, const yield_context& yield);
    void http_device_get(const http_request& request, http_response& response, const yield_context& yield);
    void http_device_delete(const http_request& request, http_response& response, const yield_context& yield);
    void http_channel_list(const http_request& request, http_response& response, const yield_context& yield);
    void http_catalog_query(const http_request& request, http_response& response, const yield_context& yield);
    void http_device_query(const http_request& request, http_response& response, const yield_context& yield);
    void http_record_query(const http_request& request, http_response& response, const yield_context& yield);
    void run_device_query(const http_request& request,
                          http_response& response,
                          const std::string& command,
                          const std::string& start_time,
                          const std::string& end_time,
                          const std::string& type,
                          const yield_context& yield);
    void http_ptz(const http_request& request, http_response& response, const yield_context& yield);
    void http_channel_play(const http_request& request, http_response& response, const yield_context& yield);
    void http_history_create(const http_request& request, http_response& response, gb_session session, const yield_context& yield);
    void http_playback_delete(const http_request& request, http_response& response, const yield_context& yield);
    void http_playback_control(const http_request& request, http_response& response, const yield_context& yield);
    void http_live_delete(const http_request& request, http_response& response, const yield_context& yield);
    void http_alarm_list(const http_request& request, http_response& response, const yield_context& yield);
    void http_talk_create(const http_request& request, http_response& response, const yield_context& yield);
    void http_talk_get(const http_request& request, http_response& response, const yield_context& yield);
    void http_talk_delete(const http_request& request, http_response& response, const yield_context& yield);
    void http_play(const http_request& request, http_response& response, const yield_context& yield);
    void http_verify(const http_request& request, http_response& response, const yield_context& yield);
    void http_source_list(const http_request& request, http_response& response, const yield_context& yield);
    void http_source_create(const http_request& request, http_response& response, const yield_context& yield);
    void http_source_patch(const http_request& request, http_response& response, const yield_context& yield);
    void http_source_delete(const http_request& request, http_response& response, const yield_context& yield);
    void http_source_start(const http_request& request, http_response& response, const yield_context& yield);
    void http_source_stop(const http_request& request, http_response& response, const yield_context& yield);
    void http_push_list(const http_request& request, http_response& response, const yield_context& yield);
    void http_push_create(const http_request& request, http_response& response, const yield_context& yield);
    void http_push_prepare(const http_request& request, http_response& response, const yield_context& yield);
    void http_push_get(const http_request& request, http_response& response, const yield_context& yield);
    void http_push_patch(const http_request& request, http_response& response, const yield_context& yield);
    void http_push_delete(const http_request& request, http_response& response, const yield_context& yield);
    void http_push_publish(const http_request& request, http_response& response, const yield_context& yield);
    void http_push_stop(const http_request& request, http_response& response, const yield_context& yield);
    void http_web(const http_request& request, http_response& response, const yield_context& yield);

    boost::asio::io_context& context_;
    config cfg_;
    std::unique_ptr<database> store_;
    sip_stack sip_;
    media_client media_;
    http_server http_;
    digest_authenticator auth_;
    device_registry devices_;
    channel_registry channels_;
    alarm_log alarms_;
    ssrc_allocator ssrcs_;
    std::uint32_t message_sn_{};
    std::deque<registered_device> catalog_queue_;
    async_event catalog_event_;
    std::map<std::int64_t, std::shared_ptr<pending_device_query>> pending_queries_;

    std::map<live_key, std::shared_ptr<live_session>> sessions_;
    std::set<std::string, std::less<>> stopping_devices_;
    std::map<live_key, std::shared_ptr<operation>> ptz_owners_;
    std::map<std::string, std::shared_ptr<broadcast_session>, std::less<>> broadcasts_;

    std::map<std::string, stream_token, std::less<>> tokens_;
    std::map<std::string, steady_clock::time_point, std::less<>> prepared_;
    std::map<std::string, push_run, std::less<>> push_runs_;
    std::map<std::string, rtsp_pull, std::less<>> rtsp_pulls_;
    std::set<std::string, std::less<>> ready_streams_;
    async_mutex source_operation_;
    std::size_t source_controls_{};
    bool source_control_closed_{};
    async_event source_controls_done_;

    std::shared_ptr<operation> run_;
    std::shared_ptr<operation> sip_run_;
    std::size_t http_tasks_{};
    async_event http_tasks_done_;
    std::size_t sip_tasks_{};
    async_event sip_tasks_done_;
    bool failed_{};
};

template <typename Function>
void signaling_service::spawn(Function&& function)
{
    boost::asio::spawn(context_, std::forward<Function>(function), boost::asio::detached);
}

template <typename Function>
void signaling_service::spawn_task(std::size_t& count, async_event& done, Function&& function)
{
    ++count;
    spawn(
        [&count, &done, function = std::forward<Function>(function)](const yield_context& yield)
        {
            function(yield);
            if (--count == 0)
            {
                done.set();
            }
        });
}

}    // namespace media_server::signaling

#endif
