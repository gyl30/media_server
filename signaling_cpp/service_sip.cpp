#include <spdlog/spdlog.h>

#include "signaling_cpp/service.h"

namespace media_server::signaling
{
namespace
{

constexpr std::size_t manscdp_body_limit = 64 * 1024;

std::string from_user(const sip_request& request)
{
    const auto from = request.from();
    return from ? from->user : std::string();
}

}    // namespace

std::int64_t signaling_service::next_sn() { return static_cast<std::int64_t>(++message_sn_); }

bool signaling_service::stopping_device(std::string_view device_id) const { return stopping_devices_.contains(device_id); }

std::string signaling_service::sip_from() const { return "<sip:" + cfg_.sip_id + "@" + cfg_.sip_domain + ">;tag=" + random_hex(8); }

std::string signaling_service::sip_contact(std::string_view user) const
{
    return "<sip:" + std::string(user) + "@" + sip_.advertise_host() + ":" + std::to_string(sip_.advertise_port()) + ">";
}

result<void> signaling_service::send_manscdp(
    const registered_device& device, const std::string& body, steady_clock::time_point deadline, async_event* cancel, const yield_context& yield)
{
    sip_outgoing request;
    request.method = "MESSAGE";
    request.from = sip_from();
    request.to = "<" + device.contact.text() + ">";
    request.headers = {{"Contact", sip_contact(cfg_.sip_id)}, {"Content-Type", "Application/MANSCDP+xml"}};
    request.body = body;
    request.destination = device.remote_endpoint;
    const auto response = sip_.request(request, deadline, cancel, yield);
    if (!response)
    {
        return fail(response.error());
    }
    if (response->code < 200 || response->code >= 300)
    {
        return fail(failure::sip_rejected, "MANSCDP rejected with SIP " + std::to_string(response->code));
    }
    return {};
}

void signaling_service::on_register(sip_request& request)
{
    const auto from = request.from();
    const auto to = request.to();
    const auto contacts = request.contacts();
    const auto target = request.request_uri();
    if (!from || !to || !valid_digits(from->user, 20) || to->user != from->user || contacts.size() != 1 || !target ||
        (!target->user.empty() && target->user != cfg_.sip_id))
    {
        request.reply(400);
        return;
    }
    const auto& contact = contacts.front();
    std::uint32_t expires = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(cfg_.register_expires).count());
    std::optional<std::string> expires_text = contact.expires;
    if (!expires_text)
    {
        if (const auto header = request.header("Expires"))
        {
            expires_text = std::string(*header);
        }
    }
    if (expires_text)
    {
        const auto parsed = parse_unsigned(*expires_text, 0xFFFFFFFFULL);
        if (!parsed)
        {
            request.reply(400);
            return;
        }
        expires = static_cast<std::uint32_t>(*parsed);
    }
    if (contact.wildcard)
    {
        if (expires != 0)
        {
            request.reply(400);
            return;
        }
    }
    else if (!contact.uri || contact.uri->scheme != "sip" || contact.uri->user != from->user || contact.uri->hostport.empty())
    {
        request.reply(400);
        return;
    }
    const auto& device_id = from->user;
    const auto stored = store_->get_device(device_id);
    if (!stored && stored.error().code != failure::device_not_found)
    {
        spdlog::error("REGISTER allowlist lookup failed error={}", describe(stored.error()));
        request.reply(500);
        return;
    }
    if (!stored || stopping_device(device_id))
    {
        request.reply(403);
        return;
    }
    const auto authorization = request.header("Authorization");
    const auto now_time = now();
    if (!authorization || !auth_.verify(device_id, request.method(), target->address(), *authorization, now_time))
    {
        request.add_header("WWW-Authenticate", auth_.challenge(device_id, now_time));
        request.reply(401);
        return;
    }
    if (expires == 0)
    {
        if (devices_.remove(device_id))
        {
            auto stopped = begin_device_stop(device_id);
            channels_.remove_device(device_id);
            spawn([this, device_id, stopped](const yield_context& yield) { finish_device_offline(device_id, stopped, yield); });
        }
    }
    else
    {
        registered_device device{
            device_id,
            *contact.uri,
            request.source(),
            now_time + std::chrono::seconds(expires),
            now_time,
            system_clock::now(),
            true,
        };
        if (devices_.add(device))
        {
            enqueue_catalog(device);
        }
    }
    request.add_header("Date", format_http_date(system_clock::now()));
    if (expires != 0)
    {
        request.add_header("Contact", "<" + contact.uri->text() + ">;expires=" + std::to_string(expires));
    }
    request.reply(200);
}

