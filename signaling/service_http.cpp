#include <limits>

#include <spdlog/spdlog.h>

#include "signaling/service.h"
#include "signaling/web_assets.h"

namespace media_server::signaling
{
namespace
{

constexpr auto push_credential_ttl = std::chrono::minutes(5);
constexpr auto forever = steady_clock::time_point::max();

class source_control_guard
{
   public:
    source_control_guard(std::size_t& count, async_event& done) : count_(count), done_(done) { ++count_; }
    ~source_control_guard()
    {
        if (--count_ == 0)
        {
            done_.set();
        }
    }
    source_control_guard(const source_control_guard&) = delete;
    source_control_guard& operator=(const source_control_guard&) = delete;

   private:
    std::size_t& count_;
    async_event& done_;
};

std::optional<std::string> optional_string(const json_object& object, std::string_view key, bool& valid)
{
    std::string value;
    const auto state = object.string(key, value);
    if (state == json_field_state::missing)
    {
        return std::nullopt;
    }
    if (state != json_field_state::present)
    {
        valid = false;
        return std::nullopt;
    }
    return value;
}

bool string_field(const json_object& object, std::string_view key, std::string& output)
{
    const auto state = object.string(key, output);
    return state != json_field_state::invalid;
}

bool integer_field(const json_object& object, std::string_view key, std::int64_t& output)
{
    const auto state = object.integer(key, output);
    return state != json_field_state::invalid;
}

bool valid_record_time(std::string_view value)
{
    if (value.size() != 19 || value[4] != '-' || value[7] != '-' || value[10] != 'T' || value[13] != ':' || value[16] != ':')
    {
        return false;
    }
    const auto number = [value](std::size_t offset, std::size_t length) -> std::optional<int>
    {
        const auto part = value.substr(offset, length);
        if (part.find_first_not_of("0123456789") != std::string_view::npos)
        {
            return std::nullopt;
        }
        return static_cast<int>(*parse_unsigned(part, 9999));
    };
    const auto year = number(0, 4);
    const auto month = number(5, 2);
    const auto day = number(8, 2);
    const auto hour = number(11, 2);
    const auto minute = number(14, 2);
    const auto second = number(17, 2);
    if (!year || !month || !day || !hour || !minute || !second || *month < 1 || *month > 12 || *hour > 23 || *minute > 59 || *second > 59)
    {
        return false;
    }
    static constexpr std::array<int, 12> days = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (*year % 4 == 0 && *year % 100 != 0) || *year % 400 == 0;
    const auto limit = days[static_cast<std::size_t>(*month - 1)] + (*month == 2 && leap ? 1 : 0);
    return *day >= 1 && *day <= limit;
}

bool is_loopback(const tcp::endpoint& endpoint)
{
    const auto address = endpoint.address();
    if (address.is_v6() && address.to_v6().is_v4_mapped())
    {
        return boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, address.to_v6()).is_loopback();
    }
    return address.is_loopback();
}

void no_store(http_response& response) { response.set_header("Cache-Control", "no-store"); }

}    // namespace

void signaling_service::register_routes()
{
    const auto bind = [this](auto method)
    {
        return [this, method](const http_request& request, http_response& response, const yield_context& yield)
        { (this->*method)(request, response, yield); };
    };
    http_.handle("GET /api/sources", bind(&signaling_service::http_source_list));
    http_.handle("POST /api/sources", bind(&signaling_service::http_source_create));
    http_.handle("PATCH /api/sources/{source_id}", bind(&signaling_service::http_source_patch));
    http_.handle("DELETE /api/sources/{source_id}", bind(&signaling_service::http_source_delete));
    http_.handle("POST /api/sources/{source_id}/start", bind(&signaling_service::http_source_start));
    http_.handle("POST /api/sources/{source_id}/stop", bind(&signaling_service::http_source_stop));
    http_.handle("GET /api/devices", bind(&signaling_service::http_device_list));
    http_.handle("POST /api/devices", bind(&signaling_service::http_device_create));
    http_.handle("GET /api/devices/{device_id}", bind(&signaling_service::http_device_get));
    http_.handle("DELETE /api/devices/{device_id}", bind(&signaling_service::http_device_delete));
    http_.handle("GET /api/devices/{device_id}/channels", bind(&signaling_service::http_channel_list));
    http_.handle("POST /api/devices/{device_id}/catalog", bind(&signaling_service::http_catalog_query));
    http_.handle("POST /api/devices/{device_id}/query", bind(&signaling_service::http_device_query));
    http_.handle("POST /api/devices/{device_id}/talk", bind(&signaling_service::http_talk_create));
    http_.handle("GET /api/devices/{device_id}/talk", bind(&signaling_service::http_talk_get));
    http_.handle("DELETE /api/devices/{device_id}/talk", bind(&signaling_service::http_talk_delete));
    http_.handle("POST /api/devices/{device_id}/channels/{channel_id}/presets/query", bind(&signaling_service::http_device_query));
    http_.handle("POST /api/devices/{device_id}/channels/{channel_id}/records/query", bind(&signaling_service::http_record_query));
    http_.handle("POST /api/devices/{device_id}/channels/{channel_id}/ptz", bind(&signaling_service::http_ptz));
    http_.handle("POST /api/devices/{device_id}/channels/{channel_id}/play", bind(&signaling_service::http_channel_play));
    http_.handle("POST /api/devices/{device_id}/channels/{channel_id}/playback",
                 [this](const http_request& request, http_response& response, const yield_context& yield)
                 { http_history_create(request, response, gb_session::playback, yield); });
    http_.handle("POST /api/devices/{device_id}/channels/{channel_id}/download",
                 [this](const http_request& request, http_response& response, const yield_context& yield)
                 { http_history_create(request, response, gb_session::download, yield); });
    http_.handle("DELETE /api/playbacks/{playback_id}", bind(&signaling_service::http_playback_delete));
    http_.handle("POST /api/playbacks/{playback_id}/{action}", bind(&signaling_service::http_playback_control));
    http_.handle("GET /api/alarms/since/{cursor}", bind(&signaling_service::http_alarm_list));
    http_.handle("POST /api/play", bind(&signaling_service::http_play));
    http_.handle("POST /internal/verify", bind(&signaling_service::http_verify));
    http_.handle("GET /api/push-devices", bind(&signaling_service::http_push_list));
    http_.handle("POST /api/push-devices", bind(&signaling_service::http_push_create));
    http_.handle("POST /api/push-devices/credentials", bind(&signaling_service::http_push_prepare));
    http_.handle("GET /api/push-devices/{id}", bind(&signaling_service::http_push_get));
    http_.handle("PATCH /api/push-devices/{id}", bind(&signaling_service::http_push_patch));
    http_.handle("DELETE /api/push-devices/{id}", bind(&signaling_service::http_push_delete));
    http_.handle("POST /api/push-devices/{id}/publish", bind(&signaling_service::http_push_publish));
    http_.handle("POST /api/push-devices/{id}/stop", bind(&signaling_service::http_push_stop));
    http_.handle("DELETE /api/lives/{live_id}", bind(&signaling_service::http_live_delete));
    http_.handle("GET /{$}", bind(&signaling_service::http_web));
    http_.handle("GET /{asset}", bind(&signaling_service::http_web));
}

