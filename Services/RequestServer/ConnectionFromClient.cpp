/*
 * Copyright (c) 2018-2024, Andreas Kling <andreas@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/HashTable.h>
#include <AK/IDAllocator.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/WeakPtr.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Proxy.h>
#include <LibCore/Socket.h>
#include <LibCore/StandardPaths.h>
#include <LibCore/System.h>
#include <LibHTTP/Cache/DiskCache.h>
#include <LibIPC/TransportHandle.h>
#include <LibRequests/WebSocket.h>
#include <LibWebSocket/ConnectionInfo.h>
#include <LibWebSocket/Message.h>
#if defined(AK_OS_RINOS)
#    include <LibWebSocket/Impl/WebSocketImplSerenity.h>
#else
#    include <RequestServer/CURL.h>
#    include <RequestServer/WebSocketImplCurl.h>
#endif
#include <RequestServer/ConnectionFromClient.h>
#include <RequestServer/Request.h>
#include <RequestServer/Resolver.h>
#if defined(AK_OS_RINOS)
#    include <requestserver_tls_client_certificate_policy.h>
#endif

namespace RequestServer {

static ConnectionFromClient* g_primary_connection = nullptr;
static IDAllocator s_client_ids;
static HashTable<int> s_pending_client_id_releases;
static ConnectionFromClient::ClientCertificateOwner g_client_certificate_owner = nullptr;
static void* g_client_certificate_owner_context = nullptr;

static void clear_client_certificate_bytes(ByteBuffer& bytes)
{
    volatile u8* data = bytes.data();
    for (size_t index = 0; index < bytes.size(); ++index)
        data[index] = 0;
    bytes.clear();
}

static void clear_client_certificate_signature_output(Bytes output)
{
    constexpr size_t max_signature_size = 512u;
    if (output.is_empty())
        return;
    auto size = output.size() < max_signature_size ? output.size() : max_signature_size;
    volatile u8* bytes = output.data();
    for (size_t index = 0; index < size; ++index)
        bytes[index] = 0;
}

ConnectionFromClient::ConnectionFromClient(NonnullOwnPtr<IPC::Transport> transport, IsPrimaryConnection is_primary_connection, ConnectionMap& connections, Optional<HTTP::DiskCache&> disk_cache)
    : IPC::ConnectionFromClient<RequestClientEndpoint, RequestServerEndpoint>(*this, move(transport), s_client_ids.allocate())
    , m_connections(connections)
    , m_disk_cache(disk_cache)
#if !defined(AK_OS_RINOS)
    , m_curl_multi(curl_multi_init())
#endif
    , m_resolver(Resolver::default_resolver())
    , m_alt_svc_cache_path(ByteString::formatted("{}/Ladybird/alt-svc-cache.txt", Core::StandardPaths::cache_directory()))
{
    if (is_primary_connection == IsPrimaryConnection::Yes) {
        VERIFY(g_primary_connection == nullptr);
        g_primary_connection = this;
    }

    m_connections.set(client_id(), *this);

#if !defined(AK_OS_RINOS)
    auto set_option = [this](auto option, auto value) {
        auto result = curl_multi_setopt(m_curl_multi, option, value);
        VERIFY(result == CURLM_OK);
    };
    set_option(CURLMOPT_SOCKETFUNCTION, &on_socket_callback);
    set_option(CURLMOPT_SOCKETDATA, this);
    set_option(CURLMOPT_TIMERFUNCTION, &on_timeout_callback);
    set_option(CURLMOPT_TIMERDATA, this);

    m_timer = Core::Timer::create_single_shot(0, [this] {
        auto result = curl_multi_socket_action(m_curl_multi, CURL_SOCKET_TIMEOUT, 0, nullptr);
        VERIFY(result == CURLM_OK);
        check_active_requests();
    });
#endif
}

ConnectionFromClient::~ConnectionFromClient()
{
    m_active_requests.clear();
    m_active_revalidation_requests.clear();
    m_pending_websockets.clear();
    m_websockets.clear();
    clear_all_websocket_client_certificates();

#if !defined(AK_OS_RINOS)
    curl_multi_cleanup(m_curl_multi);
    m_curl_multi = nullptr;
#endif
}

Optional<ConnectionFromClient&> ConnectionFromClient::primary_connection()
{
    if (g_primary_connection)
        return *g_primary_connection;
    return {};
}

bool ConnectionFromClient::set_client_certificate_owner(
    ClientCertificateOwner owner, void* context)
{
    if (owner == nullptr || context == nullptr) {
        if (owner != nullptr || context != nullptr)
            return false;
        g_client_certificate_owner = nullptr;
        g_client_certificate_owner_context = nullptr;
        return true;
    }
    if (g_client_certificate_owner != nullptr ||
        g_client_certificate_owner_context != nullptr)
        return g_client_certificate_owner == owner &&
            g_client_certificate_owner_context == context;
    g_client_certificate_owner = owner;
    g_client_certificate_owner_context = context;
    return true;
}

#if defined(AK_OS_RINOS)
bool ConnectionFromClient::request_client_certificate(
    u64 request_id, URL::URL const& url,
    const rintls_client_certificate_request& request,
    u64& connection_generation, u16& signature_scheme,
    ByteBuffer& certificate_list, ByteBuffer& signer_capability)
{
    connection_generation = 0u;
    signature_scheme = 0u;
    certificate_list = {};
    signer_capability = {};

    if (request.struct_size < sizeof(request) ||
        request.version != RINTLS_CLIENT_CERTIFICATE_REQUEST_VERSION ||
        request.reserved != 0u ||
        !rin_requestserver_tls_client_certificate_constraints_valid(
            request.signature_algorithms,
            request.signature_algorithms_size,
            request.signature_algorithms_cert,
            request.signature_algorithms_cert_size,
            request.certificate_authorities,
            request.certificate_authorities_size))
        return false;

    auto signature_algorithms = ByteBuffer::copy(
        request.signature_algorithms, request.signature_algorithms_size);
    if (signature_algorithms.is_error())
        return false;
    ByteBuffer signature_algorithms_cert_bytes;
    if (request.signature_algorithms_cert_size != 0u) {
        auto copied_signature_algorithms_cert = ByteBuffer::copy(
            request.signature_algorithms_cert,
            request.signature_algorithms_cert_size);
        if (copied_signature_algorithms_cert.is_error())
            return false;
        signature_algorithms_cert_bytes =
            copied_signature_algorithms_cert.release_value();
    }
    ByteBuffer certificate_authorities;
    if (request.certificate_authorities_size != 0u) {
        auto copied_authorities = ByteBuffer::copy(
            request.certificate_authorities,
            request.certificate_authorities_size);
        if (copied_authorities.is_error())
            return false;
        certificate_authorities = copied_authorities.release_value();
    }

    auto response = send_sync<Messages::RequestClient::RequestClientCertificate>(
        request_id, url, signature_algorithms.release_value(),
        move(signature_algorithms_cert_bytes),
        move(certificate_authorities));
    if (!response->provided()) {
        auto rejected_certificate_list = response->take_certificate_list();
        auto rejected_capability = response->take_signer_capability();
        clear_client_certificate_bytes(rejected_certificate_list);
        clear_client_certificate_bytes(rejected_capability);
        return false;
    }

    connection_generation = response->connection_generation();
    signature_scheme = response->signature_scheme();
    certificate_list = response->take_certificate_list();
    signer_capability = response->take_signer_capability();
    if (connection_generation == 0u || certificate_list.is_empty() ||
        signer_capability.size() != 32u ||
        !rin_requestserver_tls_signature_scheme_offered(
            request.signature_algorithms,
            request.signature_algorithms_size, signature_scheme)) {
        connection_generation = 0u;
        signature_scheme = 0u;
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return false;
    }
    return true;
}
#endif

#if defined(AK_OS_RINOS)
int ConnectionFromClient::websocket_client_certificate_provider(
    rintls_ctx* tls_context, void* opaque)
{
    auto* connection = static_cast<ConnectionFromClient*>(opaque);
    if (connection == nullptr)
        return RINTLS_ERR_MEMORY;
    return connection->provide_websocket_client_certificate(tls_context);
}

int ConnectionFromClient::provide_websocket_client_certificate(rintls_ctx* tls_context)
{
    if (tls_context == nullptr || m_active_websocket_id == 0u ||
        !m_active_websocket_url.has_value())
        return RINTLS_ERR_CERTIFICATE;

    rintls_client_certificate_request request {
        sizeof(request),
        0u,
        nullptr,
        0u,
        nullptr,
        0u,
        nullptr,
        0u,
        0u,
        0u,
    };
    if (rintls_get_client_certificate_request(tls_context, &request) != RINTLS_OK)
        return RINTLS_ERR_CERTIFICATE;

    u64 connection_generation = 0u;
    u16 signature_scheme = 0u;
    ByteBuffer certificate_list;
    ByteBuffer signer_capability;
    if (!request_client_certificate(
            m_active_websocket_id, *m_active_websocket_url, request,
            connection_generation, signature_scheme, certificate_list,
            signer_capability))
        return RINTLS_ERR_CERTIFICATE;

    if (m_websocket_certificate_requests.contains(connection_generation)) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return RINTLS_ERR_CERTIFICATE;
    }

    if (rintls_set_client_certificate_for_scheme(
            tls_context, certificate_list.data(), certificate_list.size(),
            &ConnectionFromClient::websocket_client_certificate_sign, this,
            signature_scheme) != RINTLS_OK) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        return RINTLS_ERR_CERTIFICATE;
    }

    m_websocket_certificate_requests.set(
        connection_generation, m_active_websocket_id);
    m_websocket_certificate_capabilities.set(
        connection_generation, move(signer_capability));
    m_active_websocket_certificate_generation = connection_generation;
    return RINTLS_OK;
}

int ConnectionFromClient::websocket_client_certificate_sign(
    void* opaque, u16 signature_scheme, const u8* message,
    rin_size_t message_length, u8* signature, rin_size_t signature_capacity,
    rin_size_t* signature_length)
{
    auto* connection = static_cast<ConnectionFromClient*>(opaque);
    if (connection == nullptr)
        return -1;

    /* RinTLS supplies the signer opaque but not the application request ID.
     * WebSocket TLS handshakes are synchronous on this connection's event-loop
     * turn, so the active generation is an unambiguous bounded dispatch key. */
    if (connection->m_active_websocket_certificate_generation == 0u)
        return -1;
    return connection->sign_websocket_client_certificate(
        connection->m_active_websocket_certificate_generation,
        signature_scheme, message, message_length, signature,
        signature_capacity, signature_length);
}

