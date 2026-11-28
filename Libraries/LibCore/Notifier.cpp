/*
 * Copyright (c) 2018-2023, Andreas Kling <andreas@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Badge.h>
#include <AK/Diagnostics.h>
#include <LibCore/Event.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Notifier.h>

namespace Core {

Notifier::Notifier(int fd, Type type)
    : Notifier(fd, type, true)
{
}

Notifier::Notifier(int fd, Type type, bool enable_immediately)
    : m_fd(fd)
    , m_type(type)
{
    if (enable_immediately)
        set_enabled(true);
}

ErrorOr<NonnullRefPtr<Notifier>> Notifier::try_create(int fd, Type type, bool enabled)
{
    auto notifier = adopt_ref(*new Notifier(fd, type, false));
    TRY(notifier->try_set_enabled(enabled));
    return notifier;
}

Notifier::~Notifier()
{
    set_enabled(false);
}

void Notifier::set_enabled(bool enabled)
{
    auto result = try_set_enabled(enabled);
    if (result.is_error())
        dbgln("Notifier::set_enabled({}) failed: {}", enabled, result.error());
}

ErrorOr<void> Notifier::try_set_enabled(bool enabled)
{
    if (m_fd < 0)
        return enabled ? ErrorOr<void> { Error::from_errno(EBADF) } : ErrorOr<void> {};
    if (enabled == m_is_enabled)
        return {};
    if (enabled)
        TRY(Core::EventLoop::try_register_notifier({}, *this));
    else {
        auto result = Core::EventLoop::try_unregister_notifier({}, *this);
        // Cancellation can fail after the platform has detached this notifier
        // from future activations. Keep the public state disabled while the
        // backend drains the completion packet and returns the error.
        m_is_enabled = false;
        if (result.is_error())
            return result.release_error();
    }
    m_is_enabled = enabled;
    return {};
}

void Notifier::close()
{
    if (m_fd < 0)
        return;
    set_enabled(false);
    m_fd = -1;
}

void Notifier::set_type(Type type)
{
    auto result = try_set_type(type);
    if (result.is_error())
        dbgln("Notifier::set_type() failed: {}", result.error());
}

ErrorOr<void> Notifier::try_set_type(Type type)
{
    if (m_is_enabled) {
        // FIXME: Directly communicate intent to the EventLoop.
        TRY(try_set_enabled(false));
        m_type = type;
        TRY(try_set_enabled(true));
    } else {
        m_type = type;
    }
    return {};
}

void Notifier::event(Core::Event& event)
{
    if (event.type() == Core::Event::NotifierActivation) {
        if (on_activation)
            on_activation();
        m_activation_type = Type::None;
        return;
    }
    EventReceiver::event(event);
}

}
