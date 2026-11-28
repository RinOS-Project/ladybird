/*
 * Copyright (c) 2025, ayeteadoe <ayeteadoe@gmail.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/IPv4Address.h>
#include <AK/Diagnostics.h>
#include <AK/ScopeGuard.h>
#include <AK/Types.h>
#include <LibCore/LocalServer.h>
#include <LibCore/Notifier.h>
#include <LibCore/Socket.h>
#include <LibCore/System.h>

#include <AK/Windows.h>
#include <errno.h>

namespace Core {

LocalServer::LocalServer() = default;

LocalServer::~LocalServer()
{
    if (static_cast<SOCKET>(m_fd) != INVALID_SOCKET)
        MUST(Core::System::close(m_fd));
}

ErrorOr<void> LocalServer::take_over_fd(int socket_fd)
{
    if (m_listening || m_fd >= 0)
        return Error::from_string_literal("Core::LocalServer: Can't perform socket takeover when already listening");

    m_fd = socket_fd;
    auto notifier_result = setup_notifier();
    if (notifier_result.is_error()) {
        auto error = notifier_result.release_error();
        auto close_result = Core::System::close(m_fd);
        if (!close_result.is_error())
            m_fd = -1;
        else
            dbgln("LocalServer could not close its socket after notifier registration failed: {}", close_result.error());
        return error;
    }
    m_listening = true;
    return {};
}

ErrorOr<void> LocalServer::setup_notifier()
{
    m_notifier = TRY(Notifier::try_create(m_fd, Notifier::Type::Read));
    m_notifier->on_activation = [this] {
        if (on_accept) {
            auto maybe_client_socket = accept();
            if (maybe_client_socket.is_error()) {
                dbgln("LocalServer::on_ready_to_read: Error accepting a connection: {}", maybe_client_socket.error());
                if (on_accept_error)
                    on_accept_error(maybe_client_socket.release_error());
                return;
            }

            on_accept(maybe_client_socket.release_value());
        }
    };
    return {};
}

bool LocalServer::listen(ByteString const& address)
{
    auto result = try_listen(address);
    if (result.is_error())
        dbgln("LocalServer::listen failed: {}", result.error());
    return !result.is_error();
}

ErrorOr<void> LocalServer::try_listen(ByteString const& address)
{
    if (m_listening || m_fd >= 0)
        return Error::from_errno(EADDRINUSE);

    m_fd = TRY(Core::System::socket(AF_LOCAL, SOCK_STREAM, 0));
    ArmedScopeGuard close_fd { [this] {
        if (m_fd >= 0) {
            auto result = Core::System::close(m_fd);
            if (result.is_error())
                dbgln("LocalServer failed to close its socket after listen setup failed: {}", result.error());
            else
                m_fd = -1;
        }
    } };
    int option = 1;
    TRY(Core::System::ioctl(m_fd, FIONBIO, &option));
    auto const ret = SetHandleInformation(to_handle(m_fd), HANDLE_FLAG_INHERIT, 0);
    if (ret == 0)
        return Error::from_windows_error();

    auto socket_address = SocketAddress::local(address);
    auto un_optional = socket_address.to_sockaddr_un();
    if (!un_optional.has_value())
        return Error::from_errno(EINVAL);

    auto un = un_optional.value();
    auto bind_result = Core::System::bind(m_fd, (sockaddr const*)&un, sizeof(un));
    if (bind_result.is_error())
        return bind_result.release_error();
    TRY(Core::System::listen(m_fd, 5));

    TRY(setup_notifier());

    m_listening = true;
    close_fd.disarm();
    return {};
}

ErrorOr<NonnullOwnPtr<LocalSocket>> LocalServer::accept()
{
    VERIFY(m_listening);
    sockaddr_un un;
    socklen_t un_size = sizeof(un);
    int accepted_fd = TRY(Core::System::accept(m_fd, (sockaddr*)&un, &un_size));
    return LocalSocket::adopt_fd(accepted_fd);
}

}
