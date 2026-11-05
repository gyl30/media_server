#ifndef SIGNALING_CPP_GB_REGISTRY_H
#define SIGNALING_CPP_GB_REGISTRY_H

#include <map>
#include <set>
#include <deque>
#include <string>
#include <vector>
#include <cstdint>
#include <optional>
#include <string_view>

#include <boost/asio/ip/udp.hpp>

#include "signaling_cpp/core/text.h"
#include "signaling_cpp/core/error.h"
#include "signaling_cpp/sip/sip_stack.h"
#include "signaling_cpp/core/async_event.h"

namespace media_server::signaling
{

struct registered_device
{
    std::string id;
    sip_uri contact;
    udp::endpoint remote_endpoint;
    steady_clock::time_point expires_at;
    steady_clock::time_point last_heartbeat;
    system_clock::time_point last_heartbeat_wall;
    bool online{};
};

class device_registry
{
   public:
    bool add(registered_device device);
    [[nodiscard]] bool registered_source(std::string_view device_id, const udp::endpoint& remote, steady_clock::time_point now) const;
    bool remove(std::string_view device_id);
    [[nodiscard]] const registered_device* get(std::string_view device_id) const;
    [[nodiscard]] std::optional<registered_device> get_online(std::string_view device_id, steady_clock::time_point now) const;
    bool keepalive(std::string_view device_id, const udp::endpoint& remote, steady_clock::time_point now, system_clock::time_point wall);
    std::vector<std::string> expire(steady_clock::time_point now, std::chrono::nanoseconds heartbeat_timeout);

   private:
    std::map<std::string, registered_device, std::less<>> devices_;
};

struct channel
{
    std::string device_id;
    std::string id;
    std::string name;
    std::string parent_id;
    std::string status;
};

struct catalog_item
{
    std::string device_id;
    std::string name;
    std::string parent_id;
    std::string status;
};

struct catalog_response
{
    std::string device_id;
    std::int64_t sn{};
    std::int64_t sum_num{};
    std::int64_t list_num{};
    std::vector<catalog_item> items;
};

class channel_registry
{
   public:
    void begin_query(std::string_view device_id, std::int64_t sn, steady_clock::time_point now);
    void cancel_query(std::string_view device_id, std::int64_t sn);
    result<void> apply(const catalog_response& response, steady_clock::time_point now);
    [[nodiscard]] const channel* get(std::string_view device_id, std::string_view channel_id) const;
    [[nodiscard]] std::vector<channel> list(std::string_view device_id) const;
    void remove_device(std::string_view device_id);
    void expire(steady_clock::time_point now);

   private:
    struct pending_catalog
    {
        std::int64_t expected{};
        std::map<std::string, channel> channels;
        steady_clock::time_point expires_at;
    };

    std::map<std::string, std::map<std::string, channel, std::less<>>, std::less<>> channels_;
    std::map<std::pair<std::string, std::int64_t>, pending_catalog> pending_;
};

struct alarm_record
{
    std::int64_t seq{};
    std::string device_id;
    std::string source_id;
    std::string priority;
    std::string method;
    std::string type;
    std::string alarm_time;
    std::string description;
    std::string longitude;
    std::string latitude;
    system_clock::time_point received_at;
};

struct alarm_page
{
    std::vector<alarm_record> alarms;
    std::int64_t latest{};
    std::string next_cursor;
    bool reset{};
    bool gap{};
};

class alarm_log
{
   public:
    alarm_log();
    void add(alarm_record record);
    result<alarm_page> since(std::string_view cursor) const;

   private:
    std::string generation_;
    std::deque<alarm_record> records_;
    std::int64_t latest_{};
};

enum class receiver_kind
{
    live,
    playback,
};

class ssrc_allocator
{
   public:
    explicit ssrc_allocator(std::string_view domain);
    result<std::uint32_t> acquire(receiver_kind kind);
    void release(std::uint32_t ssrc);

   private:
    std::uint32_t prefix_{};
    std::uint32_t next_{1};
    std::set<std::uint32_t> active_;
};

result<std::string> encode_ptz(std::string_view command, std::int64_t value);

}    // namespace media_server::signaling

#endif
