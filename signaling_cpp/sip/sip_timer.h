#ifndef SIGNALING_CPP_SIP_SIP_TIMER_H
#define SIGNALING_CPP_SIP_SIP_TIMER_H

#include <boost/asio/io_context.hpp>

namespace media_server::signaling
{

void bind_sip_timers(boost::asio::io_context& context);

}    // namespace media_server::signaling

#endif
