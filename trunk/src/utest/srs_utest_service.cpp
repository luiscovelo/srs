//
// Copyright (c) 2013-2025 The SRS Authors
//
// SPDX-License-Identifier: MIT
//
#include <srs_utest_service.hpp>

using namespace std;

#include <srs_kernel_error.hpp>
#include <srs_app_listener.hpp>
#include <srs_protocol_st.hpp>
#include <srs_protocol_utility.hpp>
#include <srs_core_deprecated.hpp>

#include <srs_protocol_st.hpp>
#include <srs_protocol_http_conn.hpp>
#include <srs_protocol_rtmp_stack.hpp>
#include <srs_core_autofree.hpp>
#include <srs_utest_protocol.hpp>
#include <srs_utest_http.hpp>
#include <srs_protocol_utility.hpp>
#include <srs_protocol_http_client.hpp>
#include <srs_protocol_rtmp_conn.hpp>
#include <srs_protocol_conn.hpp>
#include <srs_app_conn.hpp>
#include <srs_app_rtmp_conn.hpp>
#include <srs_kernel_utility.hpp>
#include <srs_app_config.hpp>
#include <srs_utest_kernel.hpp>
#include <openssl/ssl.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ec.h>
#include <poll.h>
#include <sys/socket.h>
#include <netdb.h>
#include <string.h>
#include <st.h>

MockSrsConnection::MockSrsConnection()
{
    do_switch = false;
}

MockSrsConnection::~MockSrsConnection()
{
    if (do_switch) {
        srs_usleep(0);
    }
}

const SrsContextId& MockSrsConnection::get_id()
{
    return _srs_context->get_id();
}

std::string MockSrsConnection::desc()
{
    return "Mock";
}

std::string MockSrsConnection::remote_ip()
{
    return "127.0.0.1";
}

VOID TEST(ServiceTimeTest, TimeUnit)
{
    EXPECT_EQ(1000, SRS_UTIME_MILLISECONDS);
    EXPECT_EQ(1000*1000, SRS_UTIME_SECONDS);
    EXPECT_EQ(60*1000*1000, SRS_UTIME_MINUTES);
    EXPECT_EQ(3600*1000*1000LL, SRS_UTIME_HOURS);

    EXPECT_TRUE(srs_is_never_timeout(SRS_UTIME_NO_TIMEOUT));
    EXPECT_FALSE(srs_is_never_timeout(0));
}

class MockFragmentedSslConnection : public SrsSslConnection
{
private:
    string data_;
    size_t pos_;
public:
    int read_calls_;
public:
    MockFragmentedSslConnection(string data) : SrsSslConnection(NULL)
    {
        data_ = data;
        pos_ = 0;
        read_calls_ = 0;
    }
public:
    virtual srs_error_t read(void* buf, size_t size, ssize_t* nread)
    {
        read_calls_++;

        size_t nn = data_.size() - pos_;
        if (nn > size) nn = size;
        if (nn > 2) nn = 2;
        if (!nn) return srs_error_new(ERROR_SOCKET_READ, "no more data");

        ::memcpy(buf, data_.data() + pos_, nn);
        pos_ += nn;
        if (nread) *nread = nn;

        return srs_success;
    }
};

VOID TEST(TlsConnectionTest, ReadFullyUsesDecryptedReadPath)
{
    srs_error_t err;

    MockFragmentedSslConnection ssl("Hello SRS");
    char buf[10] = {0};
    ssize_t nread = 0;

    HELPER_ASSERT_SUCCESS(ssl.read_fully(buf, 9, &nread));
    EXPECT_EQ(9, nread);
    EXPECT_STREQ("Hello SRS", buf);
    EXPECT_EQ(5, ssl.read_calls_);
}

VOID TEST(RtmpTransportTest, DefaultTimeouts)
{
    int fds[2];
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    ::close(fds[1]);

    SrsRtmpsTransport transport(srs_netfd_open_socket(fds[0]));
    EXPECT_EQ(SRS_CONSTS_RTMP_TIMEOUT, transport.io()->get_recv_timeout());
    EXPECT_EQ(SRS_CONSTS_RTMP_TIMEOUT, transport.io()->get_send_timeout());

    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    ::close(fds[1]);

    SrsRtmpTransport plain(srs_netfd_open_socket(fds[0]));
    EXPECT_EQ(SRS_CONSTS_RTMP_TIMEOUT, plain.io()->get_recv_timeout());
    EXPECT_EQ(SRS_CONSTS_RTMP_TIMEOUT, plain.io()->get_send_timeout());
}

VOID TEST(RtmpTransportTest, IsTls)
{
    int fds[2];
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    ::close(fds[1]);

    SrsRtmpsTransport tls(srs_netfd_open_socket(fds[0]));
    EXPECT_TRUE(tls.is_tls());

    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    ::close(fds[1]);

    SrsRtmpTransport plain(srs_netfd_open_socket(fds[0]));
    EXPECT_FALSE(plain.is_tls());
}

// Run the RTMPS handshake against a peer that sends the data then stays idle, which must time out
// instead of holding the connection forever. The cert and key are ./conf/server.*, so run in trunk.
static void expect_rtmps_handshake_timeout(string data)
{
    int fds[2];
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    if (!data.empty()) {
        ASSERT_EQ((ssize_t)data.size(), ::write(fds[1], data.data(), data.size()));
    }

    SrsRtmpsTransport transport(srs_netfd_open_socket(fds[0]));
    transport.io()->set_recv_timeout(100 * SRS_UTIME_MILLISECONDS);

    srs_utime_t starttime = srs_update_system_time();
    srs_error_t err = transport.handshake();
    srs_utime_t elapsed = srs_update_system_time() - starttime;
    ::close(fds[1]);

    ASSERT_TRUE(err != srs_success);
    int code = srs_error_code(err);
    string desc = srs_error_desc(err);
    srs_freep(err);

    EXPECT_EQ(ERROR_SOCKET_TIMEOUT, code) << desc;
    EXPECT_LT(elapsed, 3 * SRS_UTIME_SECONDS);
}

// A TLS client in a coroutine, because the bundled OpenSSL is built without threads.
struct MockTlsClient
{
    srs_netfd_t stfd;
    string sni;
    // The TLS versions the client accepts, 0 for the default of OpenSSL.
    int min_version;
    int max_version;
    // The TLS 1.2 ciphers, groups and signature algorithms the client offers, empty for the default of OpenSSL.
    string cipher_list;
    string groups;
    string sigalgs;
    // The security level of OpenSSL, -1 for its default. OpenSSL 3.x drops SHA-1 at its default level, so
    // a client that offers SHA-1, as an old device does, needs the level 0.
    int security_level;
    string cipher;
    bool ok;

    MockTlsClient() : stfd(NULL), min_version(0), max_version(0), security_level(-1), ok(false) {}
};

static void* mock_tls_client_cycle(void* arg)
{
    MockTlsClient* c = (MockTlsClient*)arg;
    c->ok = false;

    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    SSL* ssl = SSL_new(ctx);
    SSL_set_fd(ssl, srs_netfd_fileno(c->stfd));
    if (!c->sni.empty()) {
        SSL_set_tlsext_host_name(ssl, c->sni.c_str());
    }
    if (c->min_version) {
        SSL_set_min_proto_version(ssl, c->min_version);
    }
    if (c->max_version) {
        SSL_set_max_proto_version(ssl, c->max_version);
    }
    if (!c->cipher_list.empty()) {
        SSL_set_cipher_list(ssl, c->cipher_list.c_str());
    }
    if (!c->groups.empty()) {
        SSL_set1_groups_list(ssl, c->groups.c_str());
    }
    if (c->security_level >= 0) {
        SSL_set_security_level(ssl, c->security_level);
    }
    if (!c->sigalgs.empty()) {
        SSL_set1_sigalgs_list(ssl, c->sigalgs.c_str());
    }

    for (int i = 0; i < 100; i++) {
        int r0 = SSL_connect(ssl);
        if (r0 == 1) {
            c->ok = true;
            c->cipher = SSL_get_cipher_name(ssl);
            break;
        }

        int r1 = SSL_get_error(ssl, r0);
        if (r1 != SSL_ERROR_WANT_READ && r1 != SSL_ERROR_WANT_WRITE) {
            break;
        }
        if (st_netfd_poll((st_netfd_t)c->stfd, r1 == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, 3 * SRS_UTIME_SECONDS) != 0) {
            break;
        }
    }

    SSL_free(ssl);
    SSL_CTX_free(ctx);
    return NULL;
}

// Do a real RTMPS transport handshake with a TLS client, and get the transport info for logs, or the
// handshake error. The cert and key are ./conf/server.*, so run in trunk.
static void do_rtmps_handshake(MockTlsClient& client, string& info, string& error)
{
    int fds[2];
    ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds));

    client.stfd = srs_netfd_open_socket(fds[1]);
    st_thread_t trd = st_thread_create(mock_tls_client_cycle, &client, 1, 0);
    ASSERT_TRUE(trd != NULL);

    // Free the transport before joining the client, so a client the server refused sees the close.
    if (true) {
        SrsRtmpsTransport transport(srs_netfd_open_socket(fds[0]));
        transport.io()->set_recv_timeout(3 * SRS_UTIME_SECONDS);

        srs_error_t err = transport.handshake();
        if (err != srs_success) {
            error = srs_error_desc(err);
            srs_freep(err);
        } else {
            info = transport.transport_info();
        }
    }

    st_thread_join(trd, NULL);
    srs_close_stfd(client.stfd);
}

static void expect_rtmps_transport_info(string sni, int min_version, int max_version, string expect_client_tls, string expect_sni)
{
    MockTlsClient client;
    client.sni = sni;
    client.min_version = min_version;
    client.max_version = max_version;

    string info, error;
    do_rtmps_handshake(client, info, error);
    ASSERT_TRUE(error.empty()) << error;
    ASSERT_TRUE(client.ok);
    ASSERT_FALSE(client.cipher.empty());

    // The default ciphers of the client depend on its OpenSSL, so only check they are logged last.
    string expect = "transport=ssl, tls=TLSv1.2, client_tls=" + expect_client_tls + ", cipher=" + client.cipher + ", sni=" + expect_sni
        + ", client_ciphers=";
    EXPECT_EQ(0, (int)info.find(expect)) << info;
    EXPECT_TRUE(info.find("ECDHE-RSA-CHACHA20-POLY1305", expect.length()) != string::npos) << info;
}