void signaling_service::write_device_error(http_response& response, const error& value)
{
    switch (value.code)
    {
        case failure::device_not_found:
            write_http_error(response, 404, "device_not_found");
            return;
        case failure::device_exists:
            write_http_error(response, 409, "device_exists");
            return;
        case failure::invalid_device:
            write_http_error(response, 400, "invalid_request");
            return;
        case failure::device_stopping:
            write_http_error(response, 409, "device_stopping");
            return;
        default:
            spdlog::error("device store failed error={}", describe(value));
            write_http_error(response, 500, "device_store_failed");
    }
}

void signaling_service::write_device(json_writer& writer, const gb_device& device) const
{
    writer.begin_object().field("device_id", device.device_id).field("name", device.name);
    bool online = false;
    std::optional<system_clock::time_point> last_seen;
    if (const auto* registration = devices_.get(device.device_id))
    {
        online = registration->online && now() < registration->expires_at;
        last_seen = registration->last_heartbeat_wall;
    }
    writer.field("online", online);
    if (last_seen)
    {
        writer.field("last_seen", format_rfc3339(*last_seen));
    }
    writer.end_object();
}

void signaling_service::http_device_list(const http_request&, http_response& response, const yield_context&)
{
    const auto devices = store_->list_devices();
    if (!devices)
    {
        write_device_error(response, devices.error());
        return;
    }
    json_writer writer;
    writer.begin_object().key("devices").begin_array();
    for (const auto& device : *devices)
    {
        write_device(writer, device);
    }
    writer.end_array().end_object();
    write_json(response, 200, writer);
}

void signaling_service::http_device_create(const http_request& request, http_response& response, const yield_context&)
{
    const auto command = decode_json(request, {"device_id", "name"});
    gb_device device;
    if (!command || !string_field(*command, "device_id", device.device_id) || !string_field(*command, "name", device.name))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (const auto created = store_->create_device(device); !created)
    {
        write_device_error(response, created.error());
        return;
    }
    json_writer writer;
    write_device(writer, device);
    write_json(response, 201, writer);
}

void signaling_service::http_device_get(const http_request& request, http_response& response, const yield_context&)
{
    const auto device = store_->get_device(request.path_value("device_id"));
    if (!device)
    {
        write_device_error(response, device.error());
        return;
    }
    json_writer writer;
    write_device(writer, *device);
    write_json(response, 200, writer);
}

void signaling_service::http_device_delete(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto device_id = request.path_value("device_id");
    const auto deleted = delete_device(device_id, yield);
    if (!deleted)
    {
        if (deleted.error().code == failure::device_not_found || deleted.error().code == failure::device_stopping)
        {
            write_device_error(response, deleted.error());
            return;
        }
        spdlog::error("device delete failed device_id={} error={}", device_id, describe(deleted.error()));
        write_http_error(response, 502, "device_delete_failed");
        return;
    }
    write_status(response, 204);
}

void signaling_service::http_channel_list(const http_request& request, http_response& response, const yield_context&)
{
    const auto device_id = request.path_value("device_id");
    if (!valid_digits(device_id, 20))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (const auto device = store_->get_device(device_id); !device)
    {
        write_device_error(response, device.error());
        return;
    }
    json_writer writer;
    writer.begin_object().key("channels").begin_array();
    for (const auto& item : channels_.list(device_id))
    {
        writer.begin_object()
            .field("device_id", item.device_id)
            .field("channel_id", item.id)
            .field("name", item.name)
            .field("parent_id", item.parent_id)
            .field("status", item.status);
        if (const auto live = sessions_.find(live_key{item.device_id, item.id, {}}); live != sessions_.end())
        {
            const auto& session = *live->second;
            writer.key("live")
                .begin_object()
                .field("live_id", session.stream_id)
                .field("state", live_state_name(session.state))
                .field("media_ready", session.state == live_state::streaming && media_ready(session.stream_id))
                .end_object();
        }
        writer.end_object();
    }
    writer.end_array().end_object();
    write_json(response, 200, writer);
}

void signaling_service::http_catalog_query(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto device_id = request.path_value("device_id");
    if (!valid_digits(device_id, 20))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (const auto device = store_->get_device(device_id); !device)
    {
        write_device_error(response, device.error());
        return;
    }
    if (stopping_device(device_id))
    {
        write_http_error(response, 409, "device_stopping");
        return;
    }
    const auto device = devices_.get_online(device_id, now());
    if (!device)
    {
        write_http_error(response, 409, "device_offline");
        return;
    }
    const auto sn = next_sn();
    channels_.begin_query(device_id, sn, now());
    const auto deadline = now() + std::chrono::seconds(5);
    if (const auto sent = send_manscdp(*device, manscdp_query("Catalog", sn, device_id), deadline, nullptr, yield); !sent)
    {
        channels_.cancel_query(device_id, sn);
        if (now() >= deadline)
        {
            write_http_error(response, 504, "catalog_query_timeout");
            return;
        }
        spdlog::warn("Catalog query failed device_id={} error={}", device_id, describe(sent.error()));
        write_http_error(response, 502, "catalog_query_failed");
        return;
    }
    json_writer writer;
    writer.begin_object().field("device_id", device_id).field("sn", sn).field("status", "accepted").end_object();
    write_json(response, 202, writer);
}