void signaling_service::on_message(sip_request& request)
{
    const auto target = request.request_uri();
    if (!target || target->user != cfg_.sip_id)
    {
        request.reply(400);
        return;
    }
    const auto content_type = request.header("Content-Type");
    const auto type = content_type ? media_type(*content_type) : std::nullopt;
    if (!type || *type != "application/manscdp+xml" || request.body().size() > manscdp_body_limit)
    {
        request.reply(415);
        return;
    }
    const auto document = decode_manscdp(request.body());
    if (!document)
    {
        request.reply(400);
        return;
    }
    const auto root = document->root();
    const auto root_name = document->root_name();
    const auto command = xml_string(root, "CmdType");
    const auto sn = xml_integer(root, "SN");
    const auto device_id = xml_string(root, "DeviceID");
    const auto sn_value = sn.value.value_or(0);
    if (!sn.valid || sn_value < 0 || (sn_value == 0 && command != "Keepalive") || !valid_digits(device_id, 20))
    {
        request.reply(400);
        return;
    }
    if (command == "Catalog" && root_name == "Response")
    {
        handle_catalog(request, *document);
        return;
    }
    if (command == "Broadcast" && root_name == "Response")
    {
        handle_broadcast_response(request, *document);
        return;
    }
    if (root_name == "Response" && (command == "DeviceInfo" || command == "DeviceStatus" || command == "PresetQuery" || command == "RecordInfo"))
    {
        handle_device_query_response(request, *document);
        return;
    }
    if (root_name == "Notify" && command == "Alarm")
    {
        handle_alarm(request, *document);
        return;
    }
    if (root_name == "Notify" && command == "MediaStatus" && xml_string(root, "NotifyType") == "121")
    {
        handle_playback_end(request, device_id);
        return;
    }
    if (command != "Keepalive" || root_name != "Notify" || xml_string(root, "Status") != "OK")
    {
        request.reply(400);
        return;
    }
    if (from_user(request) != device_id)
    {
        request.reply(400);
        return;
    }
    const bool accepted = !stopping_device(device_id) && devices_.keepalive(device_id, request.source(), now(), system_clock::now());
    request.reply(accepted ? 200 : 403);
}

void signaling_service::handle_catalog(sip_request& request, const manscdp_document& document)
{
    const auto root = document.root();
    catalog_response response;
    response.device_id = xml_string(root, "DeviceID");
    const auto sn = xml_integer(root, "SN");
    const auto sum = xml_integer(root, "SumNum");
    const auto list = xml_last_child(root, "DeviceList");
    const auto num = list ? xml_attribute_integer(list, "Num") : xml_int{};
    if (!sn.valid || !sum.valid || !num.valid || xml_string(root, "CmdType") != "Catalog" || sn.value.value_or(0) <= 0 ||
        !valid_digits(response.device_id, 20))
    {
        request.reply(400);
        return;
    }
    response.sn = *sn.value;
    response.sum_num = sum.value.value_or(0);
    response.list_num = num.value.value_or(0);
    if (list)
    {
        for (auto item = list.child("Item"); item; item = item.next_sibling("Item"))
        {
            response.items.push_back(
                catalog_item{xml_string(item, "DeviceID"), xml_string(item, "Name"), xml_string(item, "ParentID"), xml_string(item, "Status")});
        }
    }
    if (from_user(request) != response.device_id)
    {
        request.reply(400);
        return;
    }
    if (stopping_device(response.device_id) || !devices_.registered_source(response.device_id, request.source(), now()))
    {
        request.reply(403);
        return;
    }
    request.reply(channels_.apply(response, now()) ? 200 : 400);
}