VOID TEST(RtmpTransportTest, TransportInfo)
{
    // Before the handshake, there is no TLS session.
    if (true) {
        SrsSslConnection ssl(NULL);
        EXPECT_STREQ("", ssl.tls_version().c_str());
        EXPECT_STREQ("", ssl.tls_cipher().c_str());
        EXPECT_STREQ("", ssl.tls_server_name().c_str());
        EXPECT_STREQ("", ssl.tls_client_versions().c_str());
        EXPECT_STREQ("", ssl.tls_client_ciphers().c_str());
        EXPECT_STREQ("", ssl.tls_client_groups().c_str());
        EXPECT_STREQ("", ssl.tls_client_sigalgs().c_str());
    }

    if (true) {
        int fds[2];
        ASSERT_EQ(0, ::socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        ::close(fds[1]);

        SrsRtmpTransport plain(srs_netfd_open_socket(fds[0]));
        EXPECT_STREQ("transport=plaintext", plain.transport_info().c_str());
    }

    // A client that accepts TLS 1.2 and 1.3 negotiates TLS 1.2, but offers both.
    expect_rtmps_transport_info("rtmps.example.com", TLS1_2_VERSION, 0, "TLSv1.3|TLSv1.2", "rtmps.example.com");

    // A client that connects by IP sends no SNI.
    expect_rtmps_transport_info("", TLS1_2_VERSION, 0, "TLSv1.3|TLSv1.2", "none");

    // A client up to TLS 1.2 has no supported_versions extension, so it offers only its highest version.
    expect_rtmps_transport_info("", 0, TLS1_2_VERSION, "TLSv1.2", "none");
}

VOID TEST(RtmpTransportTest, RtmpsHandshakeFailsForTls13OnlyClient)
{
    // The server only speaks TLS 1.2, so the error tells the client only accepts TLS 1.3.
    MockTlsClient client;
    client.min_version = TLS1_3_VERSION;
    client.max_version = 0;

    string info, error;
    do_rtmps_handshake(client, info, error);
    EXPECT_FALSE(client.ok);
    EXPECT_TRUE(error.find("client_tls=TLSv1.3") != string::npos) << error;
}

VOID TEST(RtmpTransportTest, RtmpsHandshakeTimesOut)
{
    // A client that connects and sends nothing.
    expect_rtmps_handshake_timeout("");

    // A client that sends only the header of a ClientHello record.
    expect_rtmps_handshake_timeout(string("\x16\x03\x01\x02\x00", 5));
}

VOID TEST(RtmpTransportTest, RtmpsUsesTlsProfile)
{
    // The client prefers AES-GCM, but the server picks ChaCha20, the first of its default order.
    if (true) {
        MockTlsClient client;
        client.min_version = 0;
        client.max_version = TLS1_2_VERSION;
        client.cipher_list = "ECDHE-RSA-AES256-GCM-SHA384:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-CHACHA20-POLY1305";

        string info, error;
        do_rtmps_handshake(client, info, error);
        ASSERT_TRUE(error.empty()) << error;
        ASSERT_TRUE(client.ok);
        EXPECT_STREQ("ECDHE-RSA-CHACHA20-POLY1305", client.cipher.c_str());
    }

    // A client that offers only static RSA, without forward secrecy, is refused.
    if (true) {
        MockTlsClient client;
        client.min_version = 0;
        client.max_version = TLS1_2_VERSION;
        client.cipher_list = "AES128-GCM-SHA256:AES256-GCM-SHA384:AES128-SHA";

        string info, error;
        do_rtmps_handshake(client, info, error);
        EXPECT_FALSE(client.ok);
        EXPECT_FALSE(error.empty());
    }

    // A client that offers only ECDHE with CBC is refused.
    if (true) {
        MockTlsClient client;
        client.min_version = 0;
        client.max_version = TLS1_2_VERSION;
        client.cipher_list = "ECDHE-RSA-AES128-SHA:ECDHE-RSA-AES256-SHA384";

        string info, error;
        do_rtmps_handshake(client, info, error);
        EXPECT_FALSE(client.ok);
        EXPECT_FALSE(error.empty());
    }
}

VOID TEST(RtmpTransportTest, RtmpsLogsClientOffer)
{
    // The ciphers the client offers are logged in its order, without the renegotiation SCSV it sends.
    if (true) {
        MockTlsClient client;
        client.min_version = 0;
        client.max_version = TLS1_2_VERSION;
        client.cipher_list = "ECDHE-RSA-AES256-GCM-SHA384:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-CHACHA20-POLY1305";

        string info, error;
        do_rtmps_handshake(client, info, error);
        ASSERT_TRUE(error.empty()) << error;
        ASSERT_TRUE(client.ok);
        EXPECT_STREQ("transport=ssl, tls=TLSv1.2, client_tls=TLSv1.2, cipher=ECDHE-RSA-CHACHA20-POLY1305, sni=none, "
            "client_ciphers=ECDHE-RSA-AES256-GCM-SHA384:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-CHACHA20-POLY1305", info.c_str());
    }

    // A client without a cipher in common is refused, and the error tells why and what it offers. As it
    // offers no ECDHE cipher, it sends no groups.
    if (true) {
        MockTlsClient client;
        client.min_version = 0;
        client.max_version = TLS1_2_VERSION;
        client.cipher_list = "AES128-GCM-SHA256:AES256-GCM-SHA384:AES128-SHA";
        client.groups = "P-256:X25519";
        client.sigalgs = "RSA+SHA256:ECDSA+SHA256";

        string info, error;
        do_rtmps_handshake(client, info, error);
        EXPECT_FALSE(client.ok);
        EXPECT_TRUE(error.find("reason=no shared cipher") != string::npos) << error;
        EXPECT_TRUE(error.find("client_tls=TLSv1.2, client_ciphers=AES128-GCM-SHA256:AES256-GCM-SHA384:AES128-SHA, "
            "client_groups=none, client_sigalgs=RSA+SHA256:ECDSA+SHA256") != string::npos) << error;
    }

    // A client without a group in common is refused, as the ECDHE ciphers need a group.
    if (true) {
        MockTlsClient client;
        client.min_version = 0;
        client.max_version = TLS1_2_VERSION;
        client.groups = "P-521:brainpoolP256r1";

        string info, error;
        do_rtmps_handshake(client, info, error);
        EXPECT_FALSE(client.ok);
        EXPECT_TRUE(error.find("reason=no shared cipher") != string::npos) << error;
        EXPECT_TRUE(error.find("client_groups=P-521:brainpoolP256r1, ") != string::npos) << error;
    }

    // A client without a signature algorithm in common is refused.
    if (true) {
        MockTlsClient client;
        client.min_version = 0;
        client.max_version = TLS1_2_VERSION;
        client.security_level = 0;
        client.sigalgs = "RSA+SHA1:ECDSA+SHA256:rsa_pss_rsae_sha256";

        string info, error;
        do_rtmps_handshake(client, info, error);
        EXPECT_FALSE(client.ok);
        EXPECT_TRUE(error.find("reason=none") == string::npos) << error;
        EXPECT_TRUE(error.find("client_sigalgs=RSA+SHA1:ECDSA+SHA256:rsa_pss_rsae_sha256") != string::npos) << error;
    }

    // A client that only accepts TLS 1.3 is refused, and the reason tells the version.
    if (true) {
        MockTlsClient client;
        client.min_version = TLS1_3_VERSION;
        client.max_version = 0;

        string info, error;
        do_rtmps_handshake(client, info, error);
        EXPECT_FALSE(client.ok);
        EXPECT_TRUE(error.find("reason=none") == string::npos) << error;
        EXPECT_TRUE(error.find("client_ciphers=TLS_") != string::npos) << error;
    }
}

// Apply the profile to a new TLS 1.2 server context, and get the error description, empty if accepted.
static string apply_tls_profile(string ciphers, string groups, string sigalgs)
{
    SrsTlsProfile profile;
    if (!ciphers.empty()) profile.ciphers = ciphers;
    if (!groups.empty()) profile.groups = groups;
    if (!sigalgs.empty()) profile.sigalgs = sigalgs;

    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    SSL_CTX_set_max_proto_version(ctx, TLS1_2_VERSION);
    srs_error_t err = srs_tls_apply_profile(ctx, profile);
    SSL_CTX_free(ctx);

    string desc;
    if (err != srs_success) {
        desc = srs_error_desc(err);
        srs_freep(err);
    }
    return desc;
}

VOID TEST(TlsProfileTest, DefaultProfile)
{
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    srs_error_t err = srs_tls_apply_profile(ctx, SrsTlsProfile());
    HELPER_EXPECT_SUCCESS(err);

    // Only the three TLS 1.2 ciphers remain, in the order of the server, without TLS 1.3 suites.
    vector<string> names;
    STACK_OF(SSL_CIPHER)* ciphers = SSL_CTX_get_ciphers(ctx);
    for (int i = 0; i < sk_SSL_CIPHER_num(ciphers); i++) {
        names.push_back(SSL_CIPHER_get_name(sk_SSL_CIPHER_value(ciphers, i)));
    }
    EXPECT_STREQ(SRS_TLS_DEFAULT_CIPHERS, srs_join_vector_string(names, ":").c_str());

    // The server picks the cipher, and renegotiation, session tickets and compression are off.
    long opts = SSL_CTX_get_options(ctx);
    EXPECT_TRUE((opts & SSL_OP_CIPHER_SERVER_PREFERENCE) != 0);
    EXPECT_TRUE((opts & SSL_OP_NO_RENEGOTIATION) != 0);
    EXPECT_TRUE((opts & SSL_OP_NO_TICKET) != 0);
    EXPECT_TRUE((opts & SSL_OP_NO_COMPRESSION) != 0);

    SSL_CTX_free(ctx);
}

VOID TEST(TlsProfileTest, AcceptSecureProfiles)
{
    EXPECT_STREQ("", apply_tls_profile("ECDHE-RSA-AES128-GCM-SHA256", "P-256", "RSA+SHA256").c_str());
    EXPECT_STREQ("", apply_tls_profile("ECDHE+AESGCM:ECDHE+CHACHA20", "", "").c_str());
    EXPECT_STREQ("", apply_tls_profile("", "X25519:P-256:P-384:P-521", "rsa_pss_rsae_sha256:RSA+SHA256").c_str());
}

// Expect the profile to be refused, with the reason in the error.
static void expect_tls_profile_refused(string ciphers, string groups, string sigalgs, string reason)
{
    string desc = apply_tls_profile(ciphers, groups, sigalgs);
    EXPECT_TRUE(desc.find(reason) != string::npos) << "ciphers=" << ciphers << ", groups=" << groups
        << ", sigalgs=" << sigalgs << ": " << desc;
}

VOID TEST(TlsProfileTest, RefuseBelowSecurityFloor)
{
    // Static RSA, without forward secrecy, even with AEAD.
    expect_tls_profile_refused("AES128-GCM-SHA256", "", "", "tls cipher AES128-GCM-SHA256 is below the security floor");
    // ECDHE with CBC, not AEAD.
    expect_tls_profile_refused("ECDHE-RSA-AES128-SHA", "", "", "tls cipher ECDHE-RSA-AES128-SHA is below the security floor");
    // One weak cipher refuses the whole list.
    expect_tls_profile_refused("ECDHE-RSA-CHACHA20-POLY1305:AES256-SHA", "", "", "tls cipher AES256-SHA is below");
    // A list that expands to weak ciphers.
    expect_tls_profile_refused("ALL", "", "", "is below the security floor");
    // No valid cipher.
    expect_tls_profile_refused("FOO-BAR", "", "", "has no valid cipher");

    // Invalid groups.
    expect_tls_profile_refused("", "FOO", "", "tls groups=FOO is invalid");

    // SHA-1 and MD5 signatures.
    expect_tls_profile_refused("", "", "RSA+SHA1", "tls sigalg RSA+SHA1 is below the security floor");
    expect_tls_profile_refused("", "", "RSA+SHA256:rsa_pkcs1_sha1", "tls sigalg rsa_pkcs1_sha1 is below");
    expect_tls_profile_refused("", "", "RSA+MD5", "tls sigalg RSA+MD5 is below");
    // No RSA signature for the RSA key.
    expect_tls_profile_refused("", "", "ECDSA+SHA256", "has no RSA algorithm");
    // Invalid signature algorithms.
    expect_tls_profile_refused("", "", "RSA+FOO", "tls sigalgs=RSA+FOO is invalid");
}

// Generate a key by OpenSSL, RSA of the bits, or EC P-256 when bits is 0.
static EVP_PKEY* generate_tls_key(int bits)
{
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(bits ? EVP_PKEY_RSA : EVP_PKEY_EC, NULL);
    EVP_PKEY_keygen_init(ctx);
    if (bits) {
        EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, bits);
    } else {
        EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1);
    }

    EVP_PKEY* pkey = NULL;
    EVP_PKEY_keygen(ctx, &pkey);
    EVP_PKEY_CTX_free(ctx);
    return pkey;
}

