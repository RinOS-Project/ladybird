/*
 * Copyright (c) 2018-2020, Andreas Kling <andreas@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibCore/File.h>
#include <LibCore/System.h>
#include <LibRequests/Request.h>
#include <LibRequests/RequestClient.h>

namespace Requests {

static void clear_client_certificate_bytes(ByteBuffer& bytes)
{
    volatile u8* data = bytes.data();
    for (size_t index = 0; index < bytes.size(); ++index)
        data[index] = 0;
    bytes.clear();
}

ErrorOr<NonnullOwnPtr<ReadStream>> ReadStream::create(int reader_fd)
{
#if defined(AK_OS_WINDOWS)
    auto local_socket = TRY(Core::LocalSocket::adopt_fd(reader_fd));
    auto notifier = local_socket->notifier();
    VERIFY(notifier);
    return adopt_own(*new ReadStream(move(local_socket), notifier.release_nonnull()));
#else
    auto file = TRY(Core::File::adopt_fd(reader_fd, Core::File::OpenMode::Read));
    auto notifier = TRY(Core::Notifier::try_create(reader_fd, Core::Notifier::Type::Read));
    return adopt_own(*new ReadStream(move(file), notifier.release_value()));
#endif
}

Request::Request(RequestClient& client, u64 request_id)
    : m_client(client)
    , m_request_id(request_id)
{
}

bool Request::stop()
{
    m_was_stopped = true;
    on_headers_received = nullptr;
    on_finish = nullptr;
    on_certificate_requested = nullptr;

    if (!m_internal_stream_data && m_fd >= 0) {
        auto close_result = Core::System::close(m_fd);
        if (close_result.is_error())
            dbgln("Request failed to close a response descriptor after stop: {}", close_result.error());
    }
    m_fd = -1;
    m_internal_buffered_data = nullptr;
    m_internal_stream_data = nullptr;
    m_mode = Mode::Unknown;

    return m_client->stop_request({}, *this);
}

ErrorOr<void> Request::set_request_fd(Badge<Requests::RequestClient>, int fd)
{
    // The descriptor can arrive before the user configures its response
    // callbacks. Keep it until the stream is set up; if the request was
    // already stopped, release the IPC-owned descriptor immediately.
    if (!m_internal_stream_data) {
        if (m_was_stopped) {
            auto close_result = Core::System::close(fd);
            if (close_result.is_error())
                dbgln("Request failed to close a response descriptor after stop: {}", close_result.error());
            return {};
        }
        m_fd = fd;
        return {};
    }

    VERIFY(m_fd == -1);
    m_fd = fd;

    auto read_stream_result = ReadStream::create(fd);
    if (read_stream_result.is_error()) {
        m_fd = -1;
        return read_stream_result.release_error();
    }
    auto read_stream = read_stream_result.release_value();
    auto notifier = read_stream->notifier();
    if (m_internal_stream_data->receiving_paused) {
        auto disable_result = notifier->try_set_enabled(false);
        if (disable_result.is_error()) {
            m_fd = -1;
            return disable_result.release_error();
        }
    }
    notifier->on_activation = move(m_internal_stream_data->on_read_available);
    m_fd = fd;
    m_internal_stream_data->read_notifier = notifier;
    m_internal_stream_data->read_stream = move(read_stream);
    return {};
}

void Request::set_buffered_request_finished_callback(BufferedRequestFinished on_buffered_request_finished)
{
    VERIFY(m_mode == Mode::Unknown);
    m_mode = Mode::Buffered;

    m_internal_buffered_data = make<InternalBufferedData>();

    on_headers_received = [this](auto headers, auto response_code, auto const& reason_phrase) {
        m_internal_buffered_data->response_headers = move(headers);
        m_internal_buffered_data->response_code = move(response_code);
        m_internal_buffered_data->reason_phrase = reason_phrase;
    };

    on_finish = [this, on_buffered_request_finished = move(on_buffered_request_finished)](auto total_size, auto& timing_info, auto network_error) {
        auto const finish_with_failure = [&](u64 reported_total_size, Optional<NetworkError> reported_error) {
            if (!reported_error.has_value())
                reported_error = NetworkError::Unknown;
            on_buffered_request_finished(
                reported_total_size,
                timing_info,
                reported_error,
                m_internal_buffered_data->response_headers,
                m_internal_buffered_data->response_code,
                m_internal_buffered_data->reason_phrase,
                {});
        };

        if (m_internal_buffered_data->payload_failed) {
            finish_with_failure(0, network_error);
            return;
        }

        auto output_buffer = ByteBuffer::create_uninitialized(m_internal_buffered_data->payload_stream.used_buffer_size());
        if (output_buffer.is_error()) {
            finish_with_failure(0, network_error);
            return;
        }
        auto payload = output_buffer.release_value();
        if (auto result = m_internal_buffered_data->payload_stream.read_until_filled(payload); result.is_error()) {
            finish_with_failure(0, network_error);
            return;
        }

        on_buffered_request_finished(
            total_size,
            timing_info,
            network_error,
            m_internal_buffered_data->response_headers,
            m_internal_buffered_data->response_code,
            m_internal_buffered_data->reason_phrase,
            payload);
    };

    set_up_internal_stream_data([this](auto read_bytes) {
        if (m_internal_buffered_data->payload_failed)
            return;
        if (auto result = m_internal_buffered_data->payload_stream.write_until_depleted(read_bytes); result.is_error())
            m_internal_buffered_data->payload_failed = true;
    });
}

void Request::set_unbuffered_request_callbacks(HeadersReceived on_headers_received, DataReceived on_data_received, RequestFinished on_finish)
{
    VERIFY(m_mode == Mode::Unknown);
    m_mode = Mode::Unbuffered;

    this->on_headers_received = move(on_headers_received);
    this->on_finish = move(on_finish);

    set_up_internal_stream_data(move(on_data_received));
}

bool Request::pause_receiving()
{
    if (m_mode != Mode::Unbuffered || !m_internal_stream_data ||
        m_internal_stream_data->receiving_paused)
        return false;
    if (m_internal_stream_data->read_notifier) {
        auto result = m_internal_stream_data->read_notifier->try_set_enabled(false);
        if (result.is_error()) {
            dbgln("Request failed to pause its response stream: {}", result.error());
            return false;
        }
    }
    m_internal_stream_data->receiving_paused = true;
    return true;
}

bool Request::resume_receiving()
{
    if (m_mode != Mode::Unbuffered || !m_internal_stream_data ||
        !m_internal_stream_data->receiving_paused)
        return false;
    if (m_internal_stream_data->read_notifier) {
        auto result = m_internal_stream_data->read_notifier->try_set_enabled(true);
        if (result.is_error()) {
            dbgln("Request failed to resume its response stream: {}", result.error());
            return false;
        }
    }
    m_internal_stream_data->receiving_paused = false;
    return true;
}

void Request::did_finish(Badge<RequestClient>, u64 total_size, RequestTimingInfo const& timing_info, Optional<NetworkError> const& network_error)
{
    if (on_finish)
        on_finish(total_size, timing_info, network_error);
}

void Request::did_receive_headers(Badge<RequestClient>, NonnullRefPtr<HTTP::HeaderList> response_headers, Optional<u32> response_code, Optional<String> const& reason_phrase)
{
    if (on_headers_received)
        on_headers_received(move(response_headers), response_code, reason_phrase);
}

void Request::did_request_certificates(Badge<RequestClient>)
{
    if (!on_certificate_requested)
        return;

    CertificateAndSignerCapability result;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
#endif
        result = on_certificate_requested();
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    } catch (...) {
        dbgln("Request: certificate callback threw");
        return;
    }
#endif

    if (!m_client) {
        clear_client_certificate_bytes(result.certificate_list);
        clear_client_certificate_bytes(result.signer_capability);
        return;
    }

    if (!m_client->set_certificate({}, *this, result.connection_generation,
                                   move(result.certificate_list),
                                   move(result.signer_capability))) {
        dbgln("Request: set_certificate failed");
    }
}

void Request::set_up_internal_stream_data(DataReceived on_data_available)
{
    VERIFY(!m_internal_stream_data);

    m_internal_stream_data = make<InternalStreamData>();

    auto user_on_finish = move(on_finish);
    on_finish = [this](auto total_size, auto const& timing_info, auto network_error) {
        // If the request was stopped while this IPC was in-flight, just bail.
        if (!m_internal_stream_data)
            return;

        m_internal_stream_data->total_size = total_size;
        m_internal_stream_data->network_error = network_error;
        m_internal_stream_data->timing_info = timing_info;
        m_internal_stream_data->request_done = true;
        m_internal_stream_data->on_finish();
    };

    m_internal_stream_data->on_finish = [this, user_on_finish = move(user_on_finish)]() {
        // If the request was stopped while this IPC was in-flight, just bail.
        if (!m_internal_stream_data)
            return;

        if (!m_internal_stream_data->user_finish_called && (!m_internal_stream_data->read_stream || m_internal_stream_data->read_stream->is_eof())) {
            m_internal_stream_data->user_finish_called = true;
            user_on_finish(m_internal_stream_data->total_size, m_internal_stream_data->timing_info, m_internal_stream_data->network_error);
        }
    };

    m_internal_stream_data->on_read_available = [this, on_data_available = move(on_data_available)]() {
        static constexpr size_t buffer_size = 256 * KiB;
        static char buffer[buffer_size];

        // If the request was stopped while this IPC was in-flight, just bail.
        if (!m_internal_stream_data || m_internal_stream_data->receiving_paused)
            return;

        do {
            auto result = m_internal_stream_data->read_stream->read_some({ buffer, buffer_size });
            if (result.is_error() && (!result.error().is_errno() || (result.error().code() != EINTR && result.error().code() != EAGAIN && result.error().code() != EWOULDBLOCK))) {
                dbgln("Request failed while reading its response stream: {}", result.error());
                m_internal_stream_data->network_error = NetworkError::Unknown;
                m_internal_stream_data->request_done = true;
                m_internal_stream_data->read_notifier->close();
                m_internal_stream_data->read_stream = nullptr;
                m_fd = -1;
                break;
            }
            if (result.is_error() && result.error().code() != EINTR)
                break;
            if (result.is_error())
                continue;

            auto read_bytes = result.release_value();
            if (read_bytes.is_empty())
                break;

            on_data_available(read_bytes);
            /* The consumer may stop the request or synchronously pause it
             * from its callback. Do not dereference replaced stream state or
             * drain beyond the consumer's bounded handoff. */
            if (!m_internal_stream_data ||
                m_internal_stream_data->receiving_paused)
                return;
        } while (true);

        if (!m_internal_stream_data)
            return;

        if (m_internal_stream_data->read_stream && m_internal_stream_data->read_stream->is_eof())
            m_internal_stream_data->read_notifier->close();

        if (m_internal_stream_data->request_done)
            m_internal_stream_data->on_finish();
    };

    if (fd() != -1) {
        auto read_stream_result = ReadStream::create(fd());
        if (read_stream_result.is_error()) {
            dbgln("Request failed to set up its response stream: {}", read_stream_result.error());
            m_fd = -1;
            m_internal_stream_data->network_error = NetworkError::Unknown;
            m_internal_stream_data->request_done = true;
            m_internal_stream_data->on_finish();
            return;
        }
        auto read_stream = read_stream_result.release_value();
        auto notifier = read_stream->notifier();
        if (m_internal_stream_data->receiving_paused) {
            auto disable_result = notifier->try_set_enabled(false);
            if (disable_result.is_error()) {
                dbgln("Request failed to pause its response stream: {}", disable_result.error());
                m_fd = -1;
                m_internal_stream_data->network_error = NetworkError::Unknown;
                m_internal_stream_data->request_done = true;
                m_internal_stream_data->on_finish();
                return;
            }
        }
        notifier->on_activation = move(m_internal_stream_data->on_read_available);
        m_internal_stream_data->read_notifier = notifier;
        m_internal_stream_data->read_stream = move(read_stream);
    }
}

Request::InternalBufferedData::InternalBufferedData()
    : response_headers(HTTP::HeaderList::create())
{
}

}
