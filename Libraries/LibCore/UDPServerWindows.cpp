/*
 * Copyright (c) 2025, ayeteadoe <ayeteadoe@gmail.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/IPv4Address.h>
#include <AK/Diagnostics.h>
#include <AK/Types.h>
#include <LibCore/Notifier.h>
#include <LibCore/Socket.h>
#include <LibCore/System.h>
#include <LibCore/UDPServer.h>

#include <AK/Windows.h>
#include <errno.h>

namespace Core {

UDPServer::UDPServer()
{
    m_fd = MUST(Core::System::socket(AF_INET, SOCK_DGRAM, 0));
    int option = 1;
    MUST(Core::System::ioctl(m_fd, FIONBIO, &option));
    auto const ret = SetHandleInformation(to_handle(m_fd), HANDLE_FLAG_INHERIT, 0);
    VERIFY(ret != 0);
}

UDPServer::~UDPServer()
{
    if (m_fd >= 0)
        MUST(Core::System::close(m_fd));
}

bool UDPServer::bind(IPv4Address const& address, u16 port)
{
    auto result = try_bind(address, port);
    if (result.is_error())
        dbgln("UDPServer::bind failed: {}", result.error());
    return !result.is_error();
}

ErrorOr<void> UDPServer::try_bind(IPv4Address const& address, u16 port)
{
    if (m_bound)
        return Error::from_errno(EADDRINUSE);

    auto socket_address = SocketAddress(address, port);
    auto in = socket_address.to_sockaddr_in();
    auto bind_result = Core::System::bind(m_fd, (sockaddr const*)&in, sizeof(in));
    if (bind_result.is_error())
        return bind_result.release_error();

    auto notifier_result = Notifier::try_create(m_fd, Notifier::Type::Read);
    if (notifier_result.is_error()) {
        auto error = notifier_result.release_error();
        auto close_result = Core::System::close(m_fd);
        if (!close_result.is_error())
            m_fd = -1;
        else {
            m_bound = true;
            dbgln("UDPServer could not close its socket after notifier registration failed: {}", close_result.error());
        }
        return error;
    }
    m_notifier = notifier_result.release_value();
    m_notifier->on_activation = [this] {
        if (on_ready_to_receive)
            on_ready_to_receive();
    };
    m_bound = true;
    return {};
}

ErrorOr<ByteBuffer> UDPServer::receive(size_t size, sockaddr_in& in)
{
    auto buf = TRY(ByteBuffer::create_uninitialized(size));
    socklen_t in_len = sizeof(in);
    auto bytes_received = TRY(Core::System::recvfrom(m_fd, buf, 0, (sockaddr*)&in, &in_len));
    buf.resize(bytes_received);
    return buf;
}

ErrorOr<ByteBuffer> UDPServer::receive(size_t size)
{
    struct sockaddr_in saddr;
    return receive(size, saddr);
}

ErrorOr<size_t> UDPServer::send(ReadonlyBytes buffer, sockaddr_in const& to)
{
    socklen_t to_len = sizeof(to);
    return Core::System::sendto(m_fd, buffer, 0, (sockaddr const*)&to, to_len);
}

Optional<IPv4Address> UDPServer::local_address() const
{
    if (m_fd == -1)
        return {};

    sockaddr_in address;
    socklen_t len = sizeof(address);
    if (Core::System::getsockname(m_fd, (sockaddr*)&address, &len).is_error())
        return {};

    return IPv4Address(address.sin_addr.s_addr);
}

Optional<u16> UDPServer::local_port() const
{
    if (m_fd == -1)
        return {};

    sockaddr_in address;
    socklen_t len = sizeof(address);
    if (Core::System::getsockname(m_fd, (sockaddr*)&address, &len).is_error())
        return {};

    return ntohs(address.sin_port);
}

}
