#include <spdlog/spdlog.h>

#include "signaling_cpp/service.h"

namespace media_server::signaling
{

signaling_service::signaling_service(boost::asio::io_context& context, config cfg, std::unique_ptr<database> store)
    : context_(context),
      cfg_(std::move(cfg)),
      store_(std::move(store)),
      sip_(context_, *this, cfg_.sip_advertise_host, cfg_.sip_advertise_port),
      media_(cfg_.media, cfg_.media_request_timeout),
      http_(context_),
      auth_(cfg_.sip_domain, cfg_.sip_password),
      ssrcs_(cfg_.sip_domain),
      run_(operation::create(context_)),
      sip_run_(operation::create(context_))
{
    register_routes();
}

void signaling_service::request_stop() { run_->cancel(error{failure::canceled, 0, "context canceled"}); }

void signaling_service::run(const yield_context& yield)
{
    boost::system::error_code listen_error;
    sip_.startup(cfg_.sip_listen, listen_error);
    if (listen_error)
    {
        spdlog::error("signaling stopped error=listen udp {}: {}", cfg_.sip_listen_text, listen_error.message());
        failed_ = true;
        context_.stop();
        return;
    }
    http_.startup(cfg_.http_listen, listen_error);
    if (listen_error)
    {
        spdlog::error("signaling stopped error=listen tcp {}: {}", cfg_.http_listen_text, listen_error.message());
        failed_ = true;
        sip_.shutdown();
        context_.stop();
        return;
    }
    spdlog::info("SIP UDP listening address={}", cfg_.sip_listen_text);
    spdlog::info("internal HTTP listening address={}", cfg_.http_listen_text);
    spawn_task(sip_tasks_, sip_tasks_done_, [this](const yield_context& task_yield) { run_device_expiry(task_yield); });
    spawn_task(sip_tasks_, sip_tasks_done_, [this](const yield_context& task_yield) { run_catalog_queries(task_yield); });
    spawn_task(http_tasks_, http_tasks_done_, [this](const yield_context& task_yield) { run_token_expiry(task_yield); });
    spawn_task(http_tasks_, http_tasks_done_, [this](const yield_context& task_yield) { run_media_reconcile(task_yield); });
    spawn([this](const yield_context& task_yield) { resume_sources(task_yield); });

    wait_any({run_->event()}, steady_clock::time_point::max(), yield);
    for (const auto& [key, owner] : ptz_owners_)
    {
        owner->cancel(error{failure::canceled, 0, "context canceled"});
    }
    http_.shutdown(yield);
    while (http_tasks_ != 0)
    {
        http_tasks_done_ = async_event();
        wait_any({&http_tasks_done_}, steady_clock::time_point::max(), yield);
    }
    shutdown_rtsp_pulls(yield);
    shutdown_live(yield);
    shutdown_push_runs(yield);
    sip_run_->cancel(error{failure::canceled, 0, "context canceled"});
    while (sip_tasks_ != 0)
    {
        sip_tasks_done_ = async_event();
        wait_any({&sip_tasks_done_}, steady_clock::time_point::max(), yield);
    }
    sip_.shutdown();
    context_.stop();
}

}    // namespace media_server::signaling