VOID TEST(TlsProfileTest, CheckKey)
{
    srs_error_t err;

    HELPER_EXPECT_FAILED(srs_tls_check_key(NULL));

    if (true) {
        EVP_PKEY* pkey = generate_tls_key(2048);
        ASSERT_TRUE(pkey != NULL);
        HELPER_EXPECT_SUCCESS(srs_tls_check_key(pkey));
        EVP_PKEY_free(pkey);
    }

    if (true) {
        EVP_PKEY* pkey = generate_tls_key(1024);
        ASSERT_TRUE(pkey != NULL);
        err = srs_tls_check_key(pkey);
        ASSERT_TRUE(err != srs_success);
        string desc = srs_error_desc(err);
        srs_freep(err);
        EXPECT_TRUE(desc.find("RSA key of 1024 bits is smaller than 2048 bits") != string::npos) << desc;
        EVP_PKEY_free(pkey);
    }

    if (true) {
        EVP_PKEY* pkey = generate_tls_key(0);
        ASSERT_TRUE(pkey != NULL);
        err = srs_tls_check_key(pkey);
        ASSERT_TRUE(err != srs_success);
        string desc = srs_error_desc(err);
        srs_freep(err);
        EXPECT_TRUE(desc.find("is not RSA") != string::npos) << desc;
        EVP_PKEY_free(pkey);
    }
}

// Check the server key and cert with the default profile, and get the error description, empty if accepted.
static string check_tls_server(string key_file, string crt_file, string& summary)
{
    srs_error_t err = srs_tls_check_server(key_file, crt_file, SrsTlsProfile(), summary);
    string desc;
    if (err != srs_success) {
        desc = srs_error_desc(err);
        srs_freep(err);
    }
    return desc;
}

VOID TEST(TlsProfileTest, CheckServer)
{
    // The cert and key are ./conf/server.*, an RSA key of 2048 bits, so run in trunk.
    if (true) {
        string summary;
        string desc = check_tls_server("./conf/server.key", "./conf/server.crt", summary);
        ASSERT_TRUE(desc.empty()) << desc;

        string expect = string("openssl=") + OPENSSL_VERSION_TEXT + ", tls=TLSv1.2, ciphers=" SRS_TLS_DEFAULT_CIPHERS
            ", groups=" SRS_TLS_DEFAULT_GROUPS ", sigalgs=" SRS_TLS_DEFAULT_SIGALGS;
        EXPECT_STREQ(expect.c_str(), summary.c_str());
    }

    if (true) {
        string summary;
        string desc = check_tls_server("./conf/server.key", "./conf/not-exists.crt", summary);
        EXPECT_TRUE(desc.find("use cert ./conf/not-exists.crt") != string::npos) << desc;
    }

    if (true) {
        string summary;
        string desc = check_tls_server("./conf/not-exists.key", "./conf/server.crt", summary);
        EXPECT_TRUE(desc.find("use key ./conf/not-exists.key") != string::npos) << desc;
    }

    // A valid RSA key that is not the key of the cert, and an ECDSA key.
    for (int i = 0; i < 2; i++) {
        string key_file = _srs_tmp_file_prefix + "utest-tls-other.key";
        MockFileRemover _mfr(key_file);

        EVP_PKEY* pkey = generate_tls_key(i == 0 ? 2048 : 0);
        ASSERT_TRUE(pkey != NULL);
        FILE* fp = fopen(key_file.c_str(), "w");
        ASSERT_TRUE(fp != NULL);
        PEM_write_PrivateKey(fp, pkey, NULL, NULL, 0, NULL, NULL);
        fclose(fp);
        EVP_PKEY_free(pkey);

        string summary;
        string desc = check_tls_server(key_file, "./conf/server.crt", summary);
        string expect = (i == 0) ? "does not match cert ./conf/server.crt" : "key type id-ecPublicKey is not RSA";
        EXPECT_TRUE(desc.find(expect) != string::npos) << desc;
    }

    // A profile below the floor is refused before the files are loaded.
    if (true) {
        SrsTlsProfile profile;
        profile.ciphers = "AES128-SHA";
        string summary;
        srs_error_t err = srs_tls_check_server("./conf/server.key", "./conf/server.crt", profile, summary);
        ASSERT_TRUE(err != srs_success);
        string desc = srs_error_desc(err);
        srs_freep(err);
        EXPECT_TRUE(desc.find("tls cipher AES128-SHA is below the security floor") != string::npos) << desc;
    }
}

class MockTcpHandler : public ISrsTcpHandler
{
private:
	srs_netfd_t fd;
public:
	MockTcpHandler() {
        fd = NULL;
	}
	virtual ~MockTcpHandler() {
        srs_close_stfd(fd);
	}
public:
    virtual srs_error_t on_tcp_client(ISrsListener* listener, srs_netfd_t stfd) {
        fd = stfd;
        return srs_success;
	}
};

VOID TEST(TCPServerTest, PingPong)
{
	srs_error_t err;
	if (true) {
		MockTcpHandler h;
		SrsTcpListener l(&h);
        l.set_endpoint(_srs_tmp_host, _srs_tmp_port);

		HELPER_EXPECT_SUCCESS(l.listen());
		EXPECT_TRUE(srs_netfd_fileno(l.lfd) > 0);
	}

	if (true) {
		MockTcpHandler h;
        SrsTcpListener l(&h);
        l.set_endpoint(_srs_tmp_host, _srs_tmp_port);
		HELPER_EXPECT_SUCCESS(l.listen());

		SrsTcpClient c(_srs_tmp_host, _srs_tmp_port, _srs_tmp_timeout);
		HELPER_EXPECT_SUCCESS(c.connect());

		srs_usleep(30 * SRS_UTIME_MILLISECONDS);
		EXPECT_TRUE(h.fd != NULL);
	}

	if (true) {
		MockTcpHandler h;
        SrsTcpListener l(&h);
        l.set_endpoint(_srs_tmp_host, _srs_tmp_port);
		HELPER_EXPECT_SUCCESS(l.listen());

		SrsTcpClient c(_srs_tmp_host, _srs_tmp_port, _srs_tmp_timeout);
		HELPER_EXPECT_SUCCESS(c.connect());

		srs_usleep(30 * SRS_UTIME_MILLISECONDS);
#ifdef SRS_OSX
		ASSERT_TRUE(h.fd != NULL);
#endif
        SrsStSocket skt(h.fd);

		HELPER_EXPECT_SUCCESS(c.write((void*)"Hello", 5, NULL));

		char buf[16] = {0};
		HELPER_EXPECT_SUCCESS(skt.read(buf, 5, NULL));
		EXPECT_STREQ(buf, "Hello");
	}

	if (true) {
		MockTcpHandler h;
        SrsTcpListener l(&h);
        l.set_endpoint(_srs_tmp_host, _srs_tmp_port);
		HELPER_EXPECT_SUCCESS(l.listen());

		SrsTcpClient c(_srs_tmp_host, _srs_tmp_port, _srs_tmp_timeout);
		HELPER_EXPECT_SUCCESS(c.connect());

		srs_usleep(30 * SRS_UTIME_MILLISECONDS);
#ifdef SRS_OSX
		ASSERT_TRUE(h.fd != NULL);
#endif
        SrsStSocket skt(h.fd);

		HELPER_EXPECT_SUCCESS(c.write((void*)"Hello", 5, NULL));
		HELPER_EXPECT_SUCCESS(c.write((void*)" ", 1, NULL));
		HELPER_EXPECT_SUCCESS(c.write((void*)"SRS", 3, NULL));

		char buf[16] = {0};
		HELPER_EXPECT_SUCCESS(skt.read_fully(buf, 9, NULL));
		EXPECT_STREQ(buf, "Hello SRS");
	}

	if (true) {
		MockTcpHandler h;
        SrsTcpListener l(&h);
        l.set_endpoint(_srs_tmp_host, _srs_tmp_port);
		HELPER_EXPECT_SUCCESS(l.listen());

		SrsTcpClient c(_srs_tmp_host, _srs_tmp_port, _srs_tmp_timeout);
		HELPER_EXPECT_SUCCESS(c.connect());

		srs_usleep(30 * SRS_UTIME_MILLISECONDS);
#ifdef SRS_OSX
		ASSERT_TRUE(h.fd != NULL);
#endif
        SrsStSocket skt(h.fd);

		HELPER_EXPECT_SUCCESS(c.write((void*)"Hello SRS", 9, NULL));
		EXPECT_EQ(9, c.get_send_bytes());
		EXPECT_EQ(0, c.get_recv_bytes());
		EXPECT_TRUE(SRS_UTIME_NO_TIMEOUT == c.get_send_timeout());
		EXPECT_TRUE(SRS_UTIME_NO_TIMEOUT == c.get_recv_timeout());

		char buf[16] = {0};
		HELPER_EXPECT_SUCCESS(skt.read(buf, 9, NULL));
		EXPECT_STREQ(buf, "Hello SRS");
		EXPECT_EQ(0, skt.get_send_bytes());
		EXPECT_EQ(9, skt.get_recv_bytes());
		EXPECT_TRUE(SRS_UTIME_NO_TIMEOUT == skt.get_send_timeout());
		EXPECT_TRUE(SRS_UTIME_NO_TIMEOUT == skt.get_recv_timeout());
	}
}