int ConnectionFromClient::sign_websocket_client_certificate(
    u64 connection_generation, u16 signature_scheme, const u8* message,
    rin_size_t message_length, u8* signature, rin_size_t signature_capacity,
    rin_size_t* signature_length)
{
    auto request = m_websocket_certificate_requests.get(connection_generation);
    auto capability = m_websocket_certificate_capabilities.get(connection_generation);
    if (!request.has_value() || !capability.has_value()) {
        if (capability.has_value()) {
            clear_client_certificate_bytes(capability.value());
            m_websocket_certificate_capabilities.remove(connection_generation);
        }
        m_websocket_certificate_requests.remove(connection_generation);
        return -1;
    }
    if (signature_length == nullptr) {
        clear_websocket_client_certificate(request.value());
        return -1;
    }
    const int result = sign_client_certificate(
        request.value(), connection_generation, capability->bytes(),
        signature_scheme, ReadonlyBytes { message, message_length },
        Bytes { signature, signature_capacity },
        *signature_length);
    clear_websocket_client_certificate(request.value());
    return result;
}

#endif

void ConnectionFromClient::clear_websocket_client_certificate(u64 websocket_id)
{
    Vector<u64> generations;
    for (auto const& [generation, request_id] : m_websocket_certificate_requests) {
        if (request_id == websocket_id)
            generations.append(generation);
    }
    for (auto generation : generations) {
        m_websocket_certificate_requests.remove(generation);
        if (auto capability = m_websocket_certificate_capabilities.get(generation);
            capability.has_value())
            clear_client_certificate_bytes(capability.value());
        m_websocket_certificate_capabilities.remove(generation);
    }
    if (m_active_websocket_certificate_generation != 0u &&
        !m_websocket_certificate_requests.contains(
            m_active_websocket_certificate_generation))
        m_active_websocket_certificate_generation = 0u;
}

