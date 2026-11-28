/*
 * Copyright (c) 2018-2020, Andreas Kling <andreas@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibCore/EventLoop.h>
#include <LibCore/Promise.h>
#include <LibCore/System.h>
#include <LibRequests/Request.h>
#include <LibRequests/RequestClient.h>
#if defined(AK_OS_RINOS)
#    include <unistd.h>
#    include <requestserver_upload_body_policy.hpp>
#    include <requestserver_tls_client_certificate_policy.h>
#    include <rinruntime/tls_client_certificate.h>
#endif

namespace Requests {

static void clear_client_certificate_bytes(ByteBuffer& bytes)
{
    volatile u8* data = bytes.data();
    for (size_t index = 0; index < bytes.size(); ++index)
        data[index] = 0;
    bytes.clear();
}

RequestClient::RequestClient(NonnullOwnPtr<IPC::Transport> transport)
    : IPC::ConnectionToServer<RequestClientEndpoint, RequestServerEndpoint>(*this, move(transport))
{
}

RequestClient::~RequestClient() = default;

bool RequestClient::provide_client_certificate(
    URL::URL const& url, u64& connection_generation,
    ByteBuffer& certificate_list, ByteBuffer& signer_capability) const
{
    connection_generation = 0;
    certificate_list = {};
    signer_capability = {};
    if (!m_client_certificate_provider)
        return false;
    bool provided = false;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
#endif
        provided = m_client_certificate_provider(
            url, connection_generation, certificate_list, signer_capability);
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    } catch (...) {
        connection_generation = 0;
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return false;
    }
#endif
    if (!provided)
        clear_client_certificate_bytes(certificate_list);
    if (!provided)
        clear_client_certificate_bytes(signer_capability);
    return provided;
}

void RequestClient::die()
{
    auto requests = move(m_requests);
    auto websockets = move(m_websockets);
    auto pending_cache_size_estimations = move(m_pending_cache_size_estimations);

    /* Finish callbacks may synchronously start or stop another request. Keep
     * those reentrant operations out of the dying owner table. */
    m_requests.clear();
    m_pending_cache_size_estimations.clear();
    for (auto& [id, request] : requests) {
        if (request)
            request->did_finish({}, {}, {}, NetworkError::RequestServerDied);
    }

    m_websockets.clear();
    for (auto& [id, promise] : pending_cache_size_estimations)
        promise->reject(Error::from_string_literal("RequestServer process died"));

    m_streaming_request_bodies.clear();
    m_pending_cache_size_estimations.clear();

    for (auto& [id, websocket] : websockets) {
        auto ready_state = websocket->ready_state();
        websocket->detach_from_client({});
        websocket->set_ready_state(WebSocket::ReadyState::Closed);

        auto error = ready_state == WebSocket::ReadyState::Connecting
            ? WebSocket::Error::CouldNotEstablishConnection
            : WebSocket::Error::ServerClosedSocket;
        websocket->did_error({}, to_underlying(error));
        websocket->did_close({}, to_underlying(::WebSocket::CloseStatusCode::AbnormalClosure), {}, false);
    }

    if (auto request_server_died_callback = move(on_request_server_died)) {
        Core::deferred_invoke([request_server_died_callback = move(request_server_died_callback)]() mutable {
            request_server_died_callback();
        });
    }
}

RefPtr<Request> RequestClient::start_request(ByteString const& method, URL::URL const& url, Optional<HTTP::HeaderList const&> request_headers, ReadonlyBytes request_body, HTTP::CacheMode cache_mode, HTTP::Cookie::IncludeCredentials include_credentials, Core::ProxyData const& proxy_data)
{
    auto request_id = m_next_transfer_id++;
    auto headers = request_headers.map([](auto const& headers) { return headers.headers().span(); }).value_or({});

    auto request = Request::create_from_id({}, *this, request_id);
    m_requests.set(request_id, request);
    /* Publish the client-side owner before dispatch.  A transport may answer
     * synchronously (for example, duplicate/oversized admission), and the
     * completion callback must never race an absent request map entry. */
    IPCProxy::async_start_request(request_id, method, url, headers, request_body, cache_mode, include_credentials, proxy_data);
    return request;
}