void signaling_service::http_device_query(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto device_id = request.path_value("device_id");
    const auto channel_id = request.path_value("channel_id");
    std::string command = channel_id.empty() ? std::string() : "PresetQuery";
    bool valid = valid_digits(device_id, 20) && (channel_id.empty() || valid_digits(channel_id, 20));
    if (valid && channel_id.empty())
    {
        const auto body = decode_json(request, {"command"});
        valid = body && string_field(*body, "command", command) && (command == "DeviceInfo" || command == "DeviceStatus");
    }
    if (!valid)
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    run_device_query(request, response, command, {}, {}, {}, yield);
}

void signaling_service::http_record_query(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto body = decode_json(request, {"start_time", "end_time", "type"});
    std::string start_time;
    std::string end_time;
    std::string type;
    if (!valid_digits(request.path_value("device_id"), 20) || !valid_digits(request.path_value("channel_id"), 20) || !body ||
        !string_field(*body, "start_time", start_time) || !string_field(*body, "end_time", end_time) || !string_field(*body, "type", type))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (!valid_record_time(start_time) || !valid_record_time(end_time) || start_time >= end_time ||
        (type != "time" && type != "alarm" && type != "manual" && type != "all"))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    run_device_query(request, response, "RecordInfo", start_time, end_time, type, yield);
}

void signaling_service::run_device_query(const http_request& request,
                                         http_response& response,
                                         const std::string& command,
                                         const std::string& start_time,
                                         const std::string& end_time,
                                         const std::string& type,
                                         const yield_context& yield)
{
    const auto device_id = request.path_value("device_id");
    const auto channel_id = request.path_value("channel_id");
    if (const auto stored = store_->get_device(device_id); !stored)
    {
        write_device_error(response, stored.error());
        return;
    }
    if (stopping_device(device_id))
    {
        write_http_error(response, 409, "device_stopping");
        return;
    }
    const auto device = devices_.get_online(device_id, now());
    if (!device)
    {
        write_http_error(response, 409, "device_offline");
        return;
    }
    if (!channel_id.empty() && channels_.get(device_id, channel_id) == nullptr)
    {
        write_http_error(response, 404, "channel_not_found");
        return;
    }
    const auto sn = next_sn();
    const auto target_id = channel_id.empty() ? device_id : channel_id;
    auto pending = std::make_shared<pending_device_query>();
    pending->device_id = device_id;
    pending->target_id = target_id;
    pending->command = command;
    pending_queries_[sn] = pending;
    const auto deadline = now() + std::chrono::seconds(command == "RecordInfo" ? 15 : 5);
    auto sent = send_manscdp(*device, manscdp_query(command, sn, target_id, start_time, end_time, type), deadline, nullptr, yield);
    if (sent)
    {
        wait_any({&pending->response_event}, deadline, yield);
    }
    if (const auto found = pending_queries_.find(sn); found != pending_queries_.end() && found->second == pending)
    {
        pending_queries_.erase(found);
    }
    if (sent && pending->response && now() < deadline)
    {
        if (!pending->response->failure.empty())
        {
            write_http_error(response, 422, pending->response->failure);
            return;
        }
        response.status = 200;
        response.set_header("Content-Type", "application/json");
        response.body = pending->response->body;
        return;
    }
    if (now() >= deadline)
    {
        write_http_error(response, 504, "device_query_timeout");
        return;
    }
    spdlog::warn(
        "Device query failed device_id={} command={} error={}", device_id, command, sent ? std::string("no response") : describe(sent.error()));
    write_http_error(response, 502, "device_query_failed");
}

void signaling_service::http_ptz(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto device_id = request.path_value("device_id");
    const auto channel_id = request.path_value("channel_id");
    const auto body = decode_json(request, {"command", "speed", "preset_id"});
    std::string command;
    if (!valid_digits(device_id, 20) || !valid_digits(channel_id, 20) || !body || !string_field(*body, "command", command))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const bool preset = command == "preset_set" || command == "preset_goto" || command == "preset_remove";
    std::string_view parameter = "speed";
    if (preset)
    {
        parameter = "preset_id";
        if (body->has("speed") || !body->has(parameter))
        {
            write_http_error(response, 400, "invalid_request");
            return;
        }
    }
    else if (body->has("preset_id"))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    std::int64_t value = 0;
    if (body->has(parameter) &&
        (!integer_field(*body, parameter, value) || value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max()))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto encoded = encode_ptz(command, value);
    if (!encoded)
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const live_key key{device_id, channel_id, {}};
    const auto write_ptz =
        [&](int status, std::string_view name, std::string_view start, std::string_view stop, std::int64_t preset_id, bool accepted)
    {
        json_writer writer;
        writer.begin_object().field("device_id", device_id).field("channel_id", channel_id).field("command", name);
        if (!start.empty())
        {
            writer.field("start", start);
        }
        if (!stop.empty())
        {
            writer.field("stop", stop);
        }
        if (preset_id != 0)
        {
            writer.field("preset_id", preset_id);
        }
        if (accepted)
        {
            writer.field("accepted", true);
        }
        writer.field("physical_result", "unconfirmed").end_object();
        write_json(response, status, writer);
    };
    if (const auto owner = ptz_owners_.find(key); owner != ptz_owners_.end())
    {
        if (command != "stop")
        {
            write_http_error(response, 409, "ptz_busy");
            return;
        }
        owner->second->cancel(error{failure::canceled, 0, "context canceled"});
        write_ptz(202, "stop", {}, "requested", 0, false);
        return;
    }
    if (const auto stored = store_->get_device(device_id); !stored)
    {
        write_device_error(response, stored.error());
        return;
    }
    if (stopping_device(device_id))
    {
        write_http_error(response, 409, "device_stopping");
        return;
    }
    const auto device = devices_.get_online(device_id, now());
    if (!device)
    {
        write_http_error(response, 409, "device_offline");
        return;
    }
    if (channels_.get(device_id, channel_id) == nullptr)
    {
        write_http_error(response, 404, "channel_not_found");
        return;
    }
    auto action = operation::create(context_);
    ptz_owners_[key] = action;
    const auto release = [&]
    {
        if (const auto owner = ptz_owners_.find(key); owner != ptz_owners_.end() && owner->second == action)
        {
            ptz_owners_.erase(owner);
        }
        action->cancel(error{failure::canceled, 0, "context canceled"});
    };
    std::optional<error> start_error;
    if (command != "stop")
    {
        const auto start_deadline = now() + (preset ? std::chrono::milliseconds(1500) : std::chrono::milliseconds(300));
        if (action->done())
        {
            start_error = action->cause();
        }
        else if (auto sent = send_manscdp(*device, manscdp_ptz(next_sn(), channel_id, *encoded), start_deadline, action->event(), yield); !sent)
        {
            start_error = sent.error();
        }
        else if (!preset)
        {
            wait_any({action->event()}, start_deadline, yield);
        }
    }
    if (preset)
    {
        if (!start_error && action->done())
        {
            start_error = action->cause();
        }
        if (!start_error)
        {
            release();
            write_ptz(200, command, {}, {}, value, true);
            return;
        }
    }
    const auto stopped =
        send_manscdp(*device, manscdp_ptz(next_sn(), channel_id, "A50F0000000000B4"), now() + std::chrono::milliseconds(1500), nullptr, yield);
    release();
    if (start_error)
    {
        spdlog::warn("PTZ control failed device_id={} channel_id={} command={} error={}", device_id, channel_id, command, describe(*start_error));
    }
    if (!stopped)
    {
        spdlog::warn("PTZ STOP unconfirmed device_id={} channel_id={} error={}", device_id, channel_id, describe(stopped.error()));
        write_http_error(response, 502, "ptz_stop_unconfirmed");
        return;
    }
    if (start_error)
    {
        if (preset)
        {
            write_http_error(response, 502, "preset_control_unconfirmed");
            return;
        }
        if (start_error->code == failure::deadline_exceeded || start_error->code == failure::canceled)
        {
            write_http_error(response, 502, "ptz_start_unconfirmed");
            return;
        }
        write_http_error(response, 502, "ptz_start_failed");
        return;
    }
    write_ptz(200, command, command != "stop" ? "accepted" : "", "accepted", 0, false);
}