void signaling_service::enqueue_catalog(const registered_device& device)
{
    if (catalog_queue_.size() >= 256)
    {
        spdlog::warn("Catalog queue full device_id={}", device.id);
        return;
    }
    catalog_queue_.push_back(device);
    catalog_event_.set();
}

void signaling_service::run_catalog_queries(const yield_context& yield)
{
    while (!sip_run_->done())
    {
        if (catalog_queue_.empty())
        {
            catalog_event_ = async_event();
            wait_any({&catalog_event_, sip_run_->event()}, steady_clock::time_point::max(), yield);
            continue;
        }
        const auto queued = catalog_queue_.front();
        catalog_queue_.pop_front();
        const auto device = devices_.get_online(queued.id, now());
        if (!device || stopping_device(queued.id))
        {
            continue;
        }
        const auto sn = next_sn();
        channels_.begin_query(device->id, sn, now());
        const auto sent = send_manscdp(*device, manscdp_query("Catalog", sn, device->id), now() + std::chrono::seconds(5), sip_run_->event(), yield);
        if (!sent)
        {
            channels_.cancel_query(device->id, sn);
            spdlog::warn("Catalog query failed device_id={} error={}", device->id, describe(sent.error()));
        }
    }
}

void signaling_service::run_device_expiry(const yield_context& yield)
{
    while (!sip_run_->done())
    {
        wait_any({sip_run_->event()}, now() + std::chrono::seconds(1), yield);
        if (sip_run_->done())
        {
            return;
        }
        const auto current = now();
        auth_.expire(current);
        channels_.expire(current);
        std::vector<std::pair<std::string, device_stop_snapshot>> offline;
        for (const auto& device_id : devices_.expire(current, cfg_.heartbeat_timeout))
        {
            channels_.remove_device(device_id);
            if (stopping_device(device_id))
            {
                continue;
            }
            offline.emplace_back(device_id, begin_device_stop(device_id));
        }
        for (auto& [device_id, stopped] : offline)
        {
            spawn([this, device_id, stopped](const yield_context& stop_yield) { finish_device_offline(device_id, stopped, stop_yield); });
        }
    }
}

