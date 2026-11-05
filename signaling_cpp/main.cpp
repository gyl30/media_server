#include <csignal>
#include <cstdlib>

#include <spdlog/spdlog.h>
#include <boost/asio/spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/io_context.hpp>

#include "signaling_cpp/config.h"
#include "signaling_cpp/service.h"
#include "signaling_cpp/sip/sip_timer.h"
#include "signaling_cpp/store/database.h"

int main(int argc, char** argv)
{
    using namespace media_server::signaling;
    const std::vector<std::string> arguments(argv + 1, argv + argc);
    auto cfg = parse_config(arguments);
    if (!cfg)
    {
        spdlog::error("signaling stopped error={}", describe(cfg.error()));
        return 1;
    }
    auto store = database::open(cfg->database);
    if (!store)
    {
        spdlog::error("signaling stopped error={}", describe(store.error()));
        return 1;
    }
    boost::asio::io_context context;
    bind_sip_timers(context);
    auto* service = new signaling_service(context, std::move(*cfg), std::move(*store));
    boost::asio::signal_set signals(context, SIGINT, SIGTERM);
    signals.async_wait(
        [service](const boost::system::error_code& error, int)
        {
            if (!error)
            {
                service->request_stop();
            }
        });
    boost::asio::spawn(
        context,
        [service, &signals](const boost::asio::yield_context& yield)
        {
            service->run(yield);
            boost::system::error_code ignored;
            signals.cancel(ignored);
        },
        boost::asio::detached);
    context.run();
    const int code = service->failed() ? 1 : 0;
    spdlog::shutdown();
    std::_Exit(code);
}