void signaling_service::write_playback_urls(json_writer& writer, const playback_urls& urls) const
{
    writer.begin_object()
        .field("stream_id", urls.stream_id)
        .field("token", urls.token)
        .field("expires_at", format_rfc3339(urls.expires_at))
        .field("rtmp_url", urls.rtmp_url)
        .field("rtsp_url", urls.rtsp_url)
        .field("flv_url", urls.flv_url)
        .field("hls_url", urls.hls_url)
        .field("whep_url", urls.whep_url)
        .end_object();
}

void signaling_service::http_channel_play(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto device_id = request.path_value("device_id");
    const auto channel_id = request.path_value("channel_id");
    if (!valid_digits(device_id, 20) || !valid_digits(channel_id, 20))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto view = start_live(device_id, channel_id, yield);
    if (!view)
    {
        switch (view.error().code)
        {
            case failure::device_not_found:
                write_http_error(response, 404, "device_not_found");
                return;
            case failure::live_stopping:
            case failure::live_changed:
                write_http_error(response, 409, "live_stopping");
                return;
            case failure::device_offline:
                write_http_error(response, 409, "device_offline");
                return;
            case failure::device_stopping:
                write_http_error(response, 409, "device_stopping");
                return;
            case failure::channel_not_found:
                write_http_error(response, 404, "channel_not_found");
                return;
            case failure::channel_offline:
                write_http_error(response, 409, "channel_offline");
                return;
            default:
                spdlog::error("live start failed device_id={} channel_id={} error={}", device_id, channel_id, describe(view.error()));
                write_http_error(response, 502, "live_start_failed");
                return;
        }
    }
    const auto urls = new_playback_urls(view->stream_id, {}, {});
    if (!urls)
    {
        write_http_error(response, 409, "live_stopping");
        return;
    }
    json_writer writer;
    write_playback_urls(writer, *urls);
    no_store(response);
    write_json(response, 201, writer);
}

void signaling_service::http_history_create(const http_request& request, http_response& response, gb_session session, const yield_context& yield)
{
    const auto device_id = request.path_value("device_id");
    const auto channel_id = request.path_value("channel_id");
    const auto body = decode_json(request, {"start_time", "end_time", "speed"});
    std::int64_t start_time = 0;
    std::int64_t end_time = 0;
    std::int64_t speed = 0;
    bool valid = valid_digits(device_id, 20) && valid_digits(channel_id, 20) && body && integer_field(*body, "start_time", start_time) &&
                 integer_field(*body, "end_time", end_time) && start_time > 0 && end_time > start_time;
    if (valid && session == gb_session::playback)
    {
        valid = !body->has("speed");
        speed = 1;
    }
    else if (valid)
    {
        valid = body->has("speed") && integer_field(*body, "speed", speed) && valid_download_speed(speed);
    }
    if (!valid)
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto duration = end_time - start_time;
    const auto media_seconds = duration / speed + (duration % speed != 0 ? 1 : 0);
    const auto ttl_seconds = std::chrono::duration_cast<std::chrono::seconds>(cfg_.token_ttl).count();
    if (media_seconds >
        (std::numeric_limits<std::int64_t>::max() - cfg_.token_ttl.count() - std::chrono::nanoseconds(std::chrono::minutes(1)).count()) / 1000000000)
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (media_seconds + ttl_seconds + 60 > std::chrono::duration_cast<std::chrono::seconds>(steady_clock::duration::max()).count() / 2)
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto ticket = start_playback(device_id, channel_id, start_time, end_time, session, static_cast<int>(speed), yield);
    if (!ticket)
    {
        switch (ticket.error().code)
        {
            case failure::device_not_found:
                write_http_error(response, 404, "device_not_found");
                return;
            case failure::channel_not_found:
                write_http_error(response, 404, "channel_not_found");
                return;
            case failure::device_offline:
                write_http_error(response, 409, "device_offline");
                return;
            case failure::device_stopping:
                write_http_error(response, 409, "device_stopping");
                return;
            default:
                spdlog::error("playback prepare failed error={}", describe(ticket.error()));
                write_http_error(response, 502, "playback_start_failed");
                return;
        }
    }
    json_writer writer;
    writer.begin_object()
        .field("playback_id", ticket->playback_id)
        .field("ps_url", ticket->ps_url)
        .field("expires_at", format_rfc3339(ticket->expires_at))
        .field("deadline", format_rfc3339(ticket->deadline))
        .end_object();
    no_store(response);
    write_json(response, 201, writer);
    response.on_write_failure = [this, id = ticket->playback_id](const yield_context& failure_yield)
    {
        if (const auto stale = find_session(id, true))
        {
            stop_session(stale, media_.deadline(), failure_yield);
        }
    };
}