void ConnectionFromClient::clear_all_websocket_client_certificates()
{
    for (auto& [generation, capability] : m_websocket_certificate_capabilities) {
        (void)generation;
        clear_client_certificate_bytes(capability);
    }
    m_websocket_certificate_capabilities.clear();
    m_websocket_certificate_requests.clear();
    m_active_websocket_certificate_generation = 0u;
}

int ConnectionFromClient::sign_client_certificate(
    u64 request_id, u64 connection_generation,
    ReadonlyBytes signer_capability, u16 signature_scheme,
    ReadonlyBytes message, Bytes signature, size_t& signature_size)
{
    constexpr size_t capability_size = 32u;
    constexpr size_t max_message_size = 16u * 1024u;
    constexpr size_t max_signature_size = 512u;
    signature_size = 0u;
    if (request_id == 0u || connection_generation == 0u ||
        signer_capability.size() != capability_size || message.is_empty() ||
        message.size() > max_message_size || signature.is_empty() ||
        signature.size() > max_signature_size) {
        clear_client_certificate_signature_output(signature);
        return -1;
    }

    auto capability_copy = ByteBuffer::copy(signer_capability);
    if (capability_copy.is_error()) {
        clear_client_certificate_signature_output(signature);
        return -1;
    }
    auto message_copy = ByteBuffer::copy(message);
    if (message_copy.is_error()) {
        auto temporary_capability = capability_copy.release_value();
        clear_client_certificate_bytes(temporary_capability);
        clear_client_certificate_signature_output(signature);
        return -1;
    }

    auto response = send_sync<Messages::RequestClient::SignClientCertificate>(
        request_id, connection_generation, capability_copy.release_value(),
        signature_scheme, message_copy.release_value());
    auto result = response->take_signature();
    if (!response->success()) {
        clear_client_certificate_bytes(result);
        clear_client_certificate_signature_output(signature);
        return -1;
    }
    if (result.is_empty() || result.size() > signature.size()) {
        clear_client_certificate_bytes(result);
        clear_client_certificate_signature_output(signature);
        return -1;
    }
    __builtin_memcpy(signature.data(), result.data(), result.size());
    signature_size = result.size();
    clear_client_certificate_bytes(result);
    return 0;
}

void ConnectionFromClient::client_certificate_identity_state(bool enabled)
{
    if (!enabled)
        clear_all_websocket_client_certificates();
    m_client_certificate_identity_available = enabled;
}

void ConnectionFromClient::request_complete(Badge<Request>, Request const& request)
{
    Core::deferred_invoke([weak_self = make_weak_ptr<ConnectionFromClient>(), request_id = request.request_id(), type = request.type()] {
        if (auto self = weak_self.strong_ref()) {
            if (type == Request::Type::BackgroundRevalidation)
                self->m_active_revalidation_requests.remove(request_id);
            else
                self->m_active_requests.remove(request_id);
        }
    });
}

bool ConnectionFromClient::transfer_id_in_use(u64 transfer_id) const
{
    return m_active_requests.contains(transfer_id) ||
        m_active_revalidation_requests.contains(transfer_id) ||
        m_pending_websockets.contains(transfer_id) ||
        m_websockets.contains(transfer_id);
}

void ConnectionFromClient::die()
{
    clear_all_websocket_client_certificates();
    auto const is_primary_connection = g_primary_connection == this;
    if (is_primary_connection)
        g_primary_connection = nullptr;

    auto client_id = this->client_id();
    m_connections.remove(client_id);

    if (is_primary_connection) {
        s_client_ids.deallocate(client_id);
    } else if (g_primary_connection) {
        auto insert_result = s_pending_client_id_releases.set(client_id);
        VERIFY(insert_result == AK::HashSetResult::InsertedNewEntry);
        g_primary_connection->async_request_server_client_closed(client_id);
    } else {
        s_client_ids.deallocate(client_id);
    }

    if (m_connections.is_empty())
        Core::EventLoop::current().quit(0);
}