VOID TEST(TCPServerTest, PingPongWithTimeout)
{
	srs_error_t err;

	if (true) {
		MockTcpHandler h;
        SrsTcpListener l(&h);
        l.set_endpoint(_srs_tmp_host, _srs_tmp_port);
		HELPER_EXPECT_SUCCESS(l.listen());

		SrsTcpClient c(_srs_tmp_host, _srs_tmp_port, _srs_tmp_timeout);
		HELPER_EXPECT_SUCCESS(c.connect());

		srs_usleep(30 * SRS_UTIME_MILLISECONDS);
#ifdef SRS_OSX
		ASSERT_TRUE(h.fd != NULL);
#endif
        SrsStSocket skt(h.fd);
		skt.set_recv_timeout(1 * SRS_UTIME_MILLISECONDS);

		char buf[16] = {0};
		HELPER_EXPECT_FAILED(skt.read(buf, 9, NULL));
		EXPECT_TRUE(SRS_UTIME_NO_TIMEOUT == skt.get_send_timeout());
		EXPECT_TRUE(1*SRS_UTIME_MILLISECONDS == skt.get_recv_timeout());
	}

	if (true) {
		MockTcpHandler h;
        SrsTcpListener l(&h);
        l.set_endpoint(_srs_tmp_host, _srs_tmp_port);
		HELPER_EXPECT_SUCCESS(l.listen());

		SrsTcpClient c(_srs_tmp_host, _srs_tmp_port, _srs_tmp_timeout);
		HELPER_EXPECT_SUCCESS(c.connect());

		srs_usleep(30 * SRS_UTIME_MILLISECONDS);
#ifdef SRS_OSX
		ASSERT_TRUE(h.fd != NULL);
#endif
        SrsStSocket skt(h.fd);
		skt.set_recv_timeout(1 * SRS_UTIME_MILLISECONDS);

		char buf[16] = {0};
		HELPER_EXPECT_FAILED(skt.read_fully(buf, 9, NULL));
		EXPECT_TRUE(SRS_UTIME_NO_TIMEOUT == skt.get_send_timeout());
		EXPECT_TRUE(1*SRS_UTIME_MILLISECONDS == skt.get_recv_timeout());
	}

	if (true) {
		MockTcpHandler h;
        SrsTcpListener l(&h);
        l.set_endpoint(_srs_tmp_host, _srs_tmp_port);
		HELPER_EXPECT_SUCCESS(l.listen());

		SrsTcpClient c(_srs_tmp_host, _srs_tmp_port, _srs_tmp_timeout);
		HELPER_EXPECT_SUCCESS(c.connect());

		srs_usleep(30 * SRS_UTIME_MILLISECONDS);
#ifdef SRS_OSX
		ASSERT_TRUE(h.fd != NULL);
#endif
        SrsStSocket skt(h.fd);
		skt.set_recv_timeout(1 * SRS_UTIME_MILLISECONDS);

		HELPER_EXPECT_SUCCESS(c.write((void*)"Hello", 5, NULL));

		char buf[16] = {0};
		HELPER_EXPECT_FAILED(skt.read_fully(buf, 9, NULL));
		EXPECT_TRUE(SRS_UTIME_NO_TIMEOUT == skt.get_send_timeout());
		EXPECT_TRUE(1*SRS_UTIME_MILLISECONDS == skt.get_recv_timeout());
	}
}

VOID TEST(TCPServerTest, StringIsDigital)
{
    EXPECT_EQ(0, ::atoi("0"));
    EXPECT_EQ(0, ::atoi("0000000000"));
    EXPECT_EQ(1, ::atoi("01"));
    EXPECT_EQ(12, ::atoi("012"));
    EXPECT_EQ(1234567890L, ::atol("1234567890"));
    EXPECT_EQ(123456789L, ::atol("0123456789"));
    EXPECT_EQ(1234567890, ::atoi("1234567890a"));
    EXPECT_EQ(10, ::atoi("10e3"));
    EXPECT_EQ(0, ::atoi("!1234567890"));
    EXPECT_EQ(0, ::atoi(""));

    EXPECT_TRUE(srs_is_digit_number("0"));
    EXPECT_TRUE(srs_is_digit_number("0000000000"));
    EXPECT_TRUE(srs_is_digit_number("1234567890"));
    EXPECT_TRUE(srs_is_digit_number("0123456789"));
    EXPECT_FALSE(srs_is_digit_number("1234567890a"));
    EXPECT_FALSE(srs_is_digit_number("a1234567890"));
    EXPECT_FALSE(srs_is_digit_number("10e3"));
    EXPECT_FALSE(srs_is_digit_number("!1234567890"));
    EXPECT_FALSE(srs_is_digit_number(""));
}

VOID TEST(TCPServerTest, StringIsHex)
{
    if (true) {
        char* str = (char*)"0";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x0, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 1, parsed);
    }

    if (true) {
        char* str = (char*)"0";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x0, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 1, parsed);
    }

    if (true) {
        char* str = (char*)"0000000000";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x0, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 10, parsed);
    }

    if (true) {
        char* str = (char*)"01";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x1, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 2, parsed);
    }

    if (true) {
        char* str = (char*)"012";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x12, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 3, parsed);
    }

    if (true) {
        char* str = (char*)"1234567890";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x1234567890L, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 10, parsed);
    }

    if (true) {
        char* str = (char*)"0123456789";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x123456789L, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 10, parsed);
    }

    if (true) {
        char* str = (char*)"1234567890a";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x1234567890a, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 11, parsed);
    }

    if (true) {
        char* str = (char*)"0x1234567890a";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x1234567890a, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 13, parsed);
    }

    if (true) {
        char* str = (char*)"1234567890f";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x1234567890f, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 11, parsed);
    }

    if (true) {
        char* str = (char*)"10e3";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x10e3, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 4, parsed);
    }

    if (true) {
        char* str = (char*)"!1234567890";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x0, ::strtol(str, &parsed, 16));
#ifndef SRS_OSX
        EXPECT_EQ(0, errno);
#endif
        EXPECT_EQ(str, parsed);
    }

    if (true) {
        char* str = (char*)"1234567890g";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x1234567890, ::strtol(str, &parsed, 16));
        EXPECT_EQ(0, errno);
        EXPECT_EQ(str + 10, parsed);
    }

    if (true) {
        char* str = (char*)"";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x0, ::strtol(str, &parsed, 16));
#ifndef SRS_OSX
        EXPECT_EQ(0, errno);
#endif
        EXPECT_EQ(str, parsed);
    }

    if (true) {
        char* str = (char*)"1fffffffffffffffffffffffffffff";
        char* parsed = str; errno = 0;
        EXPECT_EQ(0x7fffffffffffffff, ::strtol(str, &parsed, 16));
        EXPECT_NE(0, errno);
        EXPECT_EQ(str+30, parsed);
    }
}

VOID TEST(TCPServerTest, WritevIOVC)
{
	srs_error_t err;

	if (true) {
		MockTcpHandler h;
        SrsTcpListener l(&h);
        l.set_endpoint(_srs_tmp_host, _srs_tmp_port);
		HELPER_EXPECT_SUCCESS(l.listen());

		SrsTcpClient c(_srs_tmp_host, _srs_tmp_port, _srs_tmp_timeout);
		HELPER_EXPECT_SUCCESS(c.connect());

		srs_usleep(30 * SRS_UTIME_MILLISECONDS);
#ifdef SRS_OSX
		ASSERT_TRUE(h.fd != NULL);
#endif
        SrsStSocket skt(h.fd);

		iovec iovs[3];
		iovs[0].iov_base = (void*)"H";
		iovs[0].iov_len = 1;
		iovs[1].iov_base = (void*)"e";
		iovs[1].iov_len = 1;
		iovs[2].iov_base = (void*)"llo";
		iovs[2].iov_len = 3;

		HELPER_EXPECT_SUCCESS(c.writev(iovs, 3, NULL));

		char buf[16] = {0};
		HELPER_EXPECT_SUCCESS(skt.read(buf, 5, NULL));
		EXPECT_STREQ(buf, "Hello");
	}

	if (true) {
		MockTcpHandler h;
        SrsTcpListener l(&h);
        l.set_endpoint(_srs_tmp_host, _srs_tmp_port);
		HELPER_EXPECT_SUCCESS(l.listen());

		SrsTcpClient c(_srs_tmp_host, _srs_tmp_port, _srs_tmp_timeout);
		HELPER_EXPECT_SUCCESS(c.connect());

		srs_usleep(30 * SRS_UTIME_MILLISECONDS);
#ifdef SRS_OSX
		ASSERT_TRUE(h.fd != NULL);
#endif
        SrsStSocket skt(h.fd);

		iovec iovs[3];
		iovs[0].iov_base = (void*)"H";
		iovs[0].iov_len = 1;
		iovs[1].iov_base = (void*)NULL;
		iovs[1].iov_len = 0;
		iovs[2].iov_base = (void*)"llo";
		iovs[2].iov_len = 3;

		HELPER_EXPECT_SUCCESS(c.writev(iovs, 3, NULL));

		char buf[16] = {0};
		HELPER_EXPECT_SUCCESS(skt.read(buf, 4, NULL));
		EXPECT_STREQ(buf, "Hllo");
	}
}