void signaling_service::http_playback_delete(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto id = request.path_value("playback_id");
    if (!valid_uuid_v4(id))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto session = find_session(id, true);
    if (!session)
    {
        write_http_error(response, 404, "playback_not_found");
        return;
    }
    if (const auto failed = stop_session(session, forever, yield))
    {
        spdlog::error("playback stop failed playback_id={} error={}", id, describe(*failed));
        write_http_error(response, 502, "playback_stop_failed");
        return;
    }
    write_status(response, 204);
}

void signaling_service::http_playback_control(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto id = request.path_value("playback_id");
    const auto action = request.path_value("action");
    if (!valid_uuid_v4(id) || (action != "pause" && action != "resume" && action != "seek" && action != "scale"))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    double value = 0;
    if (action == "seek" || action == "scale")
    {
        const std::string field = action == "scale" ? "scale" : "position";
        const auto body = decode_json(request, {"position", "scale"});
        if (!body || body->keys().size() != 1 || body->number(field, value) != json_field_state::present || value < 0 ||
            (action == "scale" && value != 0.25 && value != 0.5 && value != 1 && value != 2 && value != 4))
        {
            write_http_error(response, 400, "invalid_request");
            return;
        }
        if (value == 0)
        {
            value = 0;
        }
    }
    const auto controlled = control_playback(id, action, value, yield);
    if (controlled)
    {
        write_status(response, 204);
        return;
    }
    switch (controlled.error().code)
    {
        case failure::playback_control_invalid:
            write_http_error(response, 400, "invalid_request");
            return;
        case failure::live_not_found:
            write_http_error(response, 404, "playback_not_found");
            return;
        case failure::playback_not_streaming:
            write_http_error(response, 409, "playback_not_streaming");
            return;
        case failure::playback_control_busy:
            write_http_error(response, 409, "playback_control_busy");
            return;
        case failure::playback_rejected:
            spdlog::warn("playback control rejected playback_id={} action={} error={}", id, action, describe(controlled.error()));
            write_http_error(response, 502, "device_rejected");
            return;
        default:
            spdlog::warn("playback control result unknown playback_id={} action={} error={}", id, action, describe(controlled.error()));
            write_http_error(response, controlled.error().code == failure::deadline_exceeded ? 504 : 502, "playback_control_failed");
    }
}

void signaling_service::http_live_delete(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto live_id = request.path_value("live_id");
    const auto session = find_session(live_id, false);
    if (!session)
    {
        write_http_error(response, 404, "live_not_found");
        return;
    }
    if (const auto failed = stop_session(session, forever, yield))
    {
        spdlog::error("live stop failed live_id={} error={}", live_id, describe(*failed));
        write_http_error(response, 502, "live_stop_failed");
        return;
    }
    write_status(response, 204);
}

void signaling_service::http_alarm_list(const http_request& request, http_response& response, const yield_context&)
{
    const auto page = alarms_.since(request.path_value("cursor"));
    if (!page)
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    json_writer writer;
    writer.begin_object().key("alarms").begin_array();
    for (const auto& record : page->alarms)
    {
        writer.begin_object()
            .field("seq", record.seq)
            .field("device_id", record.device_id)
            .field("source_id", record.source_id)
            .field("priority", record.priority)
            .field("method", record.method)
            .field("type", record.type)
            .field("alarm_time", record.alarm_time)
            .field("description", record.description)
            .field("longitude", record.longitude)
            .field("latitude", record.latitude)
            .field("received_at", format_rfc3339(record.received_at))
            .end_object();
    }
    writer.end_array()
        .field("latest", page->latest)
        .field("next_cursor", page->next_cursor)
        .field("reset", page->reset)
        .field("gap", page->gap)
        .end_object();
    write_json(response, 200, writer);
}

void signaling_service::http_talk_create(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto device_id = request.path_value("device_id");
    if (!valid_digits(device_id, 20) || !decode_json(request, {}))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto started = start_broadcast(device_id, yield);
    if (!started)
    {
        switch (started.error().code)
        {
            case failure::device_not_found:
                write_http_error(response, 404, "device_not_found");
                return;
            case failure::device_offline:
                write_http_error(response, 409, "device_offline");
                return;
            case failure::device_stopping:
                write_http_error(response, 409, "device_stopping");
                return;
            case failure::broadcast_busy:
                write_http_error(response, 409, "talk_busy");
                return;
            default:
                spdlog::warn("talk startup failed device_id={} error={}", device_id, describe(started.error()));
                write_http_error(response, 502, "talk_start_failed");
                return;
        }
    }
    const auto& [media_id, upload_token] = *started;
    auto origin = media_.server().public_http_origin();
    if (origin.starts_with("http"))
    {
        origin = origin.substr(4);
    }
    json_writer writer;
    writer.begin_object()
        .field("talk_id", media_id)
        .field("upload_url", "ws" + origin + "/publish/gb28181/audio/" + media_id + "/" + upload_token)
        .end_object();
    no_store(response);
    write_json(response, 201, writer);
    response.on_write_failure = [this, device_id, media_id](const yield_context& failure_yield)
    { static_cast<void>(stop_broadcast(device_id, media_id, failure_yield)); };
}

void signaling_service::http_talk_get(const http_request& request, http_response& response, const yield_context&)
{
    const auto device_id = request.path_value("device_id");
    if (!valid_digits(device_id, 20))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto found = broadcasts_.find(device_id);
    if (found == broadcasts_.end() || found->second->op->done())
    {
        write_http_error(response, 404, "talk_not_found");
        return;
    }
    json_writer writer;
    writer.begin_object().field("device_id", device_id).field("talk_id", found->second->media_id).end_object();
    no_store(response);
    write_json(response, 200, writer);
}

