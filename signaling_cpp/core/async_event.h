#ifndef SIGNALING_CPP_CORE_ASYNC_EVENT_H
#define SIGNALING_CPP_CORE_ASYNC_EVENT_H

#include <chrono>
#include <memory>
#include <deque>
#include <vector>
#include <optional>
#include <initializer_list>

#include <boost/asio/spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>

#include "signaling_cpp/core/error.h"

namespace media_server::signaling
{

using steady_clock = std::chrono::steady_clock;

class async_event
{
   public:
    void set();
    [[nodiscard]] bool is_set() const { return set_; }

   private:
    friend bool wait_any(std::initializer_list<async_event*> events, steady_clock::time_point deadline, const boost::asio::yield_context& yield);

    bool set_{};
    std::vector<boost::asio::steady_timer*> waiters_;
};

bool wait_any(std::initializer_list<async_event*> events, steady_clock::time_point deadline, const boost::asio::yield_context& yield);

void sleep_until(steady_clock::time_point deadline, const boost::asio::yield_context& yield);

class async_mutex
{
   public:
    bool try_lock();
    void lock(const boost::asio::yield_context& yield);
    void unlock();

   private:
    bool locked_{};
    std::deque<async_event*> waiters_;
};

class operation
{
   public:
    static std::shared_ptr<operation> create(boost::asio::io_context& context, std::optional<steady_clock::time_point> deadline = std::nullopt);

    void cancel(error cause);
    [[nodiscard]] bool done() const { return done_.is_set(); }
    [[nodiscard]] const std::optional<error>& cause() const { return cause_; }
    [[nodiscard]] std::optional<steady_clock::time_point> deadline() const { return deadline_; }
    async_event* event() { return &done_; }

   private:
    async_event done_;
    std::optional<error> cause_;
    std::optional<steady_clock::time_point> deadline_;
    std::unique_ptr<boost::asio::steady_timer> timer_;
};

}    // namespace media_server::signaling

#endif