VOID TEST(HTTPServerTest, MessageConnection)
{
    srs_error_t err;

	if (true) {
	    MockSrsConnection conn;
	    SrsHttpMessage m;
	    m.set_connection(&conn);
	    EXPECT_TRUE(&conn == m.connection()); EXPECT_FALSE(m.is_jsonp());
	}

	if (true) {
	    SrsHttpMessage m;
	    HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv?callback=fn&method=POST", true));
	    EXPECT_TRUE(m.jsonp); EXPECT_STREQ("POST", m.jsonp_method.c_str()); EXPECT_TRUE(m.is_jsonp());
	}

	if (true) {
	    SrsHttpMessage m;
	    HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv?callback=fn&method=GET", true));
	    EXPECT_EQ(SRS_CONSTS_HTTP_GET, m.method()); EXPECT_STREQ("GET", m.method_str().c_str()); EXPECT_TRUE(m.is_jsonp());
	}

	if (true) {
	    SrsHttpMessage m;
	    HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv?callback=fn&method=PUT", true));
	    EXPECT_EQ(SRS_CONSTS_HTTP_PUT, m.method()); EXPECT_STREQ("PUT", m.method_str().c_str()); EXPECT_TRUE(m.is_jsonp());
	}

	if (true) {
	    SrsHttpMessage m;
	    HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv?callback=fn&method=POST", true));
	    EXPECT_EQ(SRS_CONSTS_HTTP_POST, m.method()); EXPECT_STREQ("POST", m.method_str().c_str()); EXPECT_TRUE(m.is_jsonp());
	}

	if (true) {
	    SrsHttpMessage m;
	    HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv?callback=fn&method=DELETE", true));
	    EXPECT_EQ(SRS_CONSTS_HTTP_DELETE, m.method()); EXPECT_STREQ("DELETE", m.method_str().c_str()); EXPECT_TRUE(m.is_jsonp());
	}

	if (true) {
	    SrsHttpMessage m;
	    m.set_basic(HTTP_REQUEST, (http_method)100, (http_status)0, 0); EXPECT_STREQ("<unknown>", m.method_str().c_str());
	    m.set_basic(HTTP_REQUEST, SRS_CONSTS_HTTP_GET, (http_status)0, 0); EXPECT_EQ(SRS_CONSTS_HTTP_GET, m.method()); EXPECT_STREQ("GET", m.method_str().c_str());
	    m.set_basic(HTTP_REQUEST, SRS_CONSTS_HTTP_PUT, (http_status)0, 0); EXPECT_EQ(SRS_CONSTS_HTTP_PUT, m.method()); EXPECT_STREQ("PUT", m.method_str().c_str());
	    m.set_basic(HTTP_REQUEST, SRS_CONSTS_HTTP_POST, (http_status)0, 0); EXPECT_EQ(SRS_CONSTS_HTTP_POST, m.method()); EXPECT_STREQ("POST", m.method_str().c_str());
	    m.set_basic(HTTP_REQUEST, SRS_CONSTS_HTTP_DELETE, (http_status)0, 0); EXPECT_EQ(SRS_CONSTS_HTTP_DELETE, m.method()); EXPECT_STREQ("DELETE", m.method_str().c_str());
	    m.set_basic(HTTP_REQUEST, SRS_CONSTS_HTTP_OPTIONS, (http_status)0, 0); EXPECT_EQ(SRS_CONSTS_HTTP_OPTIONS, m.method()); EXPECT_STREQ("OPTIONS", m.method_str().c_str());
	}

	if (true) {
	    SrsHttpMessage m;
	    EXPECT_TRUE(m.is_keep_alive());
	}

	if (true) {
	    SrsHttpMessage m;
	    HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv", false));
	    EXPECT_STREQ("http://127.0.0.1/live/livestream.flv", m.uri().c_str()); EXPECT_FALSE(m.is_jsonp());
	}

    if (true) {
        SrsHttpMessage m;
        HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv?domain=ossrs.net", false));
        EXPECT_STREQ("ossrs.net", m.host().c_str()); EXPECT_FALSE(m.is_jsonp());
    }

    if (true) {
        SrsHttpMessage m;
        HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv?vhost=ossrs.net", false));
        EXPECT_STREQ("ossrs.net", m.host().c_str()); EXPECT_FALSE(m.is_jsonp());
    }

    if (true) {
        SrsHttpMessage m;
        HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv?domain=ossrs.net&token=xxx", false));
        EXPECT_STREQ("ossrs.net", m.host().c_str()); EXPECT_FALSE(m.is_jsonp());
    }

    if (true) {
        SrsHttpMessage m;
        HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv?token=xxx&domain=ossrs.net", false));
        EXPECT_STREQ("ossrs.net", m.host().c_str()); EXPECT_FALSE(m.is_jsonp());
    }

	if (true) {
	    SrsHttpMessage m;
	    HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv", false));
	    EXPECT_STREQ(".flv", m.ext().c_str()); EXPECT_FALSE(m.is_jsonp());
	}

	if (true) {
	    SrsHttpMessage m;
	    HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/v1/streams/100", false));
	    EXPECT_STREQ("100", m.parse_rest_id("/v1/streams/").c_str()); EXPECT_FALSE(m.is_jsonp());
	}

	if (true) {
	    SrsHttpMessage m;
	    HELPER_EXPECT_SUCCESS(m.set_url("http://127.0.0.1/v1/streams/abc", false));
	    EXPECT_STREQ("abc", m.parse_rest_id("/v1/streams/").c_str()); EXPECT_FALSE(m.is_jsonp());
	}
}

VOID TEST(HTTPServerTest, MessageTurnRequest)
{
    srs_error_t err;

	if (true) {
	    SrsHttpMessage m;
	    HELPER_ASSERT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv", false));
	    SrsRequest* r = m.to_request("ossrs.net");
	    EXPECT_STREQ("live", r->app.c_str());
	    EXPECT_STREQ("livestream", r->stream.c_str());
	    EXPECT_STREQ("rtmp://ossrs.net/live", r->tcUrl.c_str());
	    srs_freep(r);
	}

	if (true) {
	    SrsHttpMessage m;
	    HELPER_ASSERT_SUCCESS(m.set_url("http://127.0.0.1/live/livestream.flv?token=key", false));
	    SrsRequest* r = m.to_request("ossrs.net");
	    EXPECT_STREQ("rtmp://ossrs.net/live", r->tcUrl.c_str());
	    EXPECT_STREQ("?token=key", r->param.c_str());
	    srs_freep(r);
	}

	if (true) {
	    MockSrsConnection conn;
	    SrsHttpMessage m;
	    m.set_connection(&conn);

	    SrsRequest* r = m.to_request("ossrs.net");
	    EXPECT_STREQ("127.0.0.1", r->ip.c_str());
	    srs_freep(r);
	}

	if (true) {
	    MockSrsConnection conn;
	    SrsHttpMessage m;
	    m.set_connection(&conn);

	    SrsHttpHeader hdr;
	    hdr.set("X-Real-IP", "10.11.12.13");
	    m.set_header(&hdr, false);

	    SrsRequest* r = m.to_request("ossrs.net");
	    EXPECT_STREQ("10.11.12.13", r->ip.c_str());
	    srs_freep(r);
	}
}

VOID TEST(HTTPServerTest, ContentLength)
{
    srs_error_t err;

    if (true) {
        MockBufferIO io;
        io.append("HTTP/1.1 200 OK\r\nContent-Length: 11\r\n\r\n");

        SrsHttpParser hp; HELPER_ASSERT_SUCCESS(hp.initialize(HTTP_RESPONSE));
        ISrsHttpMessage* msg_raw = NULL; HELPER_ASSERT_SUCCESS(hp.parse_message(&io, &msg_raw));
        SrsUniquePtr<ISrsHttpMessage> msg(msg_raw);

        char buf[32]; ssize_t nread = 0;
        ISrsHttpResponseReader* r = msg->body_reader();

        io.append("Hello");
        HELPER_ARRAY_INIT(buf, sizeof(buf), 0);
        HELPER_ASSERT_SUCCESS(r->read(buf, 5, &nread));
        EXPECT_EQ(5, nread);
        EXPECT_STREQ("Hello", buf);

        io.append("World!");
        HELPER_ARRAY_INIT(buf, sizeof(buf), 0);
        HELPER_ASSERT_SUCCESS(r->read(buf, 6, &nread));
        EXPECT_EQ(6, nread);
        EXPECT_STREQ("World!", buf);
    }
}

VOID TEST(HTTPServerTest, HTTPChunked)
{
    srs_error_t err;

    if (true) {
        MockBufferIO io;
        io.append("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");

        SrsHttpParser hp; HELPER_ASSERT_SUCCESS(hp.initialize(HTTP_RESPONSE));
        ISrsHttpMessage* msg_raw = NULL; HELPER_ASSERT_SUCCESS(hp.parse_message(&io, &msg_raw));
        SrsUniquePtr<ISrsHttpMessage> msg(msg_raw);

        char buf[32]; ssize_t nread = 0;
        ISrsHttpResponseReader* r = msg->body_reader();

        io.append("5\r\nHello\r\n");
        HELPER_ARRAY_INIT(buf, sizeof(buf), 0);
        HELPER_ASSERT_SUCCESS(r->read(buf, 5, &nread));
        EXPECT_EQ(5, nread);
        EXPECT_STREQ("Hello", buf);

        io.append("6\r\nWorld!\r\n");
        HELPER_ARRAY_INIT(buf, sizeof(buf), 0);
        HELPER_ASSERT_SUCCESS(r->read(buf, 6, &nread));
        EXPECT_EQ(6, nread);
        EXPECT_STREQ("World!", buf);
    }
}

VOID TEST(HTTPServerTest, InfiniteChunked)
{
    srs_error_t err;

    // For infinite chunked mode, all data is content.
    if (true) {
        MockBufferIO io;
        io.append("HTTP/1.1 200 OK\r\n\r\n");

        SrsHttpParser hp; HELPER_ASSERT_SUCCESS(hp.initialize(HTTP_RESPONSE));
        ISrsHttpMessage* msg_raw = NULL; HELPER_ASSERT_SUCCESS(hp.parse_message(&io, &msg_raw));
        SrsUniquePtr<ISrsHttpMessage> msg(msg_raw);

        char buf[32]; ssize_t nread = 0;
        ISrsHttpResponseReader* r = msg->body_reader();

        io.append("Hello");
        HELPER_ARRAY_INIT(buf, sizeof(buf), 0);
        HELPER_ASSERT_SUCCESS(r->read(buf, 5, &nread));
        EXPECT_EQ(5, nread);
        EXPECT_STREQ("Hello", buf);

        io.append("\r\nWorld!");
        HELPER_ARRAY_INIT(buf, sizeof(buf), 0);
        HELPER_ASSERT_SUCCESS(r->read(buf, 8, &nread));
        EXPECT_EQ(8, nread);
        EXPECT_STREQ("\r\nWorld!", buf);

        EXPECT_FALSE(r->eof());
    }

    // If read error, it's EOF.
    if (true) {
        MockBufferIO io;
        io.append("HTTP/1.1 200 OK\r\n\r\n");

        SrsHttpParser hp; HELPER_ASSERT_SUCCESS(hp.initialize(HTTP_RESPONSE));
        ISrsHttpMessage* msg_raw = NULL; HELPER_ASSERT_SUCCESS(hp.parse_message(&io, &msg_raw));
        SrsUniquePtr<ISrsHttpMessage> msg(msg_raw);

        char buf[32]; ssize_t nread = 0;
        ISrsHttpResponseReader* r = msg->body_reader();

        io.append("Hello");
        HELPER_ARRAY_INIT(buf, sizeof(buf), 0);
        HELPER_ASSERT_SUCCESS(r->read(buf, 10, &nread));
        EXPECT_EQ(5, nread);
        EXPECT_STREQ("Hello", buf);

        io.in_err = srs_error_new(ERROR_SOCKET_READ, "EOF");
        HELPER_ASSERT_SUCCESS(r->read(buf, 10, &nread));
        EXPECT_TRUE(r->eof());
    }
}