void signaling_service::http_talk_delete(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto device_id = request.path_value("device_id");
    const auto body = decode_json(request, {"talk_id"});
    std::string talk_id;
    if (!valid_digits(device_id, 20) || !body || !string_field(*body, "talk_id", talk_id) || !valid_stream_token(talk_id))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto stopped = stop_broadcast(device_id, talk_id, yield);
    if (!stopped && stopped.error().code == failure::broadcast_not_found)
    {
        write_http_error(response, 404, "talk_not_found");
        return;
    }
    if (!stopped)
    {
        spdlog::warn("talk cleanup failed device_id={} talk_id={} error={}", device_id, talk_id, describe(stopped.error()));
        write_http_error(response, 502, "talk_stop_failed");
        return;
    }
    write_status(response, 204);
}

void signaling_service::http_play(const http_request& request, http_response& response, const yield_context&)
{
    const auto body = decode_json(request, {"source"});
    json_object source;
    std::string live_id;
    std::string source_id;
    std::string push_device_id;
    bool valid = static_cast<bool>(body);
    if (valid)
    {
        const auto state = body->object("source", source);
        valid = state != json_field_state::invalid;
        if (valid && state == json_field_state::present)
        {
            valid = source.only({"live_id", "source_id", "push_device_id"}) && string_field(source, "live_id", live_id) &&
                    string_field(source, "source_id", source_id) && string_field(source, "push_device_id", push_device_id);
        }
    }
    int count = 0;
    for (const auto* id : {&live_id, &source_id, &push_device_id})
    {
        if (!id->empty())
        {
            valid = valid && valid_uuid_v4(*id);
            ++count;
        }
    }
    if (!valid || count != 1)
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto urls = new_playback_urls(live_id, source_id, push_device_id);
    if (!urls)
    {
        if (urls.error().code == failure::media_not_ready)
        {
            write_http_error(response, 409, "media_not_ready");
        }
        else if (urls.error().code == failure::source_not_running)
        {
            write_http_error(response, 409, "not_running");
        }
        else
        {
            write_http_error(response, 500, "operation_failed");
        }
        return;
    }
    json_writer writer;
    write_playback_urls(writer, *urls);
    no_store(response);
    write_json(response, 201, writer);
}

void signaling_service::http_verify(const http_request& request, http_response& response, const yield_context&)
{
    const auto& secret = media_.server().control_token;
    if (!secret.empty() ? request.authorization != "Bearer " + secret : !is_loopback(request.remote))
    {
        write_http_error(response, 403, "forbidden");
        return;
    }
    const auto body = decode_json(request, {"token", "operation", "stream_id"});
    std::string token;
    std::string operation_name;
    std::string stream_id;
    if (!body || !string_field(*body, "token", token) || !string_field(*body, "operation", operation_name) ||
        !string_field(*body, "stream_id", stream_id) || !valid_stream_token(token) || stream_id.empty() ||
        (operation_name != "play" && operation_name != "publish"))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (const auto reason = consume_stream_token(token, operation_name, stream_id); !reason.empty())
    {
        spdlog::info("stream authorization rejected reason={} token={} operation={} stream_id={}", reason, token, operation_name, stream_id);
        write_http_error(response, 403, "forbidden");
        return;
    }
    spdlog::info("stream authorization consumed token={} operation={} stream_id={}", token, operation_name, stream_id);
    write_status(response, 200);
}

void signaling_service::write_source_error(http_response& response, std::string_view operation_name, std::string_view source_id, const error& value)
{
    switch (value.code)
    {
        case failure::invalid_source:
            write_http_error(response, 400, "invalid_request");
            return;
        case failure::source_not_found:
            write_http_error(response, 404, "not_found");
            return;
        case failure::source_conflict:
            write_http_error(response, 409, "conflict");
            return;
        default:
            spdlog::error("source operation failed operation={} source_id={} error={}", operation_name, source_id, describe(value));
            write_http_error(response, 500, "operation_failed");
    }
}

void signaling_service::write_source_session_error(
    http_response& response, std::string_view operation_name, std::string_view source_id, std::string_view stream_name, const error& value)
{
    if (value.code == failure::rtsp_pull_exists)
    {
        write_http_error(response, 409, "conflict");
        return;
    }
    if (value.code == failure::media_rejected)
    {
        if (value.status == 400 && value.detail == "invalid_request")
        {
            write_http_error(response, 400, "invalid_request");
            return;
        }
        if (value.status == 409 && value.detail == "conflict")
        {
            write_http_error(response, 409, "conflict");
            return;
        }
    }
    if (value.code == failure::source_not_found || value.code == failure::invalid_source || value.code == failure::source_conflict)
    {
        write_source_error(response, operation_name, source_id, value);
        return;
    }
    spdlog::error(
        "source session operation failed operation={} source_id={} stream_name={} error={}", operation_name, source_id, stream_name, describe(value));
    write_http_error(response, 502, "source_" + std::string(operation_name) + "_failed");
}

void signaling_service::write_source(json_writer& writer, const rtsp_source& source) const
{
    writer.begin_object()
        .field("source_id", source.source_id)
        .field("stream_name", source.stream_name)
        .field("url", source.url)
        .field("username", source.username)
        .field("password_set", !source.password.empty())
        .field("desired_state", source.desired_state);
    if (const auto pull = rtsp_pulls_.find(source.source_id); pull != rtsp_pulls_.end())
    {
        const auto* state = pull->second.starting ? "starting" : "created";
        writer.key("session")
            .begin_object()
            .field("stream_id", pull->second.stream_id)
            .field("state", state)
            .field("media_ready", !pull->second.starting && media_ready(pull->second.stream_id))
            .end_object();
    }
    writer.end_object();
}

void signaling_service::http_source_list(const http_request&, http_response& response, const yield_context&)
{
    const auto sources = store_->list_sources();
    if (!sources)
    {
        spdlog::error("list sources failed error={}", describe(sources.error()));
        write_http_error(response, 500, "operation_failed");
        return;
    }
    json_writer writer;
    writer.begin_object().key("sources").begin_array();
    for (const auto& source : *sources)
    {
        write_source(writer, source);
    }
    writer.end_array().end_object();
    write_json(response, 200, writer);
}