Messages::RequestServer::InitTransportResponse ConnectionFromClient::init_transport([[maybe_unused]] int peer_pid)
{
#ifdef AK_OS_WINDOWS
    m_transport->set_peer_pid(peer_pid);
    return Core::System::getpid();
#endif
    VERIFY_NOT_REACHED();
}

Messages::RequestServer::ConnectNewClientResponse ConnectionFromClient::connect_new_client()
{
    auto client_socket = create_client_socket();
    if (client_socket.is_error()) {
        dbgln("Failed to create client socket: {}", client_socket.error());
        return { IPC::TransportHandle {}, 0 };
    }

    auto socket = client_socket.release_value();
    return { move(socket.handle), socket.client_id };
}

Messages::RequestServer::ConnectNewClientsResponse ConnectionFromClient::connect_new_clients(size_t count)
{
    Vector<IPC::TransportHandle> handles;
    Vector<int> client_ids;
    handles.ensure_capacity(count);
    client_ids.ensure_capacity(count);

    for (size_t i = 0; i < count; ++i) {
        auto client_socket = create_client_socket();
        if (client_socket.is_error()) {
            dbgln("Failed to create client socket: {}", client_socket.error());
            return { Vector<IPC::TransportHandle> {}, Vector<int> {} };
        }

        auto socket = client_socket.release_value();
        handles.unchecked_append(move(socket.handle));
        client_ids.unchecked_append(socket.client_id);
    }

    return { move(handles), move(client_ids) };
}

void ConnectionFromClient::release_client_id(int client_id)
{
    if (this != g_primary_connection || !s_pending_client_id_releases.remove(client_id)) {
        dbgln("Ignoring invalid RequestServer client ID release for {}", client_id);
        return;
    }

    s_client_ids.deallocate(client_id);
}

ErrorOr<ConnectionFromClient::ClientSocket> ConnectionFromClient::create_client_socket()
{
    auto paired = TRY(IPC::Transport::create_paired());
    auto handle = move(paired.remote_handle);

    // Note: A ref is stored in the m_connections map
    auto client = adopt_ref(*new ConnectionFromClient(move(paired.local), IsPrimaryConnection::No, m_connections, m_disk_cache));

    return ClientSocket { move(handle), client->client_id() };
}

void ConnectionFromClient::set_disk_cache_settings(HTTP::DiskCacheSettings disk_cache_settings)
{
    if (m_disk_cache.has_value())
        m_disk_cache->set_maximum_disk_cache_size(disk_cache_settings.maximum_size);
}

Messages::RequestServer::IsSupportedProtocolResponse ConnectionFromClient::is_supported_protocol(ByteString protocol)
{
    return protocol == "http"sv || protocol == "https"sv;
}

void ConnectionFromClient::set_dns_server(ByteString host_or_address, u16 port, bool use_tls, bool validate_dnssec_locally)
{
    auto& dns_info = DNSInfo::the();

    if (host_or_address == dns_info.server_hostname && port == dns_info.port && use_tls == dns_info.use_dns_over_tls && validate_dnssec_locally == dns_info.validate_dnssec_locally)
        return;

    auto result = [&] -> ErrorOr<void> {
        Core::SocketAddress addr;
        if (auto v4 = IPv4Address::from_string(host_or_address); v4.has_value())
            addr = { v4.value(), port };
        else if (auto v6 = IPv6Address::from_string(host_or_address); v6.has_value())
            addr = { v6.value(), port };
        else
            TRY(m_resolver->dns.lookup(host_or_address)->await())->cached_addresses().first().visit([&](auto& address) { addr = { address, port }; });

        dns_info.server_address = addr;
        dns_info.server_hostname = host_or_address;
        dns_info.port = port;
        dns_info.use_dns_over_tls = use_tls;
        dns_info.validate_dnssec_locally = validate_dnssec_locally;
        return {};
    }();

    if (result.is_error())
        dbgln("Failed to set DNS server: {}", result.error());
    else
        m_resolver->dns.reset_connection();
}

void ConnectionFromClient::set_use_system_dns()
{
    auto& dns_info = DNSInfo::the();
    dns_info.server_hostname = {};
    dns_info.server_address = {};

    m_resolver->dns.reset_connection();
}

void ConnectionFromClient::start_request(u64 request_id, ByteString method, URL::URL url, Vector<HTTP::Header> request_headers, ByteBuffer request_body, HTTP::CacheMode cache_mode, HTTP::Cookie::IncludeCredentials include_credentials, Core::ProxyData proxy_data)
{
    dbgln_if(REQUESTSERVER_DEBUG, "RequestServer: start_request({}, {})", request_id, url);

    /* Request IDs are client-owned and must identify one live request. A
     * duplicate must not replace the existing Request: doing so would drop
     * its completion path and leave the client waiting forever. */
    if (transfer_id_in_use(request_id)) {
        dbgln("RequestServer: rejecting duplicate request ID {}", request_id);
        async_request_finished(request_id, 0u, {}, Requests::NetworkError::Unknown);
        return;
    }

#if defined(AK_OS_RINOS)
    auto request = Request::fetch(request_id, m_disk_cache, cache_mode, *this, nullptr, m_resolver, move(url), move(method), HTTP::HeaderList::create(move(request_headers)), move(request_body), include_credentials, m_alt_svc_cache_path, proxy_data);
#else
    auto request = Request::fetch(request_id, m_disk_cache, cache_mode, *this, m_curl_multi, m_resolver, move(url), move(method), HTTP::HeaderList::create(move(request_headers)), move(request_body), include_credentials, m_alt_svc_cache_path, proxy_data);
#endif
    m_active_requests.set(request_id, move(request));
}

