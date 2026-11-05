#include <memory>
#include <chrono>

#include <boost/asio/steady_timer.hpp>

#include <sip-timer.h>

#include "signaling_cpp/sip/sip_timer.h"

namespace media_server::signaling
{
namespace
{

boost::asio::io_context* timer_context = nullptr;

struct sip_timer_entry
{
    explicit sip_timer_entry(boost::asio::io_context& context) : timer(context) {}

    boost::asio::steady_timer timer;
    sip_timer_handle handler{};
    void* parameter{};
};

}    // namespace

void bind_sip_timers(boost::asio::io_context& context) { timer_context = &context; }

}    // namespace media_server::signaling

extern "C"
{
    void sip_timer_init(void) {}

    void sip_timer_cleanup(void) {}

    sip_timer_t sip_timer_start(int timeout, sip_timer_handle handler, void* usrptr)
    {
        auto* entry = new media_server::signaling::sip_timer_entry(*media_server::signaling::timer_context);
        entry->handler = handler;
        entry->parameter = usrptr;
        entry->timer.expires_after(std::chrono::milliseconds(timeout));
        entry->timer.async_wait(
            [entry](boost::system::error_code error)
            {
                std::unique_ptr<media_server::signaling::sip_timer_entry> owned(entry);
                if (error)
                {
                    return;
                }
                owned->handler(owned->parameter);
            });
        return entry;
    }

    int sip_timer_stop(sip_timer_t* id)
    {
        if (id == nullptr || *id == nullptr)
        {
            return -1;
        }
        auto* entry = static_cast<media_server::signaling::sip_timer_entry*>(*id);
        *id = nullptr;
        return entry->timer.cancel() > 0 ? 0 : -1;
    }
}