void signaling_service::http_source_create(const http_request& request, http_response& response, const yield_context& yield)
{
    if (source_control_closed_)
    {
        write_http_error(response, 503, "server_shutdown");
        return;
    }
    source_control_guard control(source_controls_, source_controls_done_);
    const auto body = decode_json(request, {"stream_name", "url", "username", "password"});
    rtsp_source source;
    bool valid = body && string_field(*body, "stream_name", source.stream_name) && string_field(*body, "url", source.url) &&
                 !source.stream_name.empty() && valid_pull_source_url(source.url);
    std::optional<std::string> username;
    std::optional<std::string> password;
    if (valid)
    {
        username = optional_string(*body, "username", valid);
        password = optional_string(*body, "password", valid);
    }
    if (!valid)
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    source.source_id = new_uuid_v4();
    source.desired_state = std::string(source_running);
    source.username = username.value_or("");
    source.password = password.value_or("");
    if (const auto created = store_->create_source(source); !created)
    {
        write_source_error(response, "create", source.source_id, created.error());
        return;
    }
    if (const auto started = start_source(source.source_id, yield); !started)
    {
        spdlog::warn(
            "source start after create failed source_id={} stream_name={} error={}", source.source_id, source.stream_name, describe(started.error()));
    }
    json_writer writer;
    write_source(writer, source);
    write_json(response, 201, writer);
}

void signaling_service::http_source_patch(const http_request& request, http_response& response, const yield_context& yield)
{
    if (source_control_closed_)
    {
        write_http_error(response, 503, "server_shutdown");
        return;
    }
    source_control_guard control(source_controls_, source_controls_done_);
    const auto source_id = request.path_value("source_id");
    const auto body = decode_json(request, {"stream_name", "url", "username", "password"});
    bool valid = valid_uuid_v4(source_id) && body && (body->has("stream_name") || body->has("url") || body->has("username") || body->has("password"));
    rtsp_source_patch patch;
    if (valid)
    {
        patch.stream_name = optional_string(*body, "stream_name", valid);
        patch.url = optional_string(*body, "url", valid);
        patch.username = optional_string(*body, "username", valid);
        patch.password = optional_string(*body, "password", valid);
    }
    if (!valid || (patch.stream_name && patch.stream_name->empty()) || (patch.url && !valid_pull_source_url(*patch.url)))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto updated = store_->patch_source(source_id, patch);
    if (!updated)
    {
        write_source_error(response, "patch", source_id, updated.error());
        return;
    }
    const auto& [source, connection_changed] = *updated;
    if (source.desired_state == source_running && connection_changed)
    {
        if (const auto stopped = stop_source(source_id, source_running, yield); !stopped)
        {
            write_source_session_error(response, "patch", source_id, source.stream_name, stopped.error());
            return;
        }
        if (const auto started = start_source(source_id, yield); !started)
        {
            spdlog::warn(
                "source restart after patch failed source_id={} stream_name={} error={}", source_id, source.stream_name, describe(started.error()));
        }
    }
    json_writer writer;
    write_source(writer, source);
    write_json(response, 200, writer);
}

void signaling_service::http_source_delete(const http_request& request, http_response& response, const yield_context& yield)
{
    if (source_control_closed_)
    {
        write_http_error(response, 503, "server_shutdown");
        return;
    }
    source_control_guard control(source_controls_, source_controls_done_);
    const auto source_id = request.path_value("source_id");
    if (!valid_uuid_v4(source_id))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (const auto stopped = stop_source(source_id, source_stopped, yield); !stopped)
    {
        write_source_session_error(response, "delete", source_id, {}, stopped.error());
        return;
    }
    source_operation_.lock(yield);
    const auto deleted = store_->delete_stopped_source(source_id);
    source_operation_.unlock();
    if (!deleted)
    {
        write_source_error(response, "delete", source_id, deleted.error());
        return;
    }
    write_status(response, 204);
}

void signaling_service::http_source_start(const http_request& request, http_response& response, const yield_context& yield)
{
    if (source_control_closed_)
    {
        write_http_error(response, 503, "server_shutdown");
        return;
    }
    source_control_guard control(source_controls_, source_controls_done_);
    const auto source_id = request.path_value("source_id");
    if (!valid_uuid_v4(source_id))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto stream_id = start_source(source_id, yield);
    if (!stream_id)
    {
        write_source_session_error(response, "start", source_id, {}, stream_id.error());
        return;
    }
    json_writer writer;
    writer.begin_object().field("stream_id", *stream_id).end_object();
    write_json(response, 201, writer);
}

void signaling_service::http_source_stop(const http_request& request, http_response& response, const yield_context& yield)
{
    if (source_control_closed_)
    {
        write_http_error(response, 503, "server_shutdown");
        return;
    }
    source_control_guard control(source_controls_, source_controls_done_);
    const auto source_id = request.path_value("source_id");
    if (!valid_uuid_v4(source_id))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (const auto stopped = stop_source(source_id, source_stopped, yield); !stopped)
    {
        write_source_session_error(response, "stop", source_id, {}, stopped.error());
        return;
    }
    write_status(response, 204);
}

void signaling_service::write_push_urls(json_writer& writer, const std::string& credential) const
{
    if (credential.empty())
    {
        return;
    }
    const auto& server = media_.server();
    writer.field("token", credential)
        .field("rtmp_url", "rtmp://" + server.host_port(server.rtmp_port) + "/live/" + credential)
        .field("rtsp_url", "rtsp://" + server.host_port(server.rtsp_port) + "/" + credential)
        .field("whip_url", server.public_http_origin() + "/publish/whip/" + credential);
}

void signaling_service::write_push_device(json_writer& writer, const push_device& device, system_clock::time_point current) const
{
    std::string state = "pending";
    bool ready = false;
    if (const auto run = push_runs_.find(device.device_id); run != push_runs_.end() && run->second.stream_id == device.credential)
    {
        state = "publishing";
        ready = media_ready(run->second.stream_id);
    }
    else if (device.used_at != 0)
    {
        state = "used";
    }
    else if (current >= from_unix_milli(device.expires_at))
    {
        state = "expired";
    }
    writer.begin_object().field("device_id", device.device_id).field("name", device.name).field("protocol", device.protocol).field("state", state);
    if (device.expires_at != 0)
    {
        writer.field("expires_at", format_rfc3339(from_unix_milli(device.expires_at)));
    }
    if (device.used_at != 0)
    {
        writer.field("used_at", format_rfc3339(from_unix_milli(device.used_at)));
    }
    writer.field("media_ready", ready);
    write_push_urls(writer, device.credential);
    writer.end_object();
}