RefPtr<Request> RequestClient::start_streaming_request(ByteString const& method, URL::URL const& url, Optional<HTTP::HeaderList const&> request_headers, u64 request_body_length, RequestBodySource source, HTTP::CacheMode cache_mode, HTTP::Cookie::IncludeCredentials include_credentials, Core::ProxyData const& proxy_data)
{
    if (!RinRequestServerUploadPolicy::admission_valid(request_body_length, !!source))
        return nullptr;

    auto request_id = m_next_transfer_id++;
    auto headers = request_headers.map([](auto const& headers) { return headers.headers().span(); }).value_or({});
    m_streaming_request_bodies.set(request_id, StreamingRequestBody { move(source), request_body_length });
    auto request = Request::create_from_id({}, *this, request_id);
    m_requests.set(request_id, request);
    /* The body producer and Request must both be live before RequestServer can
     * issue its first bounded body pull or terminal response. */
    IPCProxy::async_start_streaming_request(request_id, method, url, headers, request_body_length, cache_mode, include_credentials, proxy_data);
    return request;
}

bool RequestClient::stop_request(Badge<Request>, Request& request)
{
    if (!m_requests.contains(request.id()))
        return false;
    auto stopped = IPCProxy::stop_request(request.id());
    /* RequestServer removes a cancelled request without sending the normal
     * request_finished callback. Drop both private ownership records even
     * when the server reports that the request was already absent: the
     * client has already stopped delivery, so retaining its producer would
     * accept a late body pull for a request that no longer exists. */
    m_streaming_request_bodies.remove(request.id());
    m_requests.remove(request.id());
    return stopped;
}

void RequestClient::ensure_connection(URL::URL const& url, RequestServer::CacheLevel cache_level)
{
    auto request_id = m_next_transfer_id++;
    async_ensure_connection(request_id, url, cache_level);
}

bool RequestClient::set_certificate(Badge<Request>, Request& request,
                                    u64 connection_generation,
                                    ByteBuffer certificate_list,
                                    ByteBuffer signer_capability)
{
    if (!m_requests.contains(request.id())) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return false;
    }
    return IPCProxy::set_certificate(request.id(), connection_generation,
                                     move(certificate_list),
                                     move(signer_capability));
}

bool RequestClient::set_websocket_certificate(Badge<WebSocket>, WebSocket& websocket,
                                              u64 connection_generation,
                                              ByteBuffer certificate_list,
                                              ByteBuffer signer_capability)
{
    if (!m_websockets.contains(websocket.id())) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return false;
    }
    return IPCProxy::websocket_set_certificate(
        websocket.id(), connection_generation, move(certificate_list),
        move(signer_capability));
}

NonnullRefPtr<Core::Promise<CacheSizes>> RequestClient::estimate_cache_size_accessed_since(UnixDateTime since)
{
    auto promise = Core::Promise<CacheSizes>::construct();

    auto cache_size_estimation_id = m_next_cache_size_estimation_id++;
    m_pending_cache_size_estimations.set(cache_size_estimation_id, promise);

    async_estimate_cache_size_accessed_since(cache_size_estimation_id, since);

    return promise;
}

void RequestClient::estimated_cache_size(u64 cache_size_estimation_id, CacheSizes sizes)
{
    if (auto promise = m_pending_cache_size_estimations.take(cache_size_estimation_id); promise.has_value())
        (*promise)->resolve(sizes);
}

void RequestClient::request_started(u64 request_id, IPC::File response_file)
{
    auto request = m_requests.get(request_id);
    if (!request.has_value()) {
        warnln("Received response for non-existent request {}", request_id);
        return;
    }

    auto response_fd = response_file.take_fd();
    auto setup_result = request.value()->set_request_fd({}, response_fd);
    if (setup_result.is_error()) {
        dbgln("RequestClient failed to set up response stream {}: {}", request_id, setup_result.error());
        request.value()->did_finish({}, 0, {}, NetworkError::Unknown);
    }
}

Messages::RequestClient::RequestBodyChunkResponse RequestClient::request_body_chunk(u64 request_id, u32 maximum_bytes)
{
    auto body = m_streaming_request_bodies.get(request_id);
    if (!body.has_value() || !RinRequestServerUploadPolicy::chunk_request_valid(maximum_bytes))
        return { ByteBuffer {}, false };

    auto& state = body.value();
    if (state.failed)
        return { ByteBuffer {}, false };
    if (state.eof)
        return { ByteBuffer {}, RinRequestServerUploadPolicy::eof_result_valid(state.delivered, state.expected_length) };

    if (state.expected_length == 0u)
        return { ByteBuffer {}, true };
    if (!state.source) {
        state.failed = true;
        return { ByteBuffer {}, false };
    }

    u8 buffer[RinRequestServerUploadPolicy::max_chunk_bytes];
    auto result = state.source(buffer, maximum_bytes);
    if (result.is_error()) {
        state.failed = true;
        dbgln("RequestClient: streaming request-body source failed: {}", result.error());
        return { ByteBuffer {}, false };
    }

    auto count = result.value();
    if (!RinRequestServerUploadPolicy::chunk_result_valid(state.delivered, state.expected_length,
                                                          maximum_bytes, count)) {
        state.failed = true;
        return { ByteBuffer {}, false };
    }
    if (count == 0u) {
        state.eof = true;
        return { ByteBuffer {}, RinRequestServerUploadPolicy::eof_result_valid(state.delivered, state.expected_length) };
    }

    state.delivered += count;
    auto data = ByteBuffer::copy({ buffer, count });
    if (data.is_error()) {
        state.failed = true;
        return { ByteBuffer {}, false };
    }
    return { data.release_value(), false };
}