void ConnectionFromClient::start_streaming_request(u64 request_id, ByteString method, URL::URL url, Vector<HTTP::Header> request_headers, u64 request_body_length, HTTP::CacheMode cache_mode, HTTP::Cookie::IncludeCredentials include_credentials, Core::ProxyData proxy_data)
{
    dbgln_if(REQUESTSERVER_DEBUG, "RequestServer: start_streaming_request({}, {}, {} bytes)", request_id, url, request_body_length);

    if (transfer_id_in_use(request_id)) {
        dbgln("RequestServer: rejecting duplicate streaming request ID {}", request_id);
        async_request_finished(request_id, 0u, {}, Requests::NetworkError::Unknown);
        return;
    }

    static constexpr u64 max_request_body_bytes = 128u * 1024u * 1024u;
    static constexpr size_t max_request_body_chunk_bytes = 64u * 1024u;
    if (request_body_length > max_request_body_bytes) {
        dbgln("RequestServer: rejecting oversized streaming request body");
        /* The IPC method is fire-and-forget, so a silent admission return
         * would leave the client waiting forever for request_finished. Keep
         * the malformed peer request failure-atomic and terminal. */
        async_request_finished(request_id, 0u, {}, Requests::NetworkError::Unknown);
        return;
    }

    Request::RequestBodySource body_source;
    body_source.expected_length = request_body_length;
    body_source.read = [this, request_id](Bytes output) -> ErrorOr<size_t> {
        if (output.is_empty() || output.size() > max_request_body_chunk_bytes)
            return Error::from_string_literal("Invalid streaming request-body read");

        auto response = send_sync<Messages::RequestClient::RequestBodyChunk>(request_id, static_cast<u32>(output.size()));
        auto data = response->take_data();
        if (data.size() > output.size() || (response->eof() && !data.is_empty()))
            return Error::from_string_literal("Invalid streaming request-body response");
        if (data.is_empty()) {
            if (!response->eof())
                return Error::from_string_literal("Streaming request body ended before EOF");
            return size_t { 0 };
        }

        __builtin_memcpy(output.data(), data.data(), data.size());
        return data.size();
    };

#if defined(AK_OS_RINOS)
    auto request = Request::fetch_streaming(request_id, m_disk_cache, cache_mode, *this, nullptr, m_resolver, move(url), move(method), HTTP::HeaderList::create(move(request_headers)), move(body_source), include_credentials, m_alt_svc_cache_path, proxy_data);
#else
    auto request = Request::fetch_streaming(request_id, m_disk_cache, cache_mode, *this, m_curl_multi, m_resolver, move(url), move(method), HTTP::HeaderList::create(move(request_headers)), move(body_source), include_credentials, m_alt_svc_cache_path, proxy_data);
#endif
    m_active_requests.set(request_id, move(request));
}

void ConnectionFromClient::start_revalidation_request(Badge<Request>, ByteString method, URL::URL url, NonnullRefPtr<HTTP::HeaderList> request_headers, ByteBuffer request_body, HTTP::Cookie::IncludeCredentials include_credentials, Core::ProxyData proxy_data)
{
    auto request_id = m_next_revalidation_request_id++;

    dbgln_if(REQUESTSERVER_DEBUG, "RequestServer: start_revalidation_request({}, {})", request_id, url);

#if defined(AK_OS_RINOS)
    auto request = Request::revalidate(request_id, m_disk_cache, *this, nullptr, m_resolver, move(url), move(method), move(request_headers), move(request_body), include_credentials, m_alt_svc_cache_path, proxy_data);
#else
    auto request = Request::revalidate(request_id, m_disk_cache, *this, m_curl_multi, m_resolver, move(url), move(method), move(request_headers), move(request_body), include_credentials, m_alt_svc_cache_path, proxy_data);
#endif
    m_active_revalidation_requests.set(request_id, move(request));
}