void signaling_service::handle_device_query_response(sip_request& request, const manscdp_document& document)
{
    const auto root = document.root();
    const auto command = xml_string(root, "CmdType");
    const auto sn = xml_integer(root, "SN");
    const auto device_id = xml_string(root, "DeviceID");
    const auto result_text = xml_string(root, "Result");
    const auto name = xml_text(root, "Name");
    const auto sum = xml_integer(root, "SumNum");
    const auto channel = xml_integer(root, "Channel");
    const auto record_list = xml_last_child(root, "RecordList");
    const auto preset_list = xml_last_child(root, "PresetList");
    const auto record_num = record_list ? xml_attribute_integer(record_list, "Num") : xml_int{};
    const auto preset_num = preset_list ? xml_attribute_integer(preset_list, "Num") : xml_int{};
    if (!sn.valid || !sum.valid || !channel.valid || !record_num.valid || !preset_num.valid)
    {
        request.reply(400);
        return;
    }
    std::vector<device_record> records;
    std::vector<std::pair<std::string, std::string>> presets;
    if (record_list)
    {
        for (auto item = record_list.child("Item"); item; item = item.next_sibling("Item"))
        {
            const auto record_name = xml_text(item, "Name");
            if (command == "RecordInfo" && (xml_string(item, "DeviceID") != device_id || !record_name))
            {
                request.reply(400);
                return;
            }
            device_record record{
                xml_string(item, "DeviceID"),
                record_name.value_or(""),
                xml_string(item, "FilePath"),
                xml_string(item, "Address"),
                xml_string(item, "StartTime"),
                xml_string(item, "EndTime"),
                xml_string(item, "Secrecy"),
                xml_string(item, "Type"),
                xml_string(item, "RecorderID"),
                xml_string(item, "FileSize"),
            };
            if (record.secrecy.empty())
            {
                record.secrecy = "0";
            }
            records.push_back(std::move(record));
        }
    }
    if (preset_list)
    {
        for (auto item = preset_list.child("Item"); item; item = item.next_sibling("Item"))
        {
            presets.emplace_back(xml_string(item, "PresetID"), xml_string(item, "PresetName"));
        }
    }
    const auto items = static_cast<std::int64_t>(records.size());
    if (command == "RecordInfo")
    {
        if (!result_text.empty() || !name || !sum.value || *sum.value < 0 || (!record_list && *sum.value != 0) ||
            (record_list && (!record_num.value || *record_num.value < 0 || *record_num.value != items || items > *sum.value)))
        {
            request.reply(400);
            return;
        }
    }
    else if (command == "PresetQuery")
    {
        if (!preset_list || !preset_num.value || *preset_num.value != static_cast<std::int64_t>(presets.size()))
        {
            request.reply(400);
            return;
        }
        std::set<std::string> seen;
        for (const auto& [id, preset_name] : presets)
        {
            if (id.empty() || !seen.insert(id).second)
            {
                request.reply(400);
                return;
            }
        }
    }
    else if (result_text != "OK" && result_text != "ERROR")
    {
        request.reply(400);
        return;
    }
    const auto sender = from_user(request);
    if ((command != "PresetQuery" && command != "RecordInfo") && sender != device_id)
    {
        request.reply(400);
        return;
    }
    const auto online = xml_string(root, "Online");
    const auto status = xml_string(root, "Status");
    if (result_text == "OK" &&
        ((command == "DeviceInfo" && channel.value && *channel.value < 0) ||
         (command == "DeviceStatus" && ((online != "ONLINE" && online != "OFFLINE") || (status != "OK" && status != "ERROR")))))
    {
        request.reply(400);
        return;
    }
    if (stopping_device(sender) || !devices_.registered_source(sender, request.source(), now()))
    {
        request.reply(403);
        return;
    }
    const auto found = pending_queries_.find(sn.value.value_or(0));
    std::shared_ptr<pending_device_query> pending = found == pending_queries_.end() ? nullptr : found->second;
    if (pending && (command == "PresetQuery" || command == "RecordInfo") && pending->device_id != sender)
    {
        request.reply(403);
        return;
    }
    if (pending && pending->device_id == sender && pending->target_id == device_id && pending->command == command)
    {
        device_query_result output;
        json_writer writer;
        writer.begin_object().field("device_id", pending->device_id);
        const auto finish_head = [&](bool channel_id, bool with_result)
        {
            if (channel_id)
            {
                writer.field("channel_id", pending->target_id);
            }
            writer.field("command", command).field("sn", sn.value.value_or(0));
            if (with_result && !result_text.empty())
            {
                writer.field("result", result_text);
            }
        };
        if (command == "DeviceInfo")
        {
            finish_head(false, true);
            writer.key("info")
                .begin_object()
                .field("device_name", xml_string(root, "DeviceName"))
                .field("manufacturer", xml_string(root, "Manufacturer"))
                .field("model", xml_string(root, "Model"))
                .field("firmware", xml_string(root, "Firmware"));
            if (channel.value)
            {
                writer.field("channel", *channel.value);
            }
            writer.end_object();
        }
        else if (command == "DeviceStatus")
        {
            finish_head(false, true);
            writer.key("status")
                .begin_object()
                .field("online", online)
                .field("status", status)
                .field("device_time", xml_string(root, "DeviceTime"))
                .field("encode", xml_string(root, "Encode"))
                .field("record", xml_string(root, "Record"))
                .field("reason", xml_string(root, "Reason"))
                .end_object();
        }
        else if (command == "PresetQuery")
        {
            finish_head(true, false);
            writer.key("presets").begin_array();
            for (const auto& [id, preset_name] : presets)
            {
                writer.begin_object().field("preset_id", id).field("preset_name", preset_name).end_object();
            }
            writer.end_array();
        }
        else
        {
            const auto sum_value = *sum.value;
            if ((pending->records && pending->expected != sum_value) ||
                static_cast<std::int64_t>((pending->records ? pending->records->size() : 0) + records.size()) > sum_value)
            {
                request.reply(400);
                return;
            }
            if (sum_value > 1000)
            {
                output.failure = "record_result_too_large";
            }
            else
            {
                if (!pending->records)
                {
                    pending->records.emplace();
                    pending->expected = sum_value;
                }
                pending->records->insert(pending->records->end(), records.begin(), records.end());
                if (static_cast<std::int64_t>(pending->records->size()) != pending->expected)
                {
                    request.reply(200);
                    return;
                }
                finish_head(true, true);
                writer.field("sum_num", pending->expected).key("records").begin_array();
                for (const auto& record : *pending->records)
                {
                    writer.begin_object()
                        .field("device_id", record.device_id)
                        .field("name", record.name)
                        .field("file_path", record.file_path)
                        .field("address", record.address)
                        .field("start_time", record.start_time)
                        .field("end_time", record.end_time)
                        .field("secrecy", record.secrecy)
                        .field("type", record.type)
                        .field("recorder_id", record.recorder_id)
                        .field("file_size", record.file_size)
                        .end_object();
                }
                writer.end_array();
            }
        }
        if (output.failure.empty())
        {
            writer.end_object();
            output.body = writer.finish();
        }
        if (!pending->response)
        {
            pending->response = std::move(output);
            pending->response_event.set();
        }
    }
    request.reply(200);
}