VOID TEST(HTTPServerTest, OPTIONSRead)
{
    srs_error_t err;

    // If request, it has no content-length, not chunked, it's not infinite chunked,
    // actually, it has no body.
    if (true) {
        MockBufferIO io;
        io.append("OPTIONS /rtc/v1/play HTTP/1.1\r\n\r\n");

        SrsHttpParser hp; HELPER_ASSERT_SUCCESS(hp.initialize(HTTP_REQUEST));
        ISrsHttpMessage* req_raw = NULL; HELPER_ASSERT_SUCCESS(hp.parse_message(&io, &req_raw));
        SrsUniquePtr<ISrsHttpMessage> req(req_raw);

        ISrsHttpResponseReader* br = req->body_reader();
        EXPECT_TRUE(br->eof());
    }

    // If response, it has no content-length, not chunked, it's infinite chunked,
    if (true) {
        MockBufferIO io;
        io.append("HTTP/1.1 200 OK\r\n\r\n");

        SrsHttpParser hp; HELPER_ASSERT_SUCCESS(hp.initialize(HTTP_RESPONSE));
        ISrsHttpMessage* req_raw = NULL; HELPER_ASSERT_SUCCESS(hp.parse_message(&io, &req_raw));
        SrsUniquePtr<ISrsHttpMessage> req(req_raw);

        ISrsHttpResponseReader* br = req->body_reader();
        EXPECT_FALSE(br->eof());
    }

    // So if OPTIONS has body, with chunked or content-length, it's ok to parsing it.
    if (true) {
        MockBufferIO io;
        io.append("OPTIONS /rtc/v1/play HTTP/1.1\r\nContent-Length: 5\r\n\r\nHello");

        SrsHttpParser hp; HELPER_ASSERT_SUCCESS(hp.initialize(HTTP_REQUEST));
        ISrsHttpMessage* req_raw = NULL; HELPER_ASSERT_SUCCESS(hp.parse_message(&io, &req_raw));
        SrsUniquePtr<ISrsHttpMessage> req(req_raw);

        ISrsHttpResponseReader* br = req->body_reader();
        EXPECT_FALSE(br->eof());

        string b; HELPER_ASSERT_SUCCESS(req->body_read_all(b));
        EXPECT_STREQ("Hello", b.c_str());

        // The body will use as next HTTP request message.
        io.append("GET /rtc/v1/play HTTP/1.1\r\n\r\n");
        ISrsHttpMessage* req2_raw = NULL; HELPER_ASSERT_SUCCESS(hp.parse_message(&io, &req2_raw));
        SrsUniquePtr<ISrsHttpMessage> req2(req2_raw);
    }

    // So if OPTIONS has body, but not specified the size, we think it has no body,
    // and the body is parsed fail as the next parsing.
    if (true) {
        MockBufferIO io;
        io.append("OPTIONS /rtc/v1/play HTTP/1.1\r\n\r\n");

        SrsHttpParser hp; HELPER_ASSERT_SUCCESS(hp.initialize(HTTP_REQUEST));
        ISrsHttpMessage* req_raw = NULL; HELPER_ASSERT_SUCCESS(hp.parse_message(&io, &req_raw));
        SrsUniquePtr<ISrsHttpMessage> req(req_raw);

        ISrsHttpResponseReader* br = req->body_reader();
        EXPECT_TRUE(br->eof());

        // The body will use as next HTTP request message.
        io.append("Hello");
        ISrsHttpMessage* req2_raw = NULL; HELPER_ASSERT_FAILED(hp.parse_message(&io, &req2_raw));
        SrsUniquePtr<ISrsHttpMessage> req2(req2_raw);
    }
}

VOID TEST(HTTPServerTest, MessageWritev)
{
    srs_error_t err;

    // Directly writev, merge to one chunk.
    if (true) {
        MockResponseWriter w;
        w.write_header(SRS_CONSTS_HTTP_OK);

        iovec iovs[] = {
            {(char*)"Hello", 5},
            {(char*)"World", 5},
            {(char*)"!", 1},
        };
        HELPER_ASSERT_SUCCESS(w.writev(iovs, 3, NULL));

        __MOCK_HTTP_EXPECT_STREQ2(200, "b\r\nHelloWorld!\r\n", w);
    }

    // Use writev to send one iov, should also be ok.
    if (true) {
        MockResponseWriter w;

        char data[] = "Hello, world!";
        iovec iovs[] = {{(char*)data, (int)(sizeof(data) - 1)}};
        HELPER_ASSERT_SUCCESS(w.writev(iovs, 1, NULL));

        __MOCK_HTTP_EXPECT_STREQ(200, "Hello, world!", w);
    }

    // Write header multiple times, should be ok.
    if (true) {
        MockResponseWriter w;
        w.write_header(SRS_CONSTS_HTTP_OK);
        w.write_header(SRS_CONSTS_HTTP_OK);
    }
}

VOID TEST(TCPServerTest, TCPListen)
{
    srs_error_t err;

    // Failed for invalid ip.
    if (true) {
        srs_netfd_t pfd = NULL;
        HELPER_EXPECT_FAILED(srs_tcp_listen("10.0.0.abc", 1935, &pfd));
        srs_close_stfd(pfd);
    }

    // If listen multiple times, should success for we already set the REUSEPORT.
    if (true) {
        srs_netfd_t pfd = NULL;
        HELPER_ASSERT_SUCCESS(srs_tcp_listen("127.0.0.1", 1935, &pfd));

        srs_netfd_t pfd2 = NULL;
        srs_error_t err2 = srs_tcp_listen("127.0.0.1", 1935, &pfd2);

        srs_close_stfd(pfd);
        srs_close_stfd(pfd2);
#ifdef SRS_CYGWIN64
        // Should failed because cygwin does not support REUSE_PORT.
        HELPER_EXPECT_FAILED(err2);
#else
        HELPER_EXPECT_SUCCESS(err2);
#endif
    }

    // Typical listen.
    if (true) {
        srs_netfd_t pfd = NULL;
        HELPER_ASSERT_SUCCESS(srs_tcp_listen("127.0.0.1", 1935, &pfd));
        srs_close_stfd(pfd);
    }
}

VOID TEST(TCPServerTest, UDPListen)
{
    srs_error_t err;

    // Failed for invalid ip.
    if (true) {
        srs_netfd_t pfd = NULL;
        HELPER_EXPECT_FAILED(srs_udp_listen("10.0.0.abc", 1935, &pfd));
        srs_close_stfd(pfd);
    }

    // If listen multiple times, should success for we already set the REUSEPORT.
    if (true) {
        srs_netfd_t pfd = NULL;
        HELPER_ASSERT_SUCCESS(srs_udp_listen("127.0.0.1", 1935, &pfd));

        srs_netfd_t pfd2 = NULL;
        srs_error_t err2 = srs_udp_listen("127.0.0.1", 1935, &pfd2);

        srs_close_stfd(pfd);
        srs_close_stfd(pfd2);
        HELPER_EXPECT_SUCCESS(err2);
    }

    // Typical listen.
    if (true) {
        srs_netfd_t pfd = NULL;
        HELPER_ASSERT_SUCCESS(srs_udp_listen("127.0.0.1", 1935, &pfd));
        srs_close_stfd(pfd);
    }
}

class MockOnCycleThread : public ISrsCoroutineHandler
{
public:
    SrsSTCoroutine trd;
    srs_cond_t cond;
    MockOnCycleThread() : trd("mock", this) {
        cond = srs_cond_new();
    };
    virtual ~MockOnCycleThread() {
        srs_cond_destroy(cond);
    }
    virtual srs_error_t cycle() {
        srs_error_t err = srs_success;

        for (;;) {
            srs_usleep(10 * SRS_UTIME_MILLISECONDS);
            srs_cond_signal(cond);
            // If no one waiting on the cond, directly return event signal more than one time.
            // If someone waiting, signal them more than one time.
            srs_cond_signal(cond);

            if ((err = trd.pull()) != srs_success) {
                return err;
            }
        }

        return err;
    }
};

VOID TEST(TCPServerTest, ThreadCondWait)
{
    MockOnCycleThread trd;
    trd.trd.start();

    srs_usleep(20 * SRS_UTIME_MILLISECONDS);
    srs_cond_wait(trd.cond);
    trd.trd.stop();
}

class MockOnCycleThread2 : public ISrsCoroutineHandler
{
public:
    SrsSTCoroutine trd;
    srs_mutex_t lock;
    MockOnCycleThread2() : trd("mock", this) {
        lock = srs_mutex_new();
    };
    virtual ~MockOnCycleThread2() {
        srs_mutex_destroy(lock);
    }
    virtual srs_error_t cycle() {
        srs_error_t err = srs_success;

        for (;;) {
            srs_mutex_lock(lock);
            srs_usleep(10 * SRS_UTIME_MILLISECONDS);
            srs_mutex_unlock(lock);

            srs_error_t err = trd.pull();
            if (err != srs_success) {
                return err;
            }
        }

        return err;
    }
};

VOID TEST(TCPServerTest, ThreadMutexWait)
{
    MockOnCycleThread2 trd;
    trd.trd.start();

    srs_usleep(20 * SRS_UTIME_MILLISECONDS);

    srs_mutex_lock(trd.lock);
    trd.trd.stop();
    srs_mutex_unlock(trd.lock);
}