#if !defined(AK_OS_RINOS)
int ConnectionFromClient::on_socket_callback(CURL*, int sockfd, int what, void* user_data, void*)
{
    auto* client = static_cast<ConnectionFromClient*>(user_data);

    if (what == CURL_POLL_REMOVE) {
        client->m_read_notifiers.remove(sockfd);
        client->m_write_notifiers.remove(sockfd);
        return 0;
    }

    if (what == CURL_POLL_NONE) {
        auto* read_entry = client->m_read_notifiers.get(sockfd);
        auto* write_entry = client->m_write_notifiers.get(sockfd);
        auto* notifier = read_entry ? &read_entry->value : (write_entry ? &write_entry->value : nullptr);
        if (!notifier)
            return 0;
        auto result = (*notifier)->try_set_enabled(false);
        if (result.is_error()) {
            dbgln("RequestServer failed to disable CURL notifier for socket {}: {}", sockfd, result.error());
            client->m_read_notifiers.remove(sockfd);
            client->m_write_notifiers.remove(sockfd);
            return CURLM_INTERNAL_ERROR;
        }
        return 0;
    }

    int socket_type = 0;
    socklen_t socket_type_size = sizeof(socket_type);
    auto socket_type_result = Core::System::getsockopt(sockfd, SOL_SOCKET, SO_TYPE, &socket_type, &socket_type_size);
    if (socket_type_result.is_error()) {
        dbgln("RequestServer failed to inspect CURL socket {}: {}", sockfd, socket_type_result.error());
        return CURLM_INTERNAL_ERROR;
    }

    Core::NotificationType notifier_type = Core::NotificationType::Error;
    if (socket_type == SOCK_STREAM)
        notifier_type |= Core::NotificationType::HangUp;
    if (what & CURL_POLL_IN)
        notifier_type |= Core::NotificationType::Read;
    if (what & CURL_POLL_OUT)
        notifier_type |= Core::NotificationType::Write;
    if (notifier_type == Core::NotificationType::None)
        return CURLM_INTERNAL_ERROR;

    Optional<NonnullRefPtr<Core::Notifier>> notifier;
    if (auto* read_entry = client->m_read_notifiers.get(sockfd))
        notifier = read_entry->value;
    else if (auto* write_entry = client->m_write_notifiers.get(sockfd))
        notifier = write_entry->value;

    if (!notifier.has_value()) {
        auto notifier_result = Core::Notifier::try_create(sockfd, notifier_type);
        if (notifier_result.is_error()) {
            dbgln("RequestServer failed to register CURL notifier for socket {}: {}", sockfd, notifier_result.error());
            return CURLM_INTERNAL_ERROR;
        }
        notifier = notifier_result.release_value();
    }

    auto& socket_notifier = notifier.value();
    if (client->m_read_notifiers.contains(sockfd) || client->m_write_notifiers.contains(sockfd)) {
        auto type_result = socket_notifier->try_set_type(notifier_type);
        if (type_result.is_error()) {
            dbgln("RequestServer failed to update CURL notifier for socket {}: {}", sockfd, type_result.error());
            client->m_read_notifiers.remove(sockfd);
            client->m_write_notifiers.remove(sockfd);
            return CURLM_INTERNAL_ERROR;
        }
        auto enable_result = socket_notifier->try_set_enabled(true);
        if (enable_result.is_error()) {
            dbgln("RequestServer failed to enable CURL notifier for socket {}: {}", sockfd, enable_result.error());
            client->m_read_notifiers.remove(sockfd);
            client->m_write_notifiers.remove(sockfd);
            return CURLM_INTERNAL_ERROR;
        }
    }

    auto weak_notifier = socket_notifier->make_weak_ptr();
    socket_notifier->on_activation = [client, sockfd, multi = client->m_curl_multi, weak_notifier] {
        auto strong_notifier = weak_notifier.strong_ref();
        if (!strong_notifier)
            return;

        int action = 0;
        auto activation_type = strong_notifier->activation_type();
        if (Core::has_flag(activation_type, Core::NotificationType::Read))
            action |= CURL_CSELECT_IN;
        if (Core::has_flag(activation_type, Core::NotificationType::Write))
            action |= CURL_CSELECT_OUT;
        if (Core::has_flag(activation_type, Core::NotificationType::Error) || Core::has_flag(activation_type, Core::NotificationType::HangUp))
            action |= CURL_CSELECT_ERR;
        if (action == 0)
            action = CURL_CSELECT_ERR;

        auto result = curl_multi_socket_action(multi, sockfd, action, nullptr);
        if (result != CURLM_OK) {
            dbgln("RequestServer curl_multi_socket_action failed for socket {}: {}", sockfd, curl_multi_strerror(result));
            return;
        }
        client->check_active_requests();
    };

    if (what & CURL_POLL_IN)
        client->m_read_notifiers.set(sockfd, socket_notifier);
    else
        client->m_read_notifiers.remove(sockfd);
    if (what & CURL_POLL_OUT)
        client->m_write_notifiers.set(sockfd, socket_notifier);
    else
        client->m_write_notifiers.remove(sockfd);

    return 0;
}

int ConnectionFromClient::on_timeout_callback(void*, long timeout_ms, void* user_data)
{
    auto* client = static_cast<ConnectionFromClient*>(user_data);
    if (!client->m_timer)
        return 0;

    if (timeout_ms < 0)
        client->m_timer->stop();
    else
        client->m_timer->restart(timeout_ms);

    return 0;
}

void ConnectionFromClient::check_active_requests()
{
    int msgs_in_queue = 0;
    while (auto* msg = curl_multi_info_read(m_curl_multi, &msgs_in_queue)) {
        if (msg->msg != CURLMSG_DONE)
            continue;

        void* application_private = nullptr;
        auto result = curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &application_private);
        VERIFY(result == CURLE_OK);
        VERIFY(application_private != nullptr);

        auto* transfer_context = static_cast<CurlTransferContext*>(application_private);
        VERIFY(transfer_context->owner != nullptr);
        if (transfer_context->kind == CurlTransferContext::Kind::WebSocket) {
            auto* websocket_impl = static_cast<WebSocketImplCurl*>(transfer_context->owner);
            if (msg->data.result == CURLE_OK) {
                if (!websocket_impl->did_connect())
                    websocket_impl->on_connection_error();
            } else {
                websocket_impl->on_connection_error();
            }
            continue;
        }

        VERIFY(transfer_context->kind == CurlTransferContext::Kind::Request);
        auto* request = static_cast<Request*>(transfer_context->owner);
        request->notify_fetch_complete({}, msg->data.result);
    }
}
#endif

Messages::RequestServer::StopRequestResponse ConnectionFromClient::stop_request(u64 request_id)
{
    auto request = m_active_requests.take(request_id);
    if (!request.has_value()) {
        dbgln("StopRequest: Request ID {} not found", request_id);
        return false;
    }

    return true;
}

