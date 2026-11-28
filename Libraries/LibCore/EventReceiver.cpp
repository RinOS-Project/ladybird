/*
 * Copyright (c) 2018-2021, Andreas Kling <andreas@ladybird.org>
 * Copyright (c) 2022, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Assertions.h>
#include <AK/Diagnostics.h>
#include <LibCore/Event.h>
#include <LibCore/EventLoop.h>
#include <LibCore/EventReceiver.h>
#include <errno.h>

namespace Core {

EventReceiver::EventReceiver() = default;

EventReceiver::~EventReceiver()
{
    stop_timer();
}

void EventReceiver::event(Core::Event& event)
{
    switch (event.type()) {
    case Core::Event::Timer:
        if (!m_timer_id)
            break; // Too late, the timer was already stopped.
        return timer_event(static_cast<TimerEvent&>(event));
    case Core::Event::Invalid:
        VERIFY_NOT_REACHED();
        break;
    default:
        break;
    }
}

void EventReceiver::timer_event(Core::TimerEvent&)
{
}

void EventReceiver::start_timer(int ms)
{
    auto result = try_start_timer(ms);
    if (result.is_error())
        dbgln("{} timer registration failed: {}", class_name(), result.error());
}

ErrorOr<void> EventReceiver::try_start_timer(int ms)
{
    if (ms < 0)
        return Error::from_errno(EINVAL);
    if (m_timer_id)
        return Error::from_errno(EALREADY);

    m_timer_id = TRY(Core::EventLoop::try_register_timer(*this, ms, true));
    return {};
}

void EventReceiver::stop_timer()
{
    auto result = try_stop_timer();
    if (result.is_error())
        dbgln("{} timer cancellation failed: {}", class_name(), result.error());
}

ErrorOr<void> EventReceiver::try_stop_timer()
{
    if (!m_timer_id)
        return {};
    auto timer_id = m_timer_id;
    m_timer_id = 0;
    return Core::EventLoop::try_unregister_timer(timer_id);
}

void EventReceiver::deferred_invoke(Function<void()> invokee)
{
    Core::deferred_invoke([invokee = move(invokee), strong_this = NonnullRefPtr(*this)] { invokee(); });
}

void EventReceiver::dispatch_event(Core::Event& e)
{
    event(e);
}

}