class MockOnCycleThread3 : public ISrsCoroutineHandler
{
public:
    SrsSTCoroutine trd;
    srs_netfd_t fd;
    MockOnCycleThread3() : trd("mock", this) {
        fd = NULL;
    };
    virtual ~MockOnCycleThread3() {
        trd.stop();
        srs_close_stfd(fd);
    }
    virtual srs_error_t start(string ip, int port) {
        srs_error_t err = srs_success;
        if ((err = srs_tcp_listen(ip, port, &fd)) != srs_success) {
            return err;
        }

        return trd.start();
    }
    virtual srs_error_t do_cycle(srs_netfd_t cfd) {
        srs_error_t err = srs_success;

        SrsStSocket skt(cfd);
        skt.set_recv_timeout(1 * SRS_UTIME_SECONDS);
        skt.set_send_timeout(1 * SRS_UTIME_SECONDS);

        while (true) {
            if ((err = trd.pull()) != srs_success) {
                return err;
            }

            char buf[5];
            if ((err = skt.read_fully(buf, 5, NULL)) != srs_success) {
                return err;
            }
            if ((err = skt.write(buf, 5, NULL)) != srs_success) {
                return err;
            }
        }

        return err;
    }
    virtual srs_error_t cycle() {
        srs_error_t err = srs_success;

        srs_netfd_t cfd = srs_accept(fd, NULL, NULL, SRS_UTIME_NO_TIMEOUT);
        if (cfd == NULL) {
            return err;
        }

        err = do_cycle(cfd);
        srs_close_stfd(cfd);
        srs_freep(err);

        return err;
    }
};

VOID TEST(TCPServerTest, TCPClientServer)
{
    srs_error_t err;

    MockOnCycleThread3 trd;
    HELPER_ASSERT_SUCCESS(trd.start("127.0.0.1", 1935));

    SrsTcpClient c("127.0.0.1", 1935, 1 * SRS_UTIME_SECONDS);
    HELPER_ASSERT_SUCCESS(c.connect());

    c.set_recv_timeout(1 * SRS_UTIME_SECONDS);
    c.set_send_timeout(1 * SRS_UTIME_SECONDS);

    if (true) {
        HELPER_ASSERT_SUCCESS(c.write((void*)"Hello", 5, NULL));

        char buf[6]; HELPER_ARRAY_INIT(buf, 6, 0);
        HELPER_ASSERT_SUCCESS(c.read(buf, 5, NULL));
        EXPECT_STREQ("Hello", buf);
    }

    if (true) {
        HELPER_ASSERT_SUCCESS(c.write((void*)"Hello", 5, NULL));

        char buf[6]; HELPER_ARRAY_INIT(buf, 6, 0);
        HELPER_ASSERT_SUCCESS(c.read_fully(buf, 5, NULL));
        EXPECT_STREQ("Hello", buf);
    }

    if (true) {
        HELPER_ASSERT_SUCCESS(c.write((void*)"Hello", 5, NULL));

        char buf[6]; HELPER_ARRAY_INIT(buf, 6, 0);
        ASSERT_EQ(5, srs_read(c.stfd_, buf, 5, 1*SRS_UTIME_SECONDS));
        EXPECT_STREQ("Hello", buf);
    }
}

VOID TEST(TCPServerTest, CoverUtility)
{
    EXPECT_TRUE(srs_string_is_http("http://"));
    EXPECT_TRUE(srs_string_is_http("https://"));
    EXPECT_TRUE(srs_string_is_http("http://localhost"));
    EXPECT_TRUE(srs_string_is_http("https://localhost"));
    EXPECT_FALSE(srs_string_is_http("ftp://"));
    EXPECT_FALSE(srs_string_is_http("ftps://"));
    EXPECT_FALSE(srs_string_is_http("http:"));
    EXPECT_FALSE(srs_string_is_http("https:"));
    EXPECT_TRUE(srs_string_is_rtmp("rtmp://"));
    EXPECT_TRUE(srs_string_is_rtmp("rtmp://localhost"));
    EXPECT_FALSE(srs_string_is_rtmp("http://"));
    EXPECT_FALSE(srs_string_is_rtmp("rtmp:"));

    // ipv4 loopback
    if (true) {
        addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;

        addrinfo* r = NULL;
        SrsAutoFreeH(addrinfo, r, freeaddrinfo);
        ASSERT_TRUE(!getaddrinfo("127.0.0.1", NULL, &hints, &r));

        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)r->ai_addr));
    }

    // ipv4 intranet
    if (true) {
        addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;

        addrinfo* r = NULL;
        SrsAutoFreeH(addrinfo, r, freeaddrinfo);
        ASSERT_TRUE(!getaddrinfo("192.168.0.1", NULL, &hints, &r));

        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)r->ai_addr));
    }

    if (true) {
        sockaddr_in addr;
        addr.sin_family = AF_INET;

        addr.sin_addr.s_addr = htonl(0x12000000);
        EXPECT_TRUE(srs_net_device_is_internet((sockaddr*)&addr));

        addr.sin_addr.s_addr = htonl(0x7f000000);
        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)&addr));

        addr.sin_addr.s_addr = htonl(0x7f000001);
        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)&addr));

        addr.sin_addr.s_addr = htonl(0x0a000000);
        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)&addr));

        addr.sin_addr.s_addr = htonl(0x0a000001);
        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)&addr));

        addr.sin_addr.s_addr = htonl(0x0affffff);
        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)&addr));

        addr.sin_addr.s_addr = htonl(0xc0a80000);
        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)&addr));

        addr.sin_addr.s_addr = htonl(0xc0a80001);
        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)&addr));

        addr.sin_addr.s_addr = htonl(0xc0a8ffff);
        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)&addr));
    }

    // Normal ipv6 address.
    if (true) {
        addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET6;

        addrinfo* r = NULL;
        SrsAutoFreeH(addrinfo, r, freeaddrinfo);
        ASSERT_TRUE(!getaddrinfo("2001:da8:6000:291:21f:d0ff:fed4:928c", NULL, &hints, &r));

        EXPECT_TRUE(srs_net_device_is_internet((sockaddr*)r->ai_addr));
    }
    if (true) {
        addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET6;

        addrinfo* r = NULL;
        SrsAutoFreeH(addrinfo, r, freeaddrinfo);
        ASSERT_TRUE(!getaddrinfo("3ffe:dead:beef::1", NULL, &hints, &r));

        EXPECT_TRUE(srs_net_device_is_internet((sockaddr*)r->ai_addr));
    }

    // IN6_IS_ADDR_UNSPECIFIED
    if (true) {
        addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET6;

        addrinfo* r = NULL;
        SrsAutoFreeH(addrinfo, r, freeaddrinfo);
        ASSERT_TRUE(!getaddrinfo("::", NULL, &hints, &r));

        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)r->ai_addr));
    }

    // IN6_IS_ADDR_SITELOCAL
    if (true) {
        addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET6;

        addrinfo* r = NULL;
        SrsAutoFreeH(addrinfo, r, freeaddrinfo);
        ASSERT_TRUE(!getaddrinfo("fec0::", NULL, &hints, &r));

        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)r->ai_addr));
    }

    // IN6_IS_ADDR_LINKLOCAL
    if (true) {
        addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET6;

        addrinfo* r = NULL;
        SrsAutoFreeH(addrinfo, r, freeaddrinfo);
        ASSERT_TRUE(!getaddrinfo("FE80::", NULL, &hints, &r));

        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)r->ai_addr));
    }

    // IN6_IS_ADDR_LINKLOCAL
    if (true) {
        addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET6;

        addrinfo* r = NULL;
        SrsAutoFreeH(addrinfo, r, freeaddrinfo);
        ASSERT_TRUE(!getaddrinfo("::1", NULL, &hints, &r));

        EXPECT_FALSE(srs_net_device_is_internet((sockaddr*)r->ai_addr));
    }
}

class MockOnCycleThread4 : public ISrsCoroutineHandler
{
public:
    SrsSTCoroutine trd;
    srs_netfd_t fd;
    MockOnCycleThread4() : trd("mock", this) {
        fd = NULL;
    };
    virtual ~MockOnCycleThread4() {
        trd.stop();
        srs_close_stfd(fd);
    }
    virtual srs_error_t start(string ip, int port) {
        srs_error_t err = srs_success;
        if ((err = srs_tcp_listen(ip, port, &fd)) != srs_success) {
            return err;
        }

        return trd.start();
    }
    virtual srs_error_t do_cycle(srs_netfd_t cfd) {
        srs_error_t err = srs_success;

        SrsStSocket skt(cfd);
        skt.set_recv_timeout(1 * SRS_UTIME_SECONDS);
        skt.set_send_timeout(1 * SRS_UTIME_SECONDS);

        while (true) {
            if ((err = trd.pull()) != srs_success) {
                return err;
            }

            char buf[1024];
            if ((err = skt.read(buf, 1024, NULL)) != srs_success) {
                return err;
            }

            string res = mock_http_response(200, "OK");
            if ((err = skt.write((char*)res.data(), (int)res.length(), NULL)) != srs_success) {
                return err;
            }
        }

        return err;
    }
    virtual srs_error_t cycle() {
        srs_error_t err = srs_success;

        srs_netfd_t cfd = srs_accept(fd, NULL, NULL, SRS_UTIME_NO_TIMEOUT);
        if (cfd == NULL) {
            return err;
        }

        err = do_cycle(cfd);
        srs_close_stfd(cfd);
        srs_freep(err);

        return err;
    }
};

VOID TEST(HTTPClientTest, HTTPClientUtility)
{
    srs_error_t err;

    // Typical HTTP POST.
    if (true) {
        MockOnCycleThread4 trd;
        HELPER_ASSERT_SUCCESS(trd.start("127.0.0.1", 8080));

        SrsHttpClient client;
        HELPER_ASSERT_SUCCESS(client.initialize("http", "127.0.0.1", 8080, 1*SRS_UTIME_SECONDS));

        ISrsHttpMessage* res = NULL;
        HELPER_ASSERT_SUCCESS(client.post("/api/v1", "", &res));
        SrsUniquePtr<ISrsHttpMessage> res_uptr(res);

        ISrsHttpResponseReader* br = res->body_reader();
        ASSERT_FALSE(br->eof());

        ssize_t nn = 0; char buf[1024];
        HELPER_ARRAY_INIT(buf, sizeof(buf), 0);
        HELPER_ASSERT_SUCCESS(br->read(buf, sizeof(buf), &nn));
        ASSERT_EQ(2, nn);
        EXPECT_STREQ("OK", buf);
    }

    // Typical HTTP GET.
    if (true) {
        MockOnCycleThread4 trd;
        HELPER_ASSERT_SUCCESS(trd.start("127.0.0.1", 8080));

        SrsHttpClient client;
        HELPER_ASSERT_SUCCESS(client.initialize("http", "127.0.0.1", 8080, 1*SRS_UTIME_SECONDS));

        ISrsHttpMessage* res = NULL;
        HELPER_ASSERT_SUCCESS(client.get("/api/v1", "", &res));
        SrsUniquePtr<ISrsHttpMessage> res_uptr(res);

        ISrsHttpResponseReader* br = res->body_reader();
        ASSERT_FALSE(br->eof());

        ssize_t nn = 0; char buf[1024];
        HELPER_ARRAY_INIT(buf, sizeof(buf), 0);
        HELPER_ASSERT_SUCCESS(br->read(buf, sizeof(buf), &nn));
        ASSERT_EQ(2, nn);
        EXPECT_STREQ("OK", buf);
    }

    // Set receive timeout and Kbps ample.
    if (true) {
        MockOnCycleThread4 trd;
        HELPER_ASSERT_SUCCESS(trd.start("127.0.0.1", 8080));

        SrsHttpClient client;
        HELPER_ASSERT_SUCCESS(client.initialize("http", "127.0.0.1", 8080, 1*SRS_UTIME_SECONDS));
        client.set_recv_timeout(1 * SRS_UTIME_SECONDS);
        client.set_header("agent", "srs");

        ISrsHttpMessage* res = NULL;
        HELPER_ASSERT_SUCCESS(client.get("/api/v1", "", &res));
        SrsUniquePtr<ISrsHttpMessage> res_uptr(res);

        ISrsHttpResponseReader* br = res->body_reader();
        ASSERT_FALSE(br->eof());

        ssize_t nn = 0; char buf[1024];
        HELPER_ARRAY_INIT(buf, sizeof(buf), 0);
        HELPER_ASSERT_SUCCESS(br->read(buf, sizeof(buf), &nn));
        ASSERT_EQ(2, nn);
        EXPECT_STREQ("OK", buf);

        client.kbps_sample("SRS", 0);
    }
}