Messages::RequestServer::SetCertificateResponse ConnectionFromClient::set_certificate(
    u64 request_id, u64 connection_generation, ByteBuffer certificate_list,
    ByteBuffer signer_capability)
{
    /* Validate the authenticated, generation-bound envelope even while the
     * RinTLS signer transport is unavailable. Never accept a private key or
     * turn an unbound challenge into a false success. The owner receives
     * borrowed bytes and RequestServer scrubs them after every callback. */
#if defined(AK_OS_RINOS)
    if (!rin_requestserver_tls_client_certificate_ipc_valid(
            request_id, connection_generation, certificate_list.data(),
            certificate_list.size(), signer_capability.data(),
            signer_capability.size())) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        dbgln("SetCertificate: invalid client-certificate capability (request {})", request_id);
        return false;
    }
    if (!m_active_requests.contains(request_id)) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        dbgln("SetCertificate: request owner is unavailable (request {})", request_id);
        return false;
    }
    if (g_client_certificate_owner == nullptr ||
        g_client_certificate_owner_context == nullptr) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        dbgln("SetCertificate: authenticated signer owner is unavailable (request {})", request_id);
        return false;
    }
    bool admitted = false;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
#endif
        admitted = g_client_certificate_owner(
            g_client_certificate_owner_context, request_id,
            connection_generation, certificate_list, signer_capability);
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    } catch (...) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        dbgln("SetCertificate: client-certificate owner failed (request {})",
              request_id);
        return false;
    }
#endif
    clear_client_certificate_bytes(certificate_list);
    clear_client_certificate_bytes(signer_capability);
    if (admitted)
        dbgln("SetCertificate: client-certificate owner admitted request {}", request_id);
    return admitted;
#else
    (void)connection_generation;
    clear_client_certificate_bytes(certificate_list);
    clear_client_certificate_bytes(signer_capability);
#endif
    dbgln("SetCertificate: authenticated signer transport is unavailable (request {})", request_id);
    return false;
}

void ConnectionFromClient::ensure_connection(u64 request_id, URL::URL url, ::RequestServer::CacheLevel cache_level)
{
    if (transfer_id_in_use(request_id)) {
        dbgln("RequestServer: rejecting duplicate connection request ID {}", request_id);
        async_request_finished(request_id, 0u, {}, Requests::NetworkError::Unknown);
        return;
    }
#if defined(AK_OS_RINOS)
    auto request = Request::connect(request_id, *this, nullptr, m_resolver, move(url), cache_level);
#else
    auto request = Request::connect(request_id, *this, m_curl_multi, m_resolver, move(url), cache_level);
#endif
    m_active_requests.set(request_id, move(request));
}

void ConnectionFromClient::retrieved_http_cookie(int client_id, u64 request_id, String cookie)
{
    if (auto connection = m_connections.get(client_id); connection.has_value()) {
        if (auto request = (*connection)->m_active_requests.get(request_id); request.has_value())
            (*request)->notify_retrieved_http_cookie({}, cookie);
    }
}

void ConnectionFromClient::estimate_cache_size_accessed_since(u64 cache_size_estimation_id, UnixDateTime since)
{
    Requests::CacheSizes sizes;

    if (m_disk_cache.has_value())
        sizes = m_disk_cache->estimate_cache_size_accessed_since(since);

    async_estimated_cache_size(cache_size_estimation_id, sizes);
}

void ConnectionFromClient::remove_cache_entries_accessed_since(UnixDateTime since)
{
    if (m_disk_cache.has_value())
        m_disk_cache->remove_entries_accessed_since(since);
}

