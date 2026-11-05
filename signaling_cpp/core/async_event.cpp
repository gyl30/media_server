#include <algorithm>

#include "signaling_cpp/core/async_event.h"

namespace media_server::signaling
{

void async_event::set()
{
    set_ = true;
    for (auto* waiter : waiters_)
    {
        waiter->cancel();
    }
}

bool wait_any(std::initializer_list<async_event*> events, steady_clock::time_point deadline, const boost::asio::yield_context& yield)
{
    const auto any_set = [&events]
    { return std::ranges::any_of(events, [](const async_event* event) { return event != nullptr && event->is_set(); }); };
    if (any_set())
    {
        return true;
    }
    boost::asio::steady_timer timer(yield.get_executor(), deadline);
    for (auto* event : events)
    {
        if (event != nullptr)
        {
            event->waiters_.push_back(&timer);
        }
    }
    boost::system::error_code ignored;
    timer.async_wait(yield[ignored]);
    for (auto* event : events)
    {
        if (event != nullptr)
        {
            std::erase(event->waiters_, &timer);
        }
    }
    return any_set();
}

void sleep_until(steady_clock::time_point deadline, const boost::asio::yield_context& yield)
{
    boost::asio::steady_timer timer(yield.get_executor(), deadline);
    boost::system::error_code ignored;
    timer.async_wait(yield[ignored]);
}

bool async_mutex::try_lock()
{
    if (locked_)
    {
        return false;
    }
    locked_ = true;
    return true;
}

void async_mutex::lock(const boost::asio::yield_context& yield)
{
    while (locked_)
    {
        async_event released;
        waiters_.push_back(&released);
        wait_any({&released}, steady_clock::time_point::max(), yield);
        std::erase(waiters_, &released);
    }
    locked_ = true;
}

void async_mutex::unlock()
{
    locked_ = false;
    if (!waiters_.empty())
    {
        waiters_.front()->set();
    }
}

std::shared_ptr<operation> operation::create(boost::asio::io_context& context, std::optional<steady_clock::time_point> deadline)
{
    auto result = std::make_shared<operation>();
    result->deadline_ = deadline;
    if (deadline)
    {
        result->timer_ = std::make_unique<boost::asio::steady_timer>(context, *deadline);
        result->timer_->async_wait(
            [weak = std::weak_ptr<operation>(result)](boost::system::error_code wait_error)
            {
                if (wait_error)
                {
                    return;
                }
                if (auto self = weak.lock())
                {
                    self->cancel(error{failure::deadline_exceeded, 0, "deadline exceeded"});
                }
            });
    }
    return result;
}

void operation::cancel(error cause)
{
    if (done_.is_set())
    {
        return;
    }
    cause_ = std::move(cause);
    if (timer_)
    {
        timer_->cancel();
    }
    done_.set();
}

}    // namespace media_server::signaling