class MockConnectionManager : public ISrsResourceManager
{
public:
    MockConnectionManager() {
    }
    virtual ~MockConnectionManager() {
    }
public:
    virtual void remove(ISrsResource* /*c*/) {
    }
};

VOID TEST(TCPServerTest, ContextUtility)
{
    if (true) {
        SrsThreadContext ctx;

        if (true) {
            SrsContextId cid;
            EXPECT_TRUE(!ctx.set_id(cid.set_value("100")).compare(cid));
        }
        if (true) {
            SrsContextId cid;
            EXPECT_TRUE(!ctx.set_id(cid.set_value("1000")).compare(cid));
        }
        if (true) {
            SrsContextId cid;
            EXPECT_TRUE(!ctx.get_id().compare(cid.set_value("1000")));
        }

        ctx.clear_cid();
        if (true) {
            SrsContextId cid;
            EXPECT_TRUE(!ctx.set_id(cid.set_value("100")).compare(cid));
        }
    }

    SrsContextId cid;
    cid.set_value("100");

    int base_size = 0;
    if (true) {
        errno = 0;
        int size = 0; char buf[1024]; HELPER_ARRAY_INIT(buf, 1024, 0);
        ASSERT_TRUE(srs_log_header(buf, 1024, true, true, "SRS", cid, "Trace", &size));
        base_size = size;
        EXPECT_TRUE(base_size > 0);
    }

    if (true) {
        errno = 0;
        int size = 0; char buf[1024]; HELPER_ARRAY_INIT(buf, 1024, 0);
        ASSERT_TRUE(srs_log_header(buf, 1024, false, true, "SRS", cid, "Trace", &size));
        EXPECT_EQ(base_size, size);
    }

    if (true) {
        errno = 0;
        int size = 0; char buf[1024]; HELPER_ARRAY_INIT(buf, 1024, 0);
        ASSERT_TRUE(srs_log_header(buf, 1024, false, true, NULL, cid, "Trace", &size));
        EXPECT_EQ(base_size - 5, size);
    }

    if (true) {
        errno = 0;
        int size = 0; char buf[1024]; HELPER_ARRAY_INIT(buf, 1024, 0);
        ASSERT_TRUE(srs_log_header(buf, 1024, false, false, NULL, cid, "Trace", &size));
        EXPECT_EQ(base_size - 8, size);
    }

    if (true) {
        MockConnectionManager cm;
        cm.remove(NULL);
    }

    if (true) {
        srs_utime_t to = 1*SRS_UTIME_SECONDS;
        SrsBasicRtmpClient rc("rtmp://127.0.0.1/live/livestream", to, to);
        rc.close();
    }
}

class MockStopSelfThread : public ISrsCoroutineHandler
{
public:
    int r0;
    int r1;
    SrsFastCoroutine trd;
    MockStopSelfThread() : r0(0), r1(0), trd("mock", this) {
    }
    virtual ~MockStopSelfThread() {
    }
    srs_error_t start() {
        return trd.start();
    }
    void stop() {
        trd.stop();
    }
    virtual srs_error_t cycle() {
        r0 = st_thread_join((st_thread_t)trd.trd, NULL);
        r1 = errno;
        return srs_success;
    }
};

VOID TEST(ThreadCriticalTest, ShouldFailWhenStopSelf)
{
    srs_error_t err;
    MockStopSelfThread trd;
    HELPER_EXPECT_SUCCESS(trd.start());

    // Switch to thread cycle, should fail.
    srs_usleep(0);
    EXPECT_EQ(-1, trd.r0);
    EXPECT_EQ(EDEADLK, trd.r1);
}

class MockAsyncReaderThread : public ISrsCoroutineHandler
{
public:
    SrsFastCoroutine trd;
    srs_netfd_t fd;
    MockAsyncReaderThread(srs_netfd_t v) : trd("mock", this), fd(v) {
    }
    virtual ~MockAsyncReaderThread() {
    }
    srs_error_t start() {
        return trd.start();
    }
    void stop() {
        trd.stop();
    }
    virtual srs_error_t cycle() {
        srs_error_t err = srs_success;
        while (true) {
            if ((err = trd.pull()) != srs_success) {
                return err;
            }
            char buf[16] = {0};
            if (st_read((st_netfd_t)fd, buf, sizeof(buf), SRS_UTIME_NO_TIMEOUT) <= 0) {
                break;
            }
        }
        return err;
    }
};

VOID TEST(ThreadCriticalTest, FailIfCloseActiveFD)
{
    srs_error_t err;

    MockTcpHandler h;
    SrsTcpListener l(&h);
    l.set_endpoint(_srs_tmp_host, _srs_tmp_port);
    HELPER_EXPECT_SUCCESS(l.listen());

    SrsTcpClient c0(_srs_tmp_host, _srs_tmp_port, _srs_tmp_timeout);
    HELPER_EXPECT_SUCCESS(c0.connect());

    srs_usleep(30 * SRS_UTIME_MILLISECONDS);
    EXPECT_TRUE(h.fd != NULL);

    MockAsyncReaderThread trd0(h.fd);
    HELPER_EXPECT_SUCCESS(trd0.start());

    MockAsyncReaderThread trd1(h.fd);
    HELPER_EXPECT_SUCCESS(trd1.start());

    // Wait for all threads to run.
    srs_usleep(10 * SRS_UTIME_MILLISECONDS);

    // Should fail when close, because there is 2 threads reading fd.
    int r0 = st_netfd_close((st_netfd_t)h.fd);
    EXPECT_EQ(-1, r0);
    EXPECT_EQ(EBUSY, errno);

    // Stop thread1, still fail because thread0 is reading fd.
    trd1.stop();
    r0 = st_netfd_close((st_netfd_t)h.fd);
    EXPECT_EQ(-1, r0);
    EXPECT_EQ(EBUSY, errno);

    // Stop thread0, should success, no threads is reading fd.
    trd0.stop();
    r0 = st_netfd_close((st_netfd_t)h.fd);
    EXPECT_EQ(0, r0);

    // Set fd to NULL to avoid close fail for EBADF.
    h.fd = NULL;
}

class MockFailedTcpHandler : public ISrsTcpHandler
{
public:
	int connection_count;
public:
	MockFailedTcpHandler() {
        connection_count = 0;
	}
	virtual ~MockFailedTcpHandler() {
	}
public:
    virtual srs_error_t on_tcp_client(ISrsListener *listener, srs_netfd_t stfd)
    {
        srs_close_stfd(stfd);
        connection_count++;
        return srs_error_new(ERROR_SYSTEM_ASSERT_FAILED, "Intentional failure for testing error handling");
    }
};

VOID TEST(TCPServerTest, ListenerContinuesToAcceptAfterError)
{
    srs_error_t err;

    MockFailedTcpHandler h;
    SrsTcpListener l(&h);
    l.set_endpoint(_srs_tmp_host, _srs_tmp_port);

    HELPER_EXPECT_SUCCESS(l.listen());

    // Simulate multiple failed connection attempts
    const int num_attempts = 3;
    for (int i = 0; i < num_attempts; i++)
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_TRUE(sockfd > 0);

        struct sockaddr_in server_addr;
        memset(&server_addr, 0, sizeof(server_addr));
        server_addr.sin_family = AF_INET;
        server_addr.sin_addr.s_addr = inet_addr(_srs_tmp_host.c_str());
        server_addr.sin_port = htons(_srs_tmp_port);

        int ret = connect(sockfd, (struct sockaddr *)&server_addr, sizeof(server_addr));
        ASSERT_TRUE(ret == 0);

        close(sockfd);
        srs_usleep(10 * SRS_UTIME_MILLISECONDS); // Wait for listener to process the connection
    }

    EXPECT_EQ(h.connection_count, num_attempts);

    l.close();

}

class MockFailedUdpHandler : public ISrsUdpHandler
{
public:
    int packet_count;

public:
    MockFailedUdpHandler()
    {
        packet_count = 0;
    }
    virtual ~MockFailedUdpHandler()
    {
    }

public:
    virtual srs_error_t on_udp_packet(const sockaddr *from, const int fromlen, char *buf, int nb_buf)
    {
        packet_count++;
        return srs_error_new(ERROR_SYSTEM_ASSERT_FAILED, "Intentional failure for testing UDP error handling");
    }
};

VOID TEST(UDPServerTest, ListenerContinuesToReceiveAfterError)
{
    srs_error_t err;

    MockFailedUdpHandler h;
    SrsUdpListener l(&h);
    l.set_endpoint(_srs_tmp_host, _srs_tmp_port);

    HELPER_EXPECT_SUCCESS(l.listen());

    // Create a UDP socket to send packets to the listener
    int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_TRUE(sockfd > 0);

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = inet_addr(_srs_tmp_host.c_str());
    server_addr.sin_port = htons(_srs_tmp_port);

    // Send multiple failed packet attempts
    const int num_attempts = 3;
    const char *test_data = "test data";
    int data_len = strlen(test_data);
    for (int i = 0; i < num_attempts; i++)
    {
        int ret = sendto(sockfd, test_data, data_len, 0, (struct sockaddr *)&server_addr, sizeof(server_addr));
        ASSERT_TRUE(ret == data_len);

        srs_usleep(10 * SRS_UTIME_MILLISECONDS); // Wait for listener to process the packet
    }

    EXPECT_EQ(h.packet_count, num_attempts);

    close(sockfd);
    l.close();
}
