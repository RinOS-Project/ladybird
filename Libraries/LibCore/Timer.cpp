/*
 * Copyright (c) 2018-2025, Andreas Kling <andreas@ladybird.org>
 * Copyright (c) 2022, the SerenityOS developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibCore/Timer.h>
#include <AK/Diagnostics.h>
#include <errno.h>

namespace Core {

NonnullRefPtr<Timer> Timer::create()
{
    return adopt_ref(*new Timer);
}

NonnullRefPtr<Timer> Timer::create_repeating(int interval_ms, Function<void()>&& timeout_handler)
{
    return adopt_ref(*new Timer(interval_ms, move(timeout_handler)));
}

NonnullRefPtr<Timer> Timer::create_single_shot(int interval_ms, Function<void()>&& timeout_handler)
{
    auto timer = adopt_ref(*new Timer(interval_ms, move(timeout_handler)));
    timer->set_single_shot(true);
    return timer;
}

Timer::~Timer() = default;

Timer::Timer() = default;

Timer::Timer(int interval_ms, Function<void()>&& timeout_handler)
    : on_timeout(move(timeout_handler))
    , m_interval_ms(interval_ms)
{
}

void Timer::start()
{
    start(m_interval_ms);
}

void Timer::start(int interval_ms)
{
    auto result = try_start(interval_ms);
    if (result.is_error())
        dbgln("Timer::start({}) failed: {}", interval_ms, result.error());
}

ErrorOr<void> Timer::try_start()
{
    return try_start(m_interval_ms);
}

ErrorOr<void> Timer::try_start(int interval_ms)
{
    if (m_active)
        return {};
    if (interval_ms < 0)
        return Error::from_errno(EINVAL);
    m_interval_ms = interval_ms;
    TRY(try_start_timer(interval_ms));
    m_active = true;
    return {};
}

void Timer::restart()
{
    restart(m_interval_ms);
}

void Timer::restart(int interval_ms)
{
    auto result = try_restart(interval_ms);
    if (result.is_error())
        dbgln("Timer::restart({}) failed: {}", interval_ms, result.error());
}

ErrorOr<void> Timer::try_restart()
{
    return try_restart(m_interval_ms);
}

ErrorOr<void> Timer::try_restart(int interval_ms)
{
    if (m_active)
        TRY(try_stop());
    return try_start(interval_ms);
}

void Timer::stop()
{
    auto result = try_stop();
    if (result.is_error())
        dbgln("Timer::stop() failed: {}", result.error());
}

ErrorOr<void> Timer::try_stop()
{
    if (!m_active)
        return {};
    auto result = try_stop_timer();
    m_active = false;
    return result;
}

void Timer::set_active(bool active)
{
    if (active)
        start();
    else
        stop();
}

void Timer::timer_event(TimerEvent&)
{
    if (m_single_shot)
        stop();
    else {
        if (m_interval_dirty) {
            stop();
            start(m_interval_ms);
            m_interval_dirty = false;
        }
    }

    if (on_timeout)
        on_timeout();
}

}
