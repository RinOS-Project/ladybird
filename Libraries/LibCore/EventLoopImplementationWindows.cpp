/*
 * Copyright (c) 2023, Andreas Kling <andreas@ladybird.org>
 * Copyright (c) 2024-2025, stasoid <stasoid@yahoo.com>
 * Copyright (c) 2025, ayeteadoe <ayeteadoe@gmail.com>
 * Copyright (c) 2025, Ryszard Goc <ryszardgoc@gmail.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Assertions.h>
#include <AK/Diagnostics.h>
#include <AK/HashMap.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <AK/Windows.h>
#include <winternl.h>
#include <LibCore/EventLoopImplementationWindows.h>
#include <LibCore/Notifier.h>
#include <LibCore/ThreadEventQueue.h>
#include <LibCore/Timer.h>
#include <LibThreading/Mutex.h>

struct OwnHandle {
    HANDLE handle = NULL;

    explicit OwnHandle(HANDLE h = NULL)
        : handle(h)
    {
    }

    OwnHandle(OwnHandle&& h)
    {
        handle = h.handle;
        h.handle = NULL;
    }

    // This operation can only be done when handle is NULL
    OwnHandle& operator=(OwnHandle&& other)
    {
        VERIFY(!handle);
        if (this == &other)
            return *this;
        handle = other.handle;
        other.handle = NULL;
        return *this;
    }

    ~OwnHandle()
    {
        if (handle)
            CloseHandle(handle);
    }

    bool operator==(OwnHandle const& h) const { return handle == h.handle; }
    bool operator==(HANDLE h) const { return handle == h; }
};

template<>
struct Traits<OwnHandle> : DefaultTraits<OwnHandle> {
    static unsigned hash(OwnHandle const& h) { return Traits<HANDLE>::hash(h.handle); }
};
template<>
constexpr bool IsHashCompatible<HANDLE, OwnHandle> = true;

namespace Core {

enum class CompletionType : u8 {
    Wake,
    Timer,
    Notifer,
};

struct CompletionPacket {
    CompletionType type;
};

static Error error_from_ntstatus(NTSTATUS status);

struct EventLoopWake final : CompletionPacket {
    OwnHandle wait_packet;
    OwnHandle wait_event;
};

struct EventLoopTimer final : CompletionPacket {

    ~EventLoopTimer()
    {
        if (timer.handle)
            CancelWaitableTimer(timer.handle);
    }

    OwnHandle timer;
    OwnHandle wait_packet;
    bool is_periodic { false };
    bool wait_packet_associated { false };
    bool cancel_pending { false };
    WeakPtr<EventReceiver> owner;
};

struct EventLoopNotifier final : CompletionPacket {

    ~EventLoopNotifier()
    {
    }

    int fd { -1 };
    Vector<Notifier*> subscribers;
    bool cancel_pending { false };
    OwnHandle wait_packet;
    OwnHandle wait_event;
};

struct ThreadData {
    static ThreadData* the()
    {
        thread_local OwnPtr<ThreadData> thread_data = make<ThreadData>();
        if (thread_data)
            return &*thread_data;
        return nullptr;
    }

    ThreadData()
        : wake_data(make<EventLoopWake>())
    {
        wake_data->type = CompletionType::Wake;
        wake_data->wait_event.handle = CreateEvent(NULL, FALSE, FALSE, NULL);
        if (!wake_data->wait_event.handle) {
            initialization_error = Error::from_windows_error();
            return;
        }

        // Consider a way for different event loops to have a different number of threads
        iocp.handle = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
        if (!iocp.handle) {
            initialization_error = Error::from_windows_error();
            return;
        }

        NTSTATUS status = g_system.NtCreateWaitCompletionPacket(&wake_data->wait_packet.handle, GENERIC_READ | GENERIC_WRITE, NULL);
        if (!NT_SUCCESS(status)) {
            initialization_error = error_from_ntstatus(status);
            return;
        }
        status = g_system.NtAssociateWaitCompletionPacket(wake_data->wait_packet.handle, iocp.handle, wake_data->wait_event.handle, wake_data.ptr(), NULL, 0, 0, NULL);
        if (!NT_SUCCESS(status))
            initialization_error = error_from_ntstatus(status);
    }
    ~ThreadData()
    {
        if (wake_data->wait_packet.handle) {
            NTSTATUS status = g_system.NtCancelWaitCompletionPacket(wake_data->wait_packet.handle, TRUE);
            if (!NT_SUCCESS(status))
                dbgln("Failed to cancel the Windows event-loop wake packet during teardown: {}", error_from_ntstatus(status));
        }
    }

    OwnHandle iocp;
    Optional<Error> initialization_error;

    // These are only used to register and unregister. The event loop doesn't access these.
    HashMap<intptr_t, NonnullOwnPtr<EventLoopTimer>> timers;
    HashMap<EventLoopTimer*, NonnullOwnPtr<EventLoopTimer>> cancelled_timers;
    HashMap<Notifier*, EventLoopNotifier*> notifiers;
    HashMap<int, NonnullOwnPtr<EventLoopNotifier>> notifier_events;
    HashMap<EventLoopNotifier*, NonnullOwnPtr<EventLoopNotifier>> cancelled_notifiers;

    // The wake completion packet is posted to the thread's event loop to wake it.
    NonnullOwnPtr<EventLoopWake> wake_data;
};

EventLoopImplementationWindows::EventLoopImplementationWindows()
    : m_wake_event(ThreadData::the() ? ThreadData::the()->wake_data->wait_event.handle : nullptr)
{
}

EventLoopImplementationWindows::~EventLoopImplementationWindows()
{
}

int EventLoopImplementationWindows::exec()
{
    auto result = exec_with_error();
    if (result.is_error()) {
        dbgln("Windows event loop failed: {}", result.error());
        return -1;
    }
    return result.release_value();
}

ErrorOr<int> EventLoopImplementationWindows::exec_with_error()
{
    for (;;) {
        if (m_exit_requested)
            return m_exit_code;
        TRY(pump_with_error(PumpMode::WaitForEvents));
    }
}

static constexpr bool debug_event_loop = false;

size_t EventLoopImplementationWindows::pump(PumpMode pump_mode)
{
    auto result = pump_with_error(pump_mode);
    if (result.is_error()) {
        dbgln("Windows event loop pump failed: {}", result.error());
        return 0;
    }
    return result.release_value();
}

static Error error_from_ntstatus(NTSTATUS status)
{
    return Error::from_windows_error(RtlNtStatusToDosError(status));
}

static NotificationType notification_type_from_network_events(WSANETWORKEVENTS const& events)
{
    NotificationType type = NotificationType::None;
    if (events.lNetworkEvents & (FD_READ | FD_ACCEPT | FD_OOB))
        type |= NotificationType::Read;
    if (events.lNetworkEvents & (FD_WRITE | FD_CONNECT))
        type |= NotificationType::Write;
    if (events.lNetworkEvents & FD_CLOSE)
        type |= NotificationType::HangUp;
    for (int event_index = 0; event_index < FD_MAX_EVENTS; ++event_index) {
        if (events.iErrorCode[event_index] != 0) {
            type |= NotificationType::Error;
            break;
        }
    }
    return type;
}

ErrorOr<size_t> EventLoopImplementationWindows::pump_with_error(PumpMode pump_mode)
{
    auto& event_queue = ThreadEventQueue::current();
    auto* thread_data = ThreadData::the();
    if (!thread_data)
        return Error::from_errno(ENOMEM);
    if (thread_data->initialization_error.has_value())
        return Error::copy(thread_data->initialization_error.value());

    // NOTE: The number of entries to dequeue is to be optimized. Ideally we always dequeue all outstanding packets,
    // but we don't want to increase the cost of each pump unnecessarily. If more than one entry is never dequeued
    // at once, we could switch to using GetQueuedCompletionStatus which directly returns the values.
    constexpr ULONG entry_count = 32;
    OVERLAPPED_ENTRY entries[entry_count];
    ULONG entries_removed = 0;

    bool has_pending_events = event_queue.has_pending_events();
    DWORD timeout = 0;
    if (!has_pending_events && pump_mode == PumpMode::WaitForEvents)
        timeout = INFINITE;

    BOOL success = GetQueuedCompletionStatusEx(thread_data->iocp.handle, entries, entry_count, &entries_removed, timeout, FALSE);
    dbgln_if(debug_event_loop, "Event loop dequed {} events", entries_removed);

    if (success) {
        for (ULONG i = 0; i < entries_removed; i++) {
            auto& entry = entries[i];
            auto* packet = reinterpret_cast<CompletionPacket*>(entry.lpCompletionKey);

            if (packet->type == CompletionType::Wake) {
                auto* wake_data = static_cast<EventLoopWake*>(packet);
                NTSTATUS status = g_system.NtAssociateWaitCompletionPacket(wake_data->wait_packet.handle, thread_data->iocp.handle, wake_data->wait_event.handle, wake_data, NULL, 0, 0, NULL);
                if (!NT_SUCCESS(status))
                    return error_from_ntstatus(status);
                continue;
            }
            if (packet->type == CompletionType::Timer) {
                auto* timer = static_cast<EventLoopTimer*>(packet);
                timer->wait_packet_associated = false;
                if (timer->cancel_pending) {
                    auto cancelled_timer = thread_data->cancelled_timers.take(timer);
                    if (!cancelled_timer.has_value())
                        return Error::from_errno(EIO);
                    continue;
                }
                if (auto owner = timer->owner.strong_ref())
                    event_queue.post_event(owner, Event::Type::Timer);
                if (timer->is_periodic) {
                    NTSTATUS status = g_system.NtAssociateWaitCompletionPacket(timer->wait_packet.handle, thread_data->iocp.handle, timer->timer.handle, timer, NULL, 0, 0, NULL);
                    if (!NT_SUCCESS(status))
                        return error_from_ntstatus(status);
                    timer->wait_packet_associated = true;
                }
                continue;
            }
            if (packet->type == CompletionType::Notifer) {
                auto* notifier_data = static_cast<EventLoopNotifier*>(packet);
                if (notifier_data->cancel_pending) {
                    auto cancelled_packet = thread_data->cancelled_notifiers.take(notifier_data);
                    if (!cancelled_packet.has_value())
                        return Error::from_errno(EIO);
                    continue;
                }
                WSANETWORKEVENTS network_events {};
                if (WSAEnumNetworkEvents(notifier_data->fd, notifier_data->wait_event.handle, &network_events) != 0) {
                    DWORD error = WSAGetLastError();
                    (void)WSAEventSelect(notifier_data->fd, NULL, 0);
                    for (auto* subscriber : notifier_data->subscribers) {
                        thread_data->notifiers.remove(subscriber);
                        subscriber->m_is_enabled = false;
                    }
                    notifier_data->subscribers.clear();
                    if (!thread_data->notifier_events.take(notifier_data->fd).has_value())
                        return Error::from_errno(EIO);
                    return Error::from_windows_error(error);
                }
                auto network_event_type = notification_type_from_network_events(network_events);
                for (auto* subscriber : notifier_data->subscribers) {
                    auto activation_type = network_event_type & subscriber->type();
                    if (activation_type == NotificationType::None)
                        continue;
                    subscriber->m_activation_type |= activation_type;
                    event_queue.post_event(subscriber, Core::Event::Type::NotifierActivation);
                }
                NTSTATUS status = g_system.NtAssociateWaitCompletionPacket(notifier_data->wait_packet.handle, thread_data->iocp.handle, notifier_data->wait_event.handle, notifier_data, NULL, 0, 0, NULL);
                if (!NT_SUCCESS(status)) {
                    (void)WSAEventSelect(notifier_data->fd, NULL, 0);
                    for (auto* subscriber : notifier_data->subscribers) {
                        thread_data->notifiers.remove(subscriber);
                        subscriber->m_is_enabled = false;
                    }
                    notifier_data->subscribers.clear();
                    if (!thread_data->notifier_events.take(notifier_data->fd).has_value())
                        return Error::from_errno(EIO);
                    return error_from_ntstatus(status);
                }
                continue;
            }
            dbgln("Windows event loop received an unknown completion packet type");
            return Error::from_errno(EIO);
        }
    } else {
        DWORD error = GetLastError();
        switch (error) {
        case WAIT_TIMEOUT:
            break;
        default:
            dbgln("GetQueuedCompletionStatusEx failed with unexpected error: {}", Error::from_windows_error(error));
            return Error::from_windows_error(error);
        }
    }

    return event_queue.process();
}

void EventLoopImplementationWindows::quit(int code)
{
    m_exit_requested = true;
    m_exit_code = code;
}

void EventLoopImplementationWindows::wake()
{
    if (m_wake_event && !SetEvent(m_wake_event))
        dbgln("Failed to signal the Windows event-loop wake event: {}", Error::from_windows_error());
}

static ErrorOr<int> notifier_type_to_network_event(NotificationType type)
{
    auto bits = static_cast<u8>(type);
    auto supported_bits = static_cast<u8>(NotificationType::Read)
        | static_cast<u8>(NotificationType::Write)
        | static_cast<u8>(NotificationType::HangUp)
        | static_cast<u8>(NotificationType::Error);
    if ((bits & ~supported_bits) != 0) {
        dbgln("Unsupported Windows notifier type mask: {}", bits);
        return Error::from_errno(EINVAL);
    }

    int network_events = 0;
    if (has_flag(type, NotificationType::Read))
        network_events |= FD_READ | FD_CLOSE | FD_ACCEPT | FD_OOB;
    if (has_flag(type, NotificationType::Write))
        network_events |= FD_WRITE | FD_CONNECT;
    if (has_flag(type, NotificationType::HangUp) || has_flag(type, NotificationType::Error))
        network_events |= FD_CLOSE;
    if (network_events == 0)
        return Error::from_errno(EINVAL);
    return network_events;
}

static ErrorOr<int> network_events_for_socket(int fd, NotificationType type)
{
    int socket_type = 0;
    int option_length = sizeof(socket_type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&socket_type), &option_length) != 0)
        return Error::from_windows_error(WSAGetLastError());

    switch (socket_type) {
    case SOCK_STREAM:
        return FD_READ | FD_WRITE | FD_OOB | FD_ACCEPT | FD_CONNECT | FD_CLOSE;
    case SOCK_DGRAM:
        if (has_flag(type, NotificationType::HangUp))
            return Error::from_errno(ENOTSUP);
        return FD_READ | FD_WRITE;
    default:
        return Error::from_errno(EPROTONOSUPPORT);
    }
}

void EventLoopManagerWindows::register_notifier(Notifier& notifier)
{
    auto result = try_register_notifier(notifier);
    if (result.is_error())
        dbgln("Windows notifier registration failed: {}", result.error());
}

ErrorOr<void> EventLoopManagerWindows::try_register_notifier(Notifier& notifier)
{
    auto* thread_data = ThreadData::the();
    if (!thread_data)
        return Error::from_errno(ENOMEM);
    if (thread_data->initialization_error.has_value())
        return Error::copy(thread_data->initialization_error.value());
    auto& notifiers = thread_data->notifiers;

    if (notifiers.contains(&notifier))
        return {};
    if (notifier.fd() < 0)
        return Error::from_errno(EBADF);

    // Validate the requested mask, but register a complete mask for this
    // socket the first time it is observed. WSAEventSelect replaces the
    // previous mask and clears its recorded events, so later subscribers can
    // safely share this event packet without reconfiguring the Winsock socket.
    (void)TRY(notifier_type_to_network_event(notifier.type()));
    auto network_events = TRY(network_events_for_socket(notifier.fd(), notifier.type()));
    auto existing_data = thread_data->notifier_events.get(notifier.fd());
    if (existing_data.has_value()) {
        auto* shared_data = existing_data.value();
        TRY(shared_data->subscribers.try_append(&notifier));
        notifiers.set(&notifier, shared_data);
        return {};
    }

    auto notifier_data = make<EventLoopNotifier>();
    notifier_data->type = CompletionType::Notifer;
    notifier_data->fd = notifier.fd();
    TRY(notifier_data->subscribers.try_append(&notifier));

    OwnHandle event { CreateEvent(NULL, FALSE, FALSE, NULL) };
    if (!event.handle)
        return Error::from_windows_error();
    int rc = WSAEventSelect(notifier.fd(), event.handle, network_events);
    if (rc != 0)
        return Error::from_windows_error(WSAGetLastError());

    notifier_data->wait_event = move(event);
    NTSTATUS status = g_system.NtCreateWaitCompletionPacket(&notifier_data->wait_packet.handle, GENERIC_READ | GENERIC_WRITE, NULL);
    if (!NT_SUCCESS(status)) {
        (void)WSAEventSelect(notifier.fd(), NULL, 0);
        return error_from_ntstatus(status);
    }
    status = g_system.NtAssociateWaitCompletionPacket(notifier_data->wait_packet.handle, thread_data->iocp.handle, notifier_data->wait_event.handle, notifier_data.ptr(), NULL, 0, 0, NULL);
    if (!NT_SUCCESS(status)) {
        (void)WSAEventSelect(notifier.fd(), NULL, 0);
        return error_from_ntstatus(status);
    }
    auto* notifier_data_ptr = notifier_data.ptr();
    thread_data->notifier_events.set(notifier.fd(), move(notifier_data));
    notifiers.set(&notifier, notifier_data_ptr);
    return {};
}

void EventLoopManagerWindows::unregister_notifier(Notifier& notifier)
{
    auto result = try_unregister_notifier(notifier);
    if (result.is_error())
        dbgln("Windows notifier cancellation is draining asynchronously: {}", result.error());
}

ErrorOr<void> EventLoopManagerWindows::try_unregister_notifier(Notifier& notifier)
{
    auto* thread_data = ThreadData::the();
    if (!thread_data)
        return Error::from_errno(ENOMEM);
    if (thread_data->initialization_error.has_value())
        return Error::copy(thread_data->initialization_error.value());

    auto& notifiers = thread_data->notifiers;
    auto maybe_notifier_data = notifiers.take(&notifier);
    if (!maybe_notifier_data.has_value())
        return {};
    auto* notifier_data = maybe_notifier_data.value();
    size_t subscriber_index = 0;
    while (subscriber_index < notifier_data->subscribers.size() && notifier_data->subscribers[subscriber_index] != &notifier)
        ++subscriber_index;
    if (subscriber_index == notifier_data->subscribers.size())
        return Error::from_errno(EIO);
    notifier_data->subscribers.remove(subscriber_index);
    if (!notifier_data->subscribers.is_empty())
        return {};

    auto owned_notifier_data = thread_data->notifier_events.take(notifier_data->fd);
    if (!owned_notifier_data.has_value())
        return Error::from_errno(EIO);
    auto notifier_data_owner = move(owned_notifier_data.value());
    int deselect_result = WSAEventSelect(notifier_data->fd, NULL, 0);
    DWORD deselect_error = deselect_result == 0 ? 0 : WSAGetLastError();
    // We are removing the signalled packets since the caller no longer expects them
    NTSTATUS status = g_system.NtCancelWaitCompletionPacket(notifier_data_owner->wait_packet.handle, TRUE);
    if (!NT_SUCCESS(status)) {
        // A failed cancellation may mean the completion is already queued. Keep
        // its packet storage registered until the event loop drains it, and
        // the subscriber list is already empty so no raw Notifier pointer is
        // retained when callers destroy their objects.
        notifier_data_owner->cancel_pending = true;
        if (!SetEvent(notifier_data_owner->wait_event.handle))
            dbgln("Failed to wake the Windows event loop to drain a cancelled notifier: {}", Error::from_windows_error());
        thread_data->cancelled_notifiers.set(notifier_data_owner.ptr(), move(notifier_data_owner));
        return error_from_ntstatus(status);
    }
    // TODO: Reuse the data structure
    if (deselect_error != 0)
        return Error::from_windows_error(deselect_error);
    return {};
}

intptr_t EventLoopManagerWindows::register_timer(EventReceiver& object, int milliseconds, bool should_reload)
{
    auto result = try_register_timer(object, milliseconds, should_reload);
    if (result.is_error()) {
        dbgln("Windows timer registration failed: {}", result.error());
        return 0;
    }
    return result.release_value();
}

ErrorOr<intptr_t> EventLoopManagerWindows::try_register_timer(EventReceiver& object, int milliseconds, bool should_reload)
{
    if (milliseconds < 0)
        return Error::from_errno(EINVAL);
    auto* thread_data = ThreadData::the();
    if (!thread_data)
        return Error::from_errno(ENOMEM);
    if (thread_data->initialization_error.has_value())
        return Error::copy(thread_data->initialization_error.value());
    auto& timers = thread_data->timers;

    // FIXME: This is a temporary fix for issue #3641
    bool manual_reset = static_cast<Timer&>(object).is_single_shot();
    OwnHandle timer { CreateWaitableTimer(NULL, manual_reset, NULL) };
    if (!timer.handle)
        return Error::from_windows_error();

    auto timer_data = TRY(adopt_nonnull_own_or_enomem(new (nothrow) EventLoopTimer));
    timer_data->type = CompletionType::Timer;
    timer_data->timer = move(timer);
    timer_data->owner = object.make_weak_ptr();
    timer_data->is_periodic = should_reload;

    NTSTATUS status = g_system.NtCreateWaitCompletionPacket(&timer_data->wait_packet.handle, GENERIC_READ | GENERIC_WRITE, NULL);
    if (!NT_SUCCESS(status))
        return error_from_ntstatus(status);

    LARGE_INTEGER first_time = {};
    // Measured in 0.1μs intervals, negative means starting from now
    first_time.QuadPart = -10'000LL * milliseconds;
    BOOL succeeded = SetWaitableTimer(timer_data->timer.handle, &first_time, should_reload ? milliseconds : 0, NULL, NULL, FALSE);
    if (!succeeded)
        return Error::from_windows_error();

    auto timer_id = reinterpret_cast<intptr_t>(timer_data.ptr());
    if (timers.get(timer_id).has_value())
        return Error::from_errno(EEXIST);
    status = g_system.NtAssociateWaitCompletionPacket(timer_data->wait_packet.handle, thread_data->iocp.handle, timer_data->timer.handle, timer_data.ptr(), NULL, 0, 0, NULL);
    if (!NT_SUCCESS(status))
        return error_from_ntstatus(status);
    timer_data->wait_packet_associated = true;

    timers.set(timer_id, move(timer_data));
    return timer_id;
}

void EventLoopManagerWindows::unregister_timer(intptr_t timer_id)
{
    auto result = try_unregister_timer(timer_id);
    if (result.is_error())
        dbgln("Windows timer cancellation is draining asynchronously: {}", result.error());
}

ErrorOr<void> EventLoopManagerWindows::try_unregister_timer(intptr_t timer_id)
{
    auto* thread_data = ThreadData::the();
    if (!thread_data)
        return Error::from_errno(ENOMEM);
    if (thread_data->initialization_error.has_value())
        return Error::copy(thread_data->initialization_error.value());

    auto maybe_timer = thread_data->timers.take(timer_id);
    if (!maybe_timer.has_value())
        return {};
    auto timer = move(maybe_timer.value());
    if (!timer->wait_packet_associated)
        return {};
    NTSTATUS status = g_system.NtCancelWaitCompletionPacket(timer->wait_packet.handle, TRUE);
    if (NT_SUCCESS(status))
        return {};

    CancelWaitableTimer(timer->timer.handle);
    timer->cancel_pending = true;
    thread_data->cancelled_timers.set(timer.ptr(), move(timer));
    return error_from_ntstatus(status);
}

int EventLoopManagerWindows::register_signal([[maybe_unused]] int signal_number, [[maybe_unused]] Function<void(int)> handler)
{
    // Windows does not provide the process-wide POSIX signal delivery contract
    // expected by this API. Return an invalid id so callers can continue
    // without registering a callback that will never run.
    dbgln("Core::EventLoopManagerWindows::register_signal(): POSIX signals are unsupported");
    return -1;
}

void EventLoopManagerWindows::unregister_signal([[maybe_unused]] int handler_id)
{
    // register_signal() never returns a valid id on Windows.
}

void EventLoopManagerWindows::did_post_event()
{
}

NonnullOwnPtr<EventLoopImplementation> EventLoopManagerWindows::make_implementation()
{
    return make<EventLoopImplementationWindows>();
}

}