void RequestClient::request_finished(u64 request_id, u64 total_size, RequestTimingInfo timing_info, Optional<NetworkError> network_error)
{
    if (RefPtr<Request> request = m_requests.get(request_id).value_or(nullptr)) {
        request->did_finish({}, total_size, timing_info, network_error);
        m_requests.remove(request_id);
    }
    m_streaming_request_bodies.remove(request_id);
}

void RequestClient::headers_became_available(u64 request_id, Vector<HTTP::Header> response_headers, Optional<u32> status_code, Optional<String> reason_phrase)
{
    if (auto request = m_requests.get(request_id); request.has_value())
        (*request)->did_receive_headers({}, HTTP::HeaderList::create(move(response_headers)), status_code, reason_phrase);
    else
        warnln("Received headers for non-existent request {}", request_id);
}

void RequestClient::retrieve_http_cookie(int client_id, u64 request_id, URL::URL url,
                                         ByteString cookie_context, ByteString method)
{
    String cookie;

    if (on_retrieve_http_cookie)
        cookie = on_retrieve_http_cookie(client_id, url, cookie_context, method);

    async_retrieved_http_cookie(client_id, request_id, cookie);
}

void RequestClient::request_server_client_closed(int client_id)
{
    if (on_request_server_client_closed)
        on_request_server_client_closed(client_id);

    // The Browser callback removes any owner association before acknowledging
    // this ID for reuse by RequestServer.
    async_release_client_id(client_id);
}

void RequestClient::certificate_requested(u64 request_id)
{
    if (auto request = m_requests.get(request_id); request.has_value())
        (*request)->did_request_certificates({});
}

Messages::RequestClient::RequestClientCertificateResponse
RequestClient::request_client_certificate(
    u64 request_id, URL::URL url, ByteBuffer signature_algorithms,
    ByteBuffer signature_algorithms_cert, ByteBuffer certificate_authorities)
{
#if !defined(AK_OS_RINOS)
    (void)request_id;
    (void)url;
    (void)signature_algorithms;
    (void)signature_algorithms_cert;
    (void)certificate_authorities;
    return { 0u, 0u, {}, {}, false };
#else
    u64 connection_generation = 0;
    u16 signature_scheme = 0u;
    ByteBuffer certificate_list;
    ByteBuffer signer_capability;
    constexpr size_t capability_size = 32u;

    const bool request_live = m_requests.contains(request_id) ||
                              m_websockets.contains(request_id);
    const bool constraints_valid =
        rin_requestserver_tls_client_certificate_constraints_valid(
            signature_algorithms.data(), signature_algorithms.size(),
            signature_algorithms_cert.data(),
            signature_algorithms_cert.size(), certificate_authorities.data(),
            certificate_authorities.size());
    bool provided = false;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
#endif
        provided = request_live && constraints_valid &&
            m_client_certificate_request_provider &&
            m_client_certificate_request_provider(
                request_id, url, signature_algorithms.bytes(),
                signature_algorithms_cert.bytes(),
                certificate_authorities.bytes(), connection_generation,
                signature_scheme, certificate_list, signer_capability);
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    } catch (...) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return { 0u, 0u, {}, {}, false };
    }
#endif
    if (!m_requests.contains(request_id) && !m_websockets.contains(request_id)) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return { 0u, 0u, {}, {}, false };
    }
    if (!provided ||
        connection_generation == 0u || certificate_list.is_empty() ||
        certificate_list.size() > 16u * 1024u ||
        signer_capability.size() != capability_size ||
        !rin_requestserver_tls_signature_scheme_offered(
            signature_algorithms.data(), signature_algorithms.size(),
            signature_scheme)) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return { 0u, 0u, {}, {}, false };
    }

    bool capability_nonzero = false;
    for (auto byte : signer_capability.bytes())
        capability_nonzero |= byte != 0u;
    if (!capability_nonzero) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return { 0u, 0u, {}, {}, false };
    }

