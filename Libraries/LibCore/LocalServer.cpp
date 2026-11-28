/*
 * Copyright (c) 2018-2021, Andreas Kling <andreas@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibCore/LocalServer.h>
#include <LibCore/Notifier.h>
#include <LibCore/Socket.h>
#include <AK/ScopeGuard.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef SOCK_NONBLOCK
#    include <sys/ioctl.h>
#endif

namespace Core {

LocalServer::LocalServer() = default;

LocalServer::~LocalServer()
{
    if (m_fd >= 0)
        ::close(m_fd);
}

ErrorOr<void> LocalServer::take_over_fd(int socket_fd)
{
    if (m_listening || m_fd >= 0)
        return Error::from_string_literal("Core::LocalServer: Can't perform socket takeover when already listening");

    m_fd = socket_fd;
    auto notifier_result = setup_notifier();
    if (notifier_result.is_error()) {
        auto error = notifier_result.release_error();
        (void)::close(m_fd);
        m_fd = -1;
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

    int rc;

#ifdef SOCK_NONBLOCK
    m_fd = socket(AF_LOCAL, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    m_fd = socket(AF_LOCAL, SOCK_STREAM, 0);
#endif
    if (m_fd < 0)
        return Error::from_errno(errno);
    ArmedScopeGuard close_fd { [this] {
        if (m_fd >= 0) {
            (void)::close(m_fd);
            m_fd = -1;
        }
    } };
#ifndef SOCK_NONBLOCK
    int option = 1;
    if (ioctl(m_fd, FIONBIO, &option) < 0)
        return Error::from_errno(errno);
    if (fcntl(m_fd, F_SETFD, FD_CLOEXEC) < 0)
        return Error::from_errno(errno);
#endif
#if !defined(AK_OS_MACOS) && !defined(AK_OS_IOS)
    rc = fchmod(m_fd, 0600);
    if (rc < 0)
        return Error::from_errno(errno);
#endif

    auto socket_address = SocketAddress::local(address);
    auto un_optional = socket_address.to_sockaddr_un();
    if (!un_optional.has_value())
        return Error::from_errno(EINVAL);
    auto un = un_optional.value();
    rc = ::bind(m_fd, (sockaddr const*)&un, sizeof(un));
    if (rc < 0)
        return Error::from_errno(errno);

    rc = ::listen(m_fd, 5);
    if (rc < 0)
        return Error::from_errno(errno);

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
#if !defined(AK_OS_MACOS) && !defined(AK_OS_IOS) && !defined(AK_OS_HAIKU)
    int accepted_fd = ::accept4(m_fd, (sockaddr*)&un, &un_size, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    int accepted_fd = ::accept(m_fd, (sockaddr*)&un, &un_size);
#endif
    if (accepted_fd < 0) {
        return Error::from_syscall("accept"sv, errno);
    }

#if defined(AK_OS_MACOS) || defined(AK_OS_IOS) || defined(AK_OS_HAIKU)
    int option = 1;
    ioctl(m_fd, FIONBIO, &option);
    (void)fcntl(accepted_fd, F_SETFD, FD_CLOEXEC);
#endif

    return LocalSocket::adopt_fd(accepted_fd);
}

}
