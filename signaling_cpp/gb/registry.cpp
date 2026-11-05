#include <array>
#include <charconv>
#include <algorithm>

#include <openssl/rand.h>

#include "signaling_cpp/gb/registry.h"

namespace media_server::signaling
{

namespace
{

constexpr std::size_t alarm_capacity = 1000;
constexpr std::size_t alarm_page_limit = 200;

std::string random_text()
{
    static constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    std::array<unsigned char, 26> random{};
    if (RAND_bytes(random.data(), static_cast<int>(random.size())) != 1)
    {
        std::abort();
    }
    std::string result;
    for (const auto value : random)
    {
        result.push_back(alphabet[value % alphabet.size()]);
    }
    return result;
}

}    // namespace

bool device_registry::add(registered_device device)
{
    bool became_online = true;
    if (const auto existing = devices_.find(device.id); existing != devices_.end())
    {
        became_online = !existing->second.online;
    }
    auto id = device.id;
    devices_[id] = std::move(device);
    return became_online;
}

bool device_registry::registered_source(std::string_view device_id, const udp::endpoint& remote, steady_clock::time_point now) const
{
    const auto* device = get(device_id);
    return device != nullptr && device->online && now < device->expires_at && device->remote_endpoint == remote;
}

bool device_registry::remove(std::string_view device_id)
{
    const auto found = devices_.find(device_id);
    if (found == devices_.end())
    {
        return false;
    }
    devices_.erase(found);
    return true;
}

const registered_device* device_registry::get(std::string_view device_id) const
{
    const auto found = devices_.find(device_id);
    return found == devices_.end() ? nullptr : &found->second;
}

std::optional<registered_device> device_registry::get_online(std::string_view device_id, steady_clock::time_point now) const
{
    const auto* device = get(device_id);
    if (device == nullptr || !device->online || now >= device->expires_at)
    {
        return std::nullopt;
    }
    return *device;
}

bool device_registry::keepalive(std::string_view device_id, const udp::endpoint& remote, steady_clock::time_point now, system_clock::time_point wall)
{
    const auto found = devices_.find(device_id);
    if (found == devices_.end() || !found->second.online || found->second.remote_endpoint != remote || now >= found->second.expires_at)
    {
        return false;
    }
    found->second.last_heartbeat = now;
    found->second.last_heartbeat_wall = wall;
    return true;
}

std::vector<std::string> device_registry::expire(steady_clock::time_point now, std::chrono::nanoseconds heartbeat_timeout)
{
    std::vector<std::string> offline;
    for (auto device = devices_.begin(); device != devices_.end();)
    {
        if (now >= device->second.expires_at)
        {
            if (device->second.online)
            {
                offline.push_back(device->first);
            }
            device = devices_.erase(device);
            continue;
        }
        if (device->second.online && now >= device->second.last_heartbeat + heartbeat_timeout)
        {
            device->second.online = false;
            offline.push_back(device->first);
        }
        ++device;
    }
    return offline;
}

void channel_registry::begin_query(std::string_view device_id, std::int64_t sn, steady_clock::time_point now)
{
    pending_[{std::string(device_id), sn}] = pending_catalog{0, {}, now + std::chrono::seconds(10)};
}

void channel_registry::cancel_query(std::string_view device_id, std::int64_t sn) { pending_.erase({std::string(device_id), sn}); }

result<void> channel_registry::apply(const catalog_response& response, steady_clock::time_point now)
{
    const auto key = std::pair{response.device_id, response.sn};
    const auto found = pending_.find(key);
    const auto items = static_cast<std::int64_t>(response.items.size());
    if (found == pending_.end() || response.sum_num < 0 || response.list_num != items || response.sum_num < items)
    {
        return fail(failure::invalid, "invalid Catalog response");
    }
    if (now >= found->second.expires_at)
    {
        pending_.erase(found);
        return fail(failure::invalid, "expired Catalog response");
    }
    auto expected = found->second.expected;
    if (expected == 0)
    {
        expected = response.sum_num;
    }
    else if (expected != response.sum_num)
    {
        return fail(failure::invalid, "inconsistent Catalog SumNum");
    }
    auto merged = found->second.channels;
    for (const auto& item : response.items)
    {
        if (!valid_digits(item.device_id, 20))
        {
            return fail(failure::invalid, "invalid Catalog channel");
        }
        merged[item.device_id] = channel{response.device_id, item.device_id, item.name, item.parent_id, item.status == "ON" ? "ON" : "OFF"};
    }
    if (static_cast<std::int64_t>(merged.size()) > expected)
    {
        return fail(failure::invalid, "Catalog exceeds SumNum");
    }
    if (static_cast<std::int64_t>(merged.size()) == expected)
    {
        auto& target = channels_[response.device_id];
        target.clear();
        for (auto& [id, value] : merged)
        {
            target.emplace(id, std::move(value));
        }
        pending_.erase(found);
        return {};
    }
    found->second.expected = expected;
    found->second.channels = std::move(merged);
    return {};
}

const channel* channel_registry::get(std::string_view device_id, std::string_view channel_id) const
{
    const auto device = channels_.find(device_id);
    if (device == channels_.end())
    {
        return nullptr;
    }
    const auto found = device->second.find(channel_id);
    return found == device->second.end() ? nullptr : &found->second;
}

std::vector<channel> channel_registry::list(std::string_view device_id) const
{
    std::vector<channel> result;
    if (const auto device = channels_.find(device_id); device != channels_.end())
    {
        for (const auto& [id, value] : device->second)
        {
            result.push_back(value);
        }
    }
    return result;
}

void channel_registry::remove_device(std::string_view device_id)
{
    if (const auto device = channels_.find(device_id); device != channels_.end())
    {
        channels_.erase(device);
    }
    std::erase_if(pending_, [device_id](const auto& entry) { return entry.first.first == device_id; });
}

void channel_registry::expire(steady_clock::time_point now)
{
    std::erase_if(pending_, [now](const auto& entry) { return now >= entry.second.expires_at; });
}

alarm_log::alarm_log() : generation_(random_text()) {}

void alarm_log::add(alarm_record record)
{
    ++latest_;
    record.seq = latest_;
    records_.push_back(std::move(record));
    while (records_.size() > alarm_capacity)
    {
        records_.pop_front();
    }
}

result<alarm_page> alarm_log::since(std::string_view cursor) const
{
    alarm_page page;
    page.latest = latest_;
    std::int64_t after = 0;
    if (cursor != "0")
    {
        const auto dot = cursor.find('.');
        if (dot == std::string_view::npos || dot == 0)
        {
            return fail(failure::invalid, "invalid alarm cursor");
        }
        const auto generation = cursor.substr(0, dot);
        const auto sequence = cursor.substr(dot + 1);
        const auto converted = std::from_chars(sequence.data(), sequence.data() + sequence.size(), after);
        if (sequence.empty() || converted.ec != std::errc{} || converted.ptr != sequence.data() + sequence.size() || after < 0 ||
            std::to_string(after) != sequence)
        {
            return fail(failure::invalid, "invalid alarm cursor");
        }
        if (generation != generation_ || after > latest_)
        {
            page.reset = true;
            after = 0;
        }
    }
    for (const auto& record : records_)
    {
        if (record.seq <= after)
        {
            continue;
        }
        if (page.alarms.empty())
        {
            page.gap = record.seq != after + 1;
        }
        if (page.alarms.size() == alarm_page_limit)
        {
            break;
        }
        page.alarms.push_back(record);
    }
    if (!page.alarms.empty())
    {
        after = page.alarms.back().seq;
    }
    page.next_cursor = generation_ + "." + std::to_string(after);
    return page;
}

ssrc_allocator::ssrc_allocator(std::string_view domain)
{
    std::uint32_t prefix = 0;
    std::from_chars(domain.data() + 3, domain.data() + 8, prefix);
    prefix_ = prefix * 10000;
}

result<std::uint32_t> ssrc_allocator::acquire(receiver_kind kind)
{
    for (int attempt = 0; attempt < 9999; ++attempt)
    {
        const auto candidate = next_;
        ++next_;
        if (next_ == 10000)
        {
            next_ = 1;
        }
        if (active_.contains(candidate))
        {
            continue;
        }
        active_.insert(candidate);
        auto ssrc = prefix_ + candidate;
        if (kind == receiver_kind::playback)
        {
            ssrc += 1000000000;
        }
        return ssrc;
    }
    return fail(failure::invalid, "no GB28181 SSRC available");
}

void ssrc_allocator::release(std::uint32_t ssrc) { active_.erase(ssrc % 10000); }

result<std::string> encode_ptz(std::string_view command, std::int64_t value)
{
    std::array<std::uint8_t, 8> packet{0xA5, 0x0F, 0, 0, 0, 0, 0, 0};
    static const std::map<std::string_view, std::uint8_t> codes = {
        {"right", 0x01},
        {"left", 0x02},
        {"down", 0x04},
        {"up", 0x08},
        {"down_right", 0x05},
        {"down_left", 0x06},
        {"up_right", 0x09},
        {"up_left", 0x0A},
        {"zoom_in", 0x10},
        {"zoom_out", 0x20},
        {"preset_set", 0x81},
        {"preset_goto", 0x82},
        {"preset_remove", 0x83},
    };
    if (command == "stop")
    {
        if (value != 0)
        {
            return fail(failure::invalid, "STOP does not accept speed");
        }
    }
    else if (const auto code = codes.find(command); code != codes.end())
    {
        packet[3] = code->second;
    }
    else
    {
        return fail(failure::invalid, "unsupported PTZ command");
    }
    if ((packet[3] & 0x80U) != 0)
    {
        if (value < 1 || value > 255)
        {
            return fail(failure::invalid, "invalid preset ID");
        }
        packet[5] = static_cast<std::uint8_t>(value);
    }
    else if ((packet[3] & 0x0FU) != 0)
    {
        if (value < 1 || value > 255)
        {
            return fail(failure::invalid, "invalid direction speed");
        }
        if ((packet[3] & 0x03U) != 0)
        {
            packet[4] = static_cast<std::uint8_t>(value);
        }
        if ((packet[3] & 0x0CU) != 0)
        {
            packet[5] = static_cast<std::uint8_t>(value);
        }
    }
    else if (command != "stop")
    {
        if (value < 1 || value > 15)
        {
            return fail(failure::invalid, "invalid zoom speed");
        }
        packet[6] = static_cast<std::uint8_t>(value << 4);
    }
    std::uint8_t checksum = 0;
    for (std::size_t index = 0; index < 7; ++index)
    {
        checksum = static_cast<std::uint8_t>(checksum + packet[index]);
    }
    packet[7] = checksum;
    static constexpr std::string_view digits = "0123456789ABCDEF";
    std::string result;
    for (const auto byte : packet)
    {
        result.push_back(digits[byte >> 4U]);
        result.push_back(digits[byte & 0x0FU]);
    }
    return result;
}

}    // namespace media_server::signaling