#if defined(AK_OS_RINOS)
    RinRuntimeTlsClientCertificateRequestV1 request {
        sizeof(request),
        RINRUNTIME_TLS_CLIENT_CERTIFICATE_VERSION,
        request_id,
        connection_generation,
        certificate_list.data(),
        static_cast<uint32_t>(certificate_list.size()),
        signer_capability.data(),
        static_cast<uint32_t>(signer_capability.size()),
    };
    if (!rinruntime_tls_client_certificate_request_valid(&request)) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return { 0u, 0u, {}, {}, false };
    }
#endif

    return { connection_generation, signature_scheme,
        move(certificate_list), move(signer_capability), true };
#endif
}

Messages::RequestClient::SignClientCertificateResponse
RequestClient::sign_client_certificate(u64 request_id,
                                        u64 connection_generation,
                                        ByteBuffer signer_capability,
                                        u16 signature_scheme,
                                        ByteBuffer message)
{
    constexpr size_t capability_size = 32u;
    constexpr size_t max_message_size = 16u * 1024u;
    constexpr size_t max_signature_size = 512u;
    if ((!m_requests.contains(request_id) && !m_websockets.contains(request_id)) ||
        !m_client_certificate_signer || connection_generation == 0u ||
        signer_capability.size() != capability_size || message.is_empty() ||
        message.size() > max_message_size) {
        clear_client_certificate_bytes(signer_capability);
        return { {}, false };
    }

    bool capability_nonzero = false;
    for (auto byte : signer_capability.bytes())
        capability_nonzero |= byte != 0u;
    if (!capability_nonzero) {
        clear_client_certificate_bytes(signer_capability);
        return { {}, false };
    }

    ByteBuffer signature;
    bool signed_ok = false;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
#endif
        signed_ok = m_client_certificate_signer(
            request_id, connection_generation, signer_capability.bytes(),
            signature_scheme, message.bytes(), signature);
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    } catch (...) {
        clear_client_certificate_bytes(signer_capability);
        clear_client_certificate_bytes(signature);
        return { {}, false };
    }
#endif
    const bool owner_still_live = m_requests.contains(request_id) ||
        m_websockets.contains(request_id);
    clear_client_certificate_bytes(signer_capability);
    if (!owner_still_live || !signed_ok || signature.is_empty() ||
        signature.size() > max_signature_size) {
        clear_client_certificate_bytes(signature);
        return { {}, false };
    }
    return { move(signature), true };
}

RefPtr<WebSocket> RequestClient::websocket_connect(URL::URL const& url, ByteString const& origin, Vector<ByteString> const& protocols, Vector<ByteString> const& extensions, HTTP::HeaderList const& request_headers)
{
    auto websocket_id = m_next_transfer_id++;
    auto connection = WebSocket::create_from_id({}, *this, websocket_id, url);
    m_websockets.set(websocket_id, connection);
    /* Keep connection ownership visible before an authenticated endpoint can
     * report connected/error/closed for this transfer. */
    IPCProxy::async_websocket_connect(websocket_id, url, origin, protocols, extensions, request_headers.headers());
    return connection;
}

void RequestClient::websocket_connected(u64 websocket_id)
{
    if (auto connection = m_websockets.get(websocket_id); connection.has_value())
        (*connection)->did_open({});
}

void RequestClient::websocket_received(u64 websocket_id, bool is_text, ByteBuffer data)
{
    if (auto connection = m_websockets.get(websocket_id); connection.has_value())
        (*connection)->did_receive({}, move(data), is_text);
}

void RequestClient::websocket_errored(u64 websocket_id, i32 message)
{
    if (auto connection = m_websockets.get(websocket_id); connection.has_value())
        (*connection)->did_error({}, message);
}

void RequestClient::websocket_closed(u64 websocket_id, u16 code, ByteString reason, bool clean)
{
    if (auto connection = m_websockets.take(websocket_id); connection.has_value()) {
        (*connection)->set_ready_state(WebSocket::ReadyState::Closed);
        (*connection)->did_close({}, code, move(reason), clean);
    }
}

void RequestClient::websocket_ready_state_changed(u64 websocket_id, u32 ready_state)
{
    VERIFY(ready_state <= static_cast<u32>(WebSocket::ReadyState::Closed));

    if (auto connection = m_websockets.get(websocket_id); connection.has_value())
        (*connection)->set_ready_state(static_cast<WebSocket::ReadyState>(ready_state));
}

void RequestClient::websocket_subprotocol(u64 websocket_id, ByteString subprotocol)
{
    if (auto connection = m_websockets.get(websocket_id); connection.has_value()) {
        (*connection)->set_subprotocol_in_use(move(subprotocol));
    }
}

void RequestClient::websocket_certificate_requested(u64 websocket_id)
{
    if (auto connection = m_websockets.get(websocket_id); connection.has_value())
        (*connection)->did_request_certificates({});
}

}