void signaling_service::handle_alarm(sip_request& request, const manscdp_document& document)
{
    const auto root = document.root();
    const auto sn = xml_integer(root, "SN");
    const auto source_id = xml_string(root, "DeviceID");
    const auto from = request.from();
    if (!sn.valid || !from || sn.value.value_or(0) <= 0 || !valid_digits(source_id, 20))
    {
        request.reply(400);
        return;
    }
    const auto device_id = from->user;
    const bool own_channel = channels_.get(device_id, source_id) != nullptr;
    if (stopping_device(device_id) || !devices_.registered_source(device_id, request.source(), now()) || (source_id != device_id && !own_channel))
    {
        request.reply(403);
        return;
    }
    request.reply(200);
    const auto info = xml_last_child(root, "Info");
    alarms_.add(alarm_record{
        0,
        device_id,
        source_id,
        xml_string(root, "AlarmPriority"),
        xml_string(root, "AlarmMethod"),
        info ? xml_string(info, "AlarmType") : std::string(),
        xml_string(root, "AlarmTime"),
        xml_string(root, "AlarmDescription"),
        xml_string(root, "Longitude"),
        xml_string(root, "Latitude"),
        system_clock::now(),
    });
    const auto* device = devices_.get(device_id);
    if (device == nullptr)
    {
        return;
    }
    spawn(
        [this, device = *device, body = manscdp_alarm_response(*sn.value, source_id), sn_value = *sn.value](const yield_context& yield)
        {
            const auto sent =
                send_manscdp(device, body, now() + std::chrono::duration_cast<steady_clock::duration>(cfg_.bye_timeout), nullptr, yield);
            if (!sent)
            {
                spdlog::warn("alarm response failed device_id={} sn={} error={}", device.id, sn_value, describe(sent.error()));
            }
        });
}

void signaling_service::handle_broadcast_response(sip_request& request, const manscdp_document& document)
{
    const auto root = document.root();
    const auto device_id = xml_string(root, "DeviceID");
    const auto found = broadcasts_.find(device_id);
    const auto session = found == broadcasts_.end() ? nullptr : found->second;
    const auto sn = xml_integer(root, "SN");
    if (!session || session->op->done() || sn.value.value_or(0) != session->sn || from_user(request) != session->device_id ||
        !devices_.registered_source(session->device_id, request.source(), now()))
    {
        request.reply(403);
        return;
    }
    std::optional<error> outcome;
    if (xml_string(root, "Result") != "OK")
    {
        outcome = error{failure::broadcast_rejected, 0, "device rejected broadcast"};
        session->op->cancel(*outcome);
    }
    if (!session->business)
    {
        session->business = outcome;
        session->business_event.set();
    }
    request.reply(200);
}

