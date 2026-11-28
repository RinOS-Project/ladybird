/*
 * Copyright (c) 2022-2023, Andreas Kling <andreas@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/Function.h>
#include <LibCore/Export.h>
#include <LibCore/Forward.h>

namespace Core {

class EventLoopImplementation;
class ThreadEventQueue;

class CORE_API EventLoopManager {
public:
    static EventLoopManager& the();
    static void install(EventLoopManager&);

    virtual ~EventLoopManager();

    virtual NonnullOwnPtr<EventLoopImplementation> make_implementation() = 0;

    virtual intptr_t register_timer(EventReceiver&, int milliseconds, bool should_reload) = 0;
    virtual void unregister_timer(intptr_t timer_id) = 0;
    virtual ErrorOr<intptr_t> try_register_timer(EventReceiver& receiver, int milliseconds, bool should_reload)
    {
        return register_timer(receiver, milliseconds, should_reload);
    }
    virtual ErrorOr<void> try_unregister_timer(intptr_t timer_id)
    {
        unregister_timer(timer_id);
        return {};
    }

    virtual void register_notifier(Notifier&) = 0;
    virtual void unregister_notifier(Notifier&) = 0;

    // Platforms with fallible notifier backends override this entry point so
    // callers that need the registration result can handle it. Existing
    // backends retain their established registration path.
    virtual ErrorOr<void> try_register_notifier(Notifier& notifier)
    {
        register_notifier(notifier);
        return {};
    }
    virtual ErrorOr<void> try_unregister_notifier(Notifier& notifier)
    {
        unregister_notifier(notifier);
        return {};
    }

    virtual void did_post_event() = 0;

    // FIXME: These APIs only exist for obscure use-cases inside SerenityOS. Try to get rid of them.
    virtual int register_signal(int signal_number, Function<void(int)> handler) = 0;
    virtual void unregister_signal(int handler_id) = 0;

protected:
    EventLoopManager();
};

class CORE_API EventLoopImplementation {
public:
    virtual ~EventLoopImplementation();

    enum class PumpMode {
        WaitForEvents,
        DontWaitForEvents,
    };

    virtual int exec() = 0;
    virtual size_t pump(PumpMode) = 0;
    virtual ErrorOr<int> exec_with_error() { return exec(); }
    virtual ErrorOr<size_t> pump_with_error(PumpMode mode) { return pump(mode); }
    virtual void quit(int) = 0;
    virtual void wake() = 0;
    virtual bool was_exit_requested() const = 0;

    virtual void deferred_invoke(Function<void()>&&);

protected:
    EventLoopImplementation();
    ThreadEventQueue& m_thread_event_queue;
};

}