void signaling_service::respond_push_device(http_response& response, const std::string& device_id, int status)
{
    const auto device = store_->get_push_device(device_id);
    if (!device)
    {
        write_device_error(response, device.error());
        return;
    }
    json_writer writer;
    write_push_device(writer, *device, system_clock::now());
    no_store(response);
    write_json(response, status, writer);
}

void signaling_service::http_push_list(const http_request&, http_response& response, const yield_context&)
{
    const auto devices = store_->list_push_devices();
    if (!devices)
    {
        write_device_error(response, devices.error());
        return;
    }
    const auto current = system_clock::now();
    json_writer writer;
    writer.begin_object().key("devices").begin_array();
    for (const auto& device : *devices)
    {
        write_push_device(writer, device, current);
    }
    writer.end_array().end_object();
    no_store(response);
    write_json(response, 200, writer);
}

void signaling_service::http_push_prepare(const http_request&, http_response& response, const yield_context&)
{
    const auto value = new_stream_token();
    expire_tokens(now());
    prepared_[value] = now() + push_credential_ttl;
    json_writer writer;
    writer.begin_object();
    write_push_urls(writer, value);
    writer.end_object();
    no_store(response);
    write_json(response, 201, writer);
}

void signaling_service::http_push_create(const http_request& request, http_response& response, const yield_context&)
{
    const auto body = decode_json(request, {"name", "protocol", "token"});
    push_device device;
    if (!body || !string_field(*body, "name", device.name) || !string_field(*body, "protocol", device.protocol) ||
        !string_field(*body, "token", device.credential))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    device.device_id = new_uuid_v4();
    expire_tokens(now());
    if (!prepared_.contains(device.credential))
    {
        write_http_error(response, 400, "invalid_credential");
        return;
    }
    const auto current = system_clock::now();
    device.expires_at = unix_milli(current + push_credential_ttl);
    const auto created = store_->create_push_device(device);
    if (created)
    {
        prepared_.erase(device.credential);
    }
    json_writer writer;
    write_push_device(writer, device, current);
    if (!created)
    {
        write_device_error(response, created.error());
        return;
    }
    spdlog::info("push device created device_id={} protocol={} expires_at={}",
                 device.device_id,
                 device.protocol,
                 format_rfc3339(from_unix_milli(device.expires_at)));
    no_store(response);
    write_json(response, 201, writer);
}

void signaling_service::http_push_get(const http_request& request, http_response& response, const yield_context&)
{
    const auto device_id = request.path_value("id");
    if (!valid_uuid_v4(device_id))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    respond_push_device(response, device_id, 200);
}

void signaling_service::http_push_patch(const http_request& request, http_response& response, const yield_context&)
{
    const auto device_id = request.path_value("id");
    const auto body = decode_json(request, {"name", "protocol"});
    std::string name;
    std::string protocol;
    std::optional<std::string> protocol_value;
    bool valid = valid_uuid_v4(device_id) && body && string_field(*body, "name", name);
    if (valid)
    {
        const auto state = body->string("protocol", protocol);
        valid = state != json_field_state::invalid;
        if (state == json_field_state::present)
        {
            protocol_value = protocol;
        }
    }
    if (!valid)
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (const auto patched = store_->patch_push_device(device_id, name, protocol_value); !patched)
    {
        write_device_error(response, patched.error());
        return;
    }
    respond_push_device(response, device_id, 200);
}

void signaling_service::http_push_publish(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto device_id = request.path_value("id");
    if (!valid_uuid_v4(device_id))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    const auto value = new_stream_token();
    source_operation_.lock(yield);
    if (push_runs_.contains(device_id))
    {
        source_operation_.unlock();
        write_http_error(response, 409, "publishing");
        return;
    }
    const auto expires_at = unix_milli(system_clock::now() + push_credential_ttl);
    const auto renewed = store_->renew_push_credential(device_id, value, expires_at);
    source_operation_.unlock();
    if (!renewed)
    {
        write_device_error(response, renewed.error());
        return;
    }
    spdlog::info("push credential renewed device_id={} expires_at={}", device_id, format_rfc3339(from_unix_milli(expires_at)));
    respond_push_device(response, device_id, 201);
}

void signaling_service::http_push_stop(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto device_id = request.path_value("id");
    if (!valid_uuid_v4(device_id))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (const auto stopped = stop_push_device(device_id, false, yield); !stopped)
    {
        if (stopped.error().code == failure::device_not_found)
        {
            write_device_error(response, stopped.error());
        }
        else
        {
            write_http_error(response, 502, "push_stop_failed");
        }
        return;
    }
    write_status(response, 204);
}

void signaling_service::http_push_delete(const http_request& request, http_response& response, const yield_context& yield)
{
    const auto device_id = request.path_value("id");
    if (!valid_uuid_v4(device_id))
    {
        write_http_error(response, 400, "invalid_request");
        return;
    }
    if (const auto stopped = stop_push_device(device_id, true, yield); !stopped)
    {
        if (stopped.error().code == failure::device_not_found)
        {
            write_device_error(response, stopped.error());
        }
        else
        {
            write_http_error(response, 502, "push_delete_failed");
        }
        return;
    }
    write_status(response, 204);
}

void signaling_service::http_web(const http_request& request, http_response& response, const yield_context&)
{
    auto name = request.path_value("asset");
    if (request.path == "/")
    {
        name = "index.html";
    }
    else if (name == "index.html")
    {
        response.status = 301;
        response.set_header("Location", "./");
        return;
    }
    const auto asset = find_web_asset(name);
    if (!asset)
    {
        response.status = 404;
        response.set_header("Content-Type", "text/plain; charset=utf-8");
        response.set_header("X-Content-Type-Options", "nosniff");
        response.body = "404 page not found\n";
        return;
    }
    response.status = 200;
    response.set_header("Accept-Ranges", "bytes");
    response.set_header("Content-Type", asset->content_type);
    response.body = std::string(asset->data);
}

}    // namespace media_server::signaling