void ConnectionFromClient::websocket_connect(u64 websocket_id, URL::URL url, ByteString origin, Vector<ByteString> protocols, Vector<ByteString> extensions, Vector<HTTP::Header> additional_request_headers)
{
    if (transfer_id_in_use(websocket_id)) {
        dbgln("RequestServer: rejecting duplicate WebSocket transfer ID {}", websocket_id);
        async_websocket_errored(
            websocket_id,
            static_cast<i32>(Requests::WebSocket::Error::CouldNotEstablishConnection));
        return;
    }
    m_pending_websockets.set(websocket_id, true);

    auto host = url.serialized_host().to_byte_string();

#if defined(AK_OS_RINOS)
    /* The request-aware provider is attached below only after RequestClient
     * advertises both its authenticated certificate owner and signer. It
     * waits for TLS CertificateRequest, then forwards those constraints for
     * this WebSocket before installing a generation-bound one-shot signer. */
#endif

    m_resolver->dns.lookup(host, DNS::Messages::Class::IN, { DNS::Messages::ResourceType::A, DNS::Messages::ResourceType::AAAA })
        ->when_rejected([this, websocket_id](auto const& error) {
            m_pending_websockets.remove(websocket_id);
            clear_websocket_client_certificate(websocket_id);
            dbgln("WebSocketConnect: DNS lookup failed: {}", error);
            async_websocket_errored(websocket_id, static_cast<i32>(Requests::WebSocket::Error::CouldNotEstablishConnection));
        })
        .when_resolved([this, websocket_id, host = move(host), url = move(url), origin = move(origin), protocols = move(protocols), extensions = move(extensions), additional_request_headers = move(additional_request_headers)](auto const& dns_result) mutable {
            if (!m_pending_websockets.contains(websocket_id))
                return;
            if (dns_result->is_empty() || !dns_result->has_cached_addresses()) {
                m_pending_websockets.remove(websocket_id);
                clear_websocket_client_certificate(websocket_id);
                dbgln("WebSocketConnect: DNS lookup failed for '{}'", host);
                async_websocket_errored(websocket_id, static_cast<i32>(Requests::WebSocket::Error::CouldNotEstablishConnection));
                return;
            }

            WebSocket::ConnectionInfo connection_info(move(url));
            connection_info.set_origin(move(origin));
            connection_info.set_protocols(move(protocols));
            connection_info.set_extensions(move(extensions));
            connection_info.set_headers(HTTP::HeaderList::create(move(additional_request_headers)));
            connection_info.set_dns_result(move(dns_result));

            connection_info.set_root_certificates_paths(default_certificate_paths());
#if defined(AK_OS_RINOS)
            if (m_client_certificate_identity_available)
                connection_info.set_client_certificate_provider(
                    &ConnectionFromClient::websocket_client_certificate_provider,
                    this);
#endif
            auto active_websocket_url = connection_info.url();

#if defined(AK_OS_RINOS)
            auto impl = adopt_ref(*new WebSocket::WebSocketImplSerenity());
#else
            auto impl = WebSocketImplCurl::create(m_curl_multi);
#endif
            auto connection = WebSocket::WebSocket::create(move(connection_info), move(impl));

            connection->on_open = [this, websocket_id]() {
                async_websocket_connected(websocket_id);
            };
            connection->on_message = [this, websocket_id](auto message) {
                async_websocket_received(websocket_id, message.is_text(), message.data());
            };
            connection->on_error = [this, websocket_id](auto message) {
                clear_websocket_client_certificate(websocket_id);
                async_websocket_errored(websocket_id, (i32)message);
                m_websockets.remove(websocket_id);
            };
            connection->on_close = [this, websocket_id](u16 code, ByteString reason, bool was_clean) {
                clear_websocket_client_certificate(websocket_id);
                async_websocket_closed(websocket_id, code, move(reason), was_clean);
                m_websockets.remove(websocket_id);
            };
            connection->on_ready_state_change = [this, websocket_id](auto state) {
                async_websocket_ready_state_changed(websocket_id, (u32)state);
            };

            m_websockets.set(websocket_id, move(connection));
            m_pending_websockets.remove(websocket_id);
            m_active_websocket_id = websocket_id;
            m_active_websocket_url = move(active_websocket_url);
            m_active_websocket_certificate_generation = 0u;
            if (auto* live_connection = m_websockets.get(websocket_id).value_or({}))
                live_connection->start();
            m_active_websocket_id = 0u;
            m_active_websocket_url = {};
            m_active_websocket_certificate_generation = 0u;
        });
}

void ConnectionFromClient::websocket_send(u64 websocket_id, bool is_text, ByteBuffer data)
{
    if (auto* connection = m_websockets.get(websocket_id).value_or({}); connection && connection->ready_state() == WebSocket::ReadyState::Open)
        connection->send(WebSocket::Message { move(data), is_text });
}

void ConnectionFromClient::websocket_close(u64 websocket_id, u16 code, ByteString reason)
{
    if (auto* connection = m_websockets.get(websocket_id).value_or({}); connection && connection->ready_state() == WebSocket::ReadyState::Open)
        connection->close(code, reason);
}

Messages::RequestServer::WebsocketSetCertificateResponse ConnectionFromClient::websocket_set_certificate(
    u64 websocket_id, u64 connection_generation, ByteBuffer certificate_list,
    ByteBuffer signer_capability)
{
    /* WebSocket has the same authenticated envelope and owner callback as
     * HTTP. The owner receives borrowed bytes and this boundary scrubs them
     * after every callback. */
#if defined(AK_OS_RINOS)
    if (!rin_requestserver_tls_client_certificate_ipc_valid(
            websocket_id, connection_generation, certificate_list.data(),
            certificate_list.size(), signer_capability.data(),
            signer_capability.size())) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        dbgln("WebSocketSetCertificate: invalid client-certificate capability (websocket {})", websocket_id);
        return false;
    }
    if (!m_pending_websockets.contains(websocket_id) &&
        !m_websockets.contains(websocket_id)) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        dbgln("WebSocketSetCertificate: websocket owner is unavailable (websocket {})", websocket_id);
        return false;
    }
    if (g_client_certificate_owner == nullptr ||
        g_client_certificate_owner_context == nullptr) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        dbgln("WebSocketSetCertificate: authenticated signer owner is unavailable (websocket {})", websocket_id);
        return false;
    }
    bool admitted = false;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
#endif
        admitted = g_client_certificate_owner(
            g_client_certificate_owner_context, websocket_id,
            connection_generation, certificate_list, signer_capability);
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    } catch (...) {
        clear_client_certificate_bytes(certificate_list);
        clear_client_certificate_bytes(signer_capability);
        dbgln(
            "WebSocketSetCertificate: client-certificate owner failed (websocket {})",
            websocket_id);
        return false;
    }
#endif
    clear_client_certificate_bytes(certificate_list);
    clear_client_certificate_bytes(signer_capability);
    if (admitted)
        dbgln("WebSocketSetCertificate: client-certificate owner admitted websocket {}", websocket_id);
    return admitted;
#else
    (void)connection_generation;
    clear_client_certificate_bytes(certificate_list);
    clear_client_certificate_bytes(signer_capability);
#endif
    dbgln("WebSocketSetCertificate: authenticated signer transport is unavailable (websocket {})", websocket_id);
    return false;
}

}