void signaling_service::on_invite(sip_request& request)
{
    const auto from = request.from();
    const auto to = request.to();
    const auto target = request.request_uri();
    const auto content_type = request.header("Content-Type");
    const auto type = content_type ? media_type(*content_type) : std::nullopt;
    const auto subject = request.header("Subject");
    if (!from || !to || !target || target->scheme != "sip" || target->user != to->user || !type || *type != "application/sdp" ||
        request.body().size() > manscdp_body_limit || !subject)
    {
        request.reply(488);
        return;
    }
    const auto found = broadcasts_.find(from->user);
    const auto session = found == broadcasts_.end() ? nullptr : found->second;
    const auto parts = split(*subject, ',');
    if (!session || session->op->done() || session->source_id != to->user || parts.size() != 2 ||
        !trim(parts[0]).starts_with(session->source_id + ":") || !trim(parts[1]).starts_with(session->device_id + ":") ||
        !devices_.registered_source(session->device_id, request.source(), now()) || !session->local)
    {
        request.reply(403);
        return;
    }
    if (session->dialog)
    {
        request.reply(486);
        return;
    }
    const auto peer = parse_broadcast_offer(request.body(), request.source());
    if (!peer)
    {
        request.reply(488);
        return;
    }
    auto dialog = std::make_shared<broadcast_dialog>();
    dialog->transaction = request.transaction();
    dialog->peer = *peer;
    dialog->invite_cseq = request.cseq();
    session->dialog = dialog;
    session->invited.set();
    request.add_header("Contact", sip_contact(session->source_id));
    request.add_header("Content-Type", "application/sdp");
    request.reply(200, build_broadcast_answer(session->source_id, *session->local, peer->ssrc));
    dialog->answered = true;
}

void signaling_service::on_ack(const sip_request* request, const void* transaction, const sip_dialog_ref& dialog, int code)
{
    for (const auto& [device_id, session] : broadcasts_)
    {
        auto owned = session->dialog;
        if (!owned || owned->transaction != transaction || owned->answer_done.is_set())
        {
            continue;
        }
        if (request == nullptr)
        {
            owned->answer_error = error{failure::sip_failed, 0, "broadcast ACK timed out code=" + std::to_string(code)};
            owned->answer_done.set();
            return;
        }
        const auto target = request->request_uri();
        if (code != 200 || !dialog || !target || target->user != session->source_id ||
            !devices_.registered_source(session->device_id, request->source(), now()))
        {
            return;
        }
        owned->dialog = dialog;
        owned->acked.set();
        owned->answer_done.set();
        return;
    }
}

void signaling_service::on_bye(sip_request& request)
{
    for (const auto& [device_id, session] : broadcasts_)
    {
        const auto owned = session->dialog;
        if (!owned || !owned->dialog || !owned->dialog.matches(request.message()))
        {
            continue;
        }
        const auto target = request.request_uri();
        if (request.cseq_method() != "BYE" || request.cseq() <= owned->invite_cseq || !target || target->user != session->source_id ||
            !devices_.registered_source(session->device_id, request.source(), now()))
        {
            request.reply(481);
            return;
        }
        session->op->cancel(error{failure::broadcast_remote_bye, 0, "device ended broadcast"});
        request.reply(200);
        return;
    }
    handle_remote_bye(request);
}

void signaling_service::handle_remote_bye(sip_request& request)
{
    const auto session = dialog_session(request);
    if (!session)
    {
        request.reply(481);
        return;
    }
    if (!session->key.history_id.empty())
    {
        request.reply(200);
        finish_playback(session, false);
        return;
    }
    const auto current = sessions_.find(session->key);
    if (current == sessions_.end() || current->second != session || session->state != live_state::streaming)
    {
        request.reply(481);
        return;
    }
    session->state = live_state::stopping;
    revoke_stream(session->stream_id);
    request.reply(200);
    spawn(
        [this, session](const yield_context& yield)
        {
            if (const auto failed = cleanup(session, false, yield))
            {
                spdlog::warn("remote BYE cleanup failed stream_id={} error={}", session->stream_id, describe(*failed));
            }
        });
}

void signaling_service::handle_playback_end(sip_request& request, std::string_view channel_id)
{
    const auto session = dialog_session(request);
    if (!session || session->key.history_id.empty() || session->key.channel_id != channel_id)
    {
        request.reply(481);
        return;
    }
    request.reply(200);
    finish_playback(session, true);
}

}    // namespace media_server::signaling
