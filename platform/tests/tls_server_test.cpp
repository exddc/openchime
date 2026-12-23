#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "doctest.h"
#include "oc/http/http.h"
#include "oc/http/json_http.h"
#include "oc/http/product_routes.h"
#include "oc/http/tls_server.h"
#include "oc/json/json.h"
#include "test_support.h"

namespace {

class PingRoutes final : public oc::http::ProductRoutes {
  public:
    void Register(oc::http::HttpRouter &router) override {
        router.SetMethodNotAllowed(oc::http::JsonHttpError(405, "method_not_allowed"));
        router.SetNotFound(oc::http::JsonHttpError(404, "not_found"));
        router.Add("GET", "/api/v1/ping", [](const oc::http::HttpRequest &) {
            return oc::http::JsonHttpBody(200, oc::json::JsonValue::Object({
                                                   {"ok", oc::json::JsonValue::Bool(true)},
                                               }));
        });
    }
};

std::string TlsExchange(const std::string &bind_address, int port, const std::string &request,
                        std::chrono::seconds timeout = std::chrono::seconds(5)) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);

    timeval timeout_tv{};
    timeout_tv.tv_sec = static_cast<time_t>(timeout.count());
    timeout_tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout_tv, sizeof(timeout_tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout_tv, sizeof(timeout_tv));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    REQUIRE(inet_pton(AF_INET, bind_address.c_str(), &address.sin_addr) == 1);
    REQUIRE(connect(fd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) == 0);

    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    REQUIRE(ctx != nullptr);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);

    SSL *ssl = SSL_new(ctx);
    REQUIRE(ssl != nullptr);
    SSL_set_fd(ssl, fd);
    REQUIRE(SSL_connect(ssl) == 1);

    std::size_t offset = 0;
    while (offset < request.size()) {
        const int written =
            SSL_write(ssl, request.data() + offset,
                      static_cast<int>(std::min(request.size() - offset, static_cast<std::size_t>(2048))));
        REQUIRE(written > 0);
        offset += static_cast<std::size_t>(written);
    }

    std::string response;
    std::array<char, 2048> buffer{};
    for (;;) {
        const int bytes = SSL_read(ssl, buffer.data(), static_cast<int>(buffer.size()));
        if (bytes <= 0) {
            break;
        }
        response.append(buffer.data(), static_cast<std::size_t>(bytes));
    }

    SSL_shutdown(ssl);
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    close(fd);
    return response;
}

class TlsClient {
  public:
    explicit TlsClient(int port, int receive_buffer_bytes = 0) {
        fd_ = socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            return;
        }
        timeval timeout_tv{};
        timeout_tv.tv_sec = 5;
        setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout_tv, sizeof(timeout_tv));
        setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout_tv, sizeof(timeout_tv));
        if (receive_buffer_bytes > 0) {
            setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &receive_buffer_bytes, sizeof(receive_buffer_bytes));
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(port));
        inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        if (connect(fd_, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) != 0) {
            return;
        }

        ctx_ = SSL_CTX_new(TLS_client_method());
        if (ctx_ == nullptr) {
            return;
        }
        SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, nullptr);
        ssl_ = SSL_new(ctx_);
        if (ssl_ == nullptr) {
            return;
        }
        SSL_set_fd(ssl_, fd_);
        connected_ = SSL_connect(ssl_) == 1;
    }

    ~TlsClient() {
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
        }
        if (ctx_ != nullptr) {
            SSL_CTX_free(ctx_);
        }
        if (fd_ >= 0) {
            close(fd_);
        }
    }

    TlsClient(const TlsClient &) = delete;
    TlsClient &operator=(const TlsClient &) = delete;

    bool connected() const { return connected_; }

    bool Write(std::string_view data) {
        std::size_t offset = 0;
        while (offset < data.size()) {
            const int written = SSL_write(ssl_, data.data() + offset, static_cast<int>(data.size() - offset));
            if (written <= 0) {
                return false;
            }
            offset += static_cast<std::size_t>(written);
        }
        return true;
    }

    std::string ReadAll(std::size_t chunk_bytes = 2048, std::chrono::milliseconds pause = {}) {
        std::string received;
        std::string buffer(chunk_bytes, '\0');
        for (;;) {
            const int bytes = SSL_read(ssl_, buffer.data(), static_cast<int>(buffer.size()));
            if (bytes <= 0) {
                return received;
            }
            received.append(buffer.data(), static_cast<std::size_t>(bytes));
            if (pause.count() > 0) {
                std::this_thread::sleep_for(pause);
            }
        }
    }

  private:
    int fd_ = -1;
    SSL_CTX *ctx_ = nullptr;
    SSL *ssl_ = nullptr;
    bool connected_ = false;
};

std::string ResponseBody(const std::string &response) {
    const auto headers_end = response.find("\r\n\r\n");
    return headers_end == std::string::npos ? std::string() : response.substr(headers_end + 4);
}

oc::http::TlsServerConfig TimeoutTestConfig(const std::filesystem::path &dir,
                                            std::chrono::milliseconds request_timeout) {
    oc::http::TlsServerConfig config;
    config.bind_address = "127.0.0.1";
    config.port = 0;
    config.cert_path = (dir / "cert.pem").string();
    config.key_path = (dir / "key.pem").string();
    config.request_timeout = request_timeout;
    return config;
}

oc::http::HttpResponse BodySizeResponse(const oc::http::HttpRequest &request) {
    oc::http::HttpResponse response;
    response.status = 200;
    response.content_type = "text/plain";
    response.body = std::to_string(request.body.size());
    return response;
}

std::string CertificateSubject(const std::string &cert_path, int nid) {
    FILE *file = std::fopen(cert_path.c_str(), "r");
    REQUIRE(file != nullptr);
    X509 *cert = PEM_read_X509(file, nullptr, nullptr, nullptr);
    std::fclose(file);
    REQUIRE(cert != nullptr);
    char text[256] = {};
    const int n = X509_NAME_get_text_by_NID(X509_get_subject_name(cert), nid, text, sizeof(text));
    X509_free(cert);
    if (n < 0) {
        return {};
    }
    return std::string(text);
}

std::string CertificateOrganization(const std::string &cert_path) {
    return CertificateSubject(cert_path, NID_organizationName);
}

std::string CertificateCommonName(const std::string &cert_path) {
    return CertificateSubject(cert_path, NID_commonName);
}

bool CertificateValidAt(const std::string &cert_path, std::time_t when) {
    FILE *file = std::fopen(cert_path.c_str(), "r");
    REQUIRE(file != nullptr);
    X509 *cert = PEM_read_X509(file, nullptr, nullptr, nullptr);
    std::fclose(file);
    REQUIRE(cert != nullptr);
    const bool valid =
        X509_cmp_time(X509_get0_notBefore(cert), &when) < 0 && X509_cmp_time(X509_get0_notAfter(cert), &when) > 0;
    X509_free(cert);
    return valid;
}

void ReissueCertificate(const oc::http::TlsServerConfig &config, std::time_t issue_time) {
    FILE *cert_file = std::fopen(config.cert_path.c_str(), "r");
    REQUIRE(cert_file != nullptr);
    X509 *cert = PEM_read_X509(cert_file, nullptr, nullptr, nullptr);
    std::fclose(cert_file);
    REQUIRE(cert != nullptr);
    FILE *key_file = std::fopen(config.key_path.c_str(), "r");
    REQUIRE(key_file != nullptr);
    EVP_PKEY *key = PEM_read_PrivateKey(key_file, nullptr, nullptr, nullptr);
    std::fclose(key_file);
    REQUIRE(key != nullptr);

    REQUIRE(X509_time_adj_ex(X509_getm_notBefore(cert), 0, 0, &issue_time) != nullptr);
    REQUIRE(X509_time_adj_ex(X509_getm_notAfter(cert), 365 * 10, 0, &issue_time) != nullptr);
    REQUIRE(X509_sign(cert, key, EVP_sha256()) != 0);
    cert_file = std::fopen(config.cert_path.c_str(), "w");
    REQUIRE(cert_file != nullptr);
    CHECK(PEM_write_X509(cert_file, cert) == 1);
    std::fclose(cert_file);
    EVP_PKEY_free(key);
    X509_free(cert);
}

std::string ReadFile(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

oc::http::TlsServerConfig CertTestConfig(const std::filesystem::path &dir, const std::string &organization,
                                         const std::string &common_name) {
    oc::http::TlsServerConfig config;
    config.bind_address = "127.0.0.1";
    config.port = 0;
    config.cert_path = (dir / "cert.pem").string();
    config.key_path = (dir / "key.pem").string();
    config.cert_organization = organization;
    config.cert_common_name = common_name;
    return config;
}

void StartAndStop(oc::logging::Logger &logger, const oc::http::TlsServerConfig &config) {
    oc::http::TlsServer server(logger, config,
                               [](const oc::http::HttpRequest &) { return oc::http::JsonHttpError(404, "not_found"); });
    REQUIRE(server.Start());
    server.Stop();
}

} // namespace

TEST_SUITE("tls_server") {
    TEST_CASE("serves a product-registered ping route and stops") {
        const ScopedTempDir tmp;
        NullLogger logger;
        oc::http::HttpRouter router;
        PingRoutes ping;
        ping.Register(router);

        oc::http::TlsServerConfig config;
        config.bind_address = "127.0.0.1";
        config.port = 0;
        config.cert_path = (tmp.path() / "cert.pem").string();
        config.key_path = (tmp.path() / "key.pem").string();
        config.cert_common_name = "localhost";

        oc::http::TlsServer server(
            logger, config, [&router](const oc::http::HttpRequest &request) { return router.Dispatch(request); });

        REQUIRE(server.Start());
        CHECK(server.port() > 0);
        CHECK(CertificateOrganization(config.cert_path).empty());

        const std::string ok =
            TlsExchange("127.0.0.1", server.port(), "GET /api/v1/ping HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        CHECK(ok.find("HTTP/1.1 200 OK\r\n") == 0);
        CHECK(ok.find("Connection: close\r\n") != std::string::npos);
        const auto parsed = oc::json::ParseJson(ok.substr(ok.find("\r\n\r\n") + 4));
        REQUIRE(parsed.success);
        const auto ok_field = oc::json::GetObjectField(parsed.value, "ok");
        REQUIRE(ok_field.has_value());
        bool ping_ok = false;
        REQUIRE(ok_field->AsBool(&ping_ok));
        CHECK(ping_ok);

        const std::string bad = TlsExchange("127.0.0.1", server.port(), "GET / HTTP/2.0\r\n\r\n");
        CHECK(bad.find("HTTP/1.1 400 Bad Request\r\n") == 0);

        server.Stop();
        server.Stop();
    }

    TEST_CASE("Stop returns promptly when a client stalls in the TLS handshake") {
        const ScopedTempDir tmp;
        NullLogger logger;
        oc::http::HttpRouter router;
        PingRoutes ping;
        ping.Register(router);

        oc::http::TlsServerConfig config;
        config.bind_address = "127.0.0.1";
        config.port = 0;
        config.cert_path = (tmp.path() / "cert.pem").string();
        config.key_path = (tmp.path() / "key.pem").string();

        oc::http::TlsServer server(
            logger, config, [&router](const oc::http::HttpRequest &request) { return router.Dispatch(request); });
        REQUIRE(server.Start());

        int fd = socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(fd >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(server.port()));
        REQUIRE(inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1);
        REQUIRE(connect(fd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        const auto started = std::chrono::steady_clock::now();
        server.Stop();
        const auto elapsed = std::chrono::steady_clock::now() - started;
        CHECK(elapsed < std::chrono::seconds(1));
        close(fd);
    }

    TEST_CASE("returns HTTP 500 when the request handler throws") {
        const ScopedTempDir tmp;
        NullLogger logger;
        oc::http::TlsServerConfig config;
        config.bind_address = "127.0.0.1";
        config.port = 0;
        config.cert_path = (tmp.path() / "cert.pem").string();
        config.key_path = (tmp.path() / "key.pem").string();

        oc::http::TlsServer server(logger, config, [](const oc::http::HttpRequest &) -> oc::http::HttpResponse {
            throw std::runtime_error("handler boom");
        });
        REQUIRE(server.Start());

        const std::string response =
            TlsExchange("127.0.0.1", server.port(), "GET /api/v1/ping HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        CHECK(response.find("HTTP/1.1 500 Internal Server Error\r\n") == 0);
        CHECK(response.find("Connection: close\r\n") != std::string::npos);
        CHECK(response.find("\"error\":\"internal_error\"") != std::string::npos);
        server.Stop();
    }

    TEST_CASE("returns HTTP 500 when the request handler throws an unknown exception") {
        const ScopedTempDir tmp;
        NullLogger logger;
        oc::http::TlsServerConfig config;
        config.bind_address = "127.0.0.1";
        config.port = 0;
        config.cert_path = (tmp.path() / "cert.pem").string();
        config.key_path = (tmp.path() / "key.pem").string();

        oc::http::TlsServer server(logger, config,
                                   [](const oc::http::HttpRequest &) -> oc::http::HttpResponse { throw 42; });
        REQUIRE(server.Start());

        const std::string response =
            TlsExchange("127.0.0.1", server.port(), "GET /api/v1/ping HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        CHECK(response.find("HTTP/1.1 500 Internal Server Error\r\n") == 0);
        server.Stop();
    }

    TEST_CASE("returns HTTP 500 when the slow-request predicate throws") {
        const ScopedTempDir tmp;
        NullLogger logger;
        oc::http::HttpRouter router;
        PingRoutes ping;
        ping.Register(router);

        oc::http::TlsServerConfig config;
        config.bind_address = "127.0.0.1";
        config.port = 0;
        config.cert_path = (tmp.path() / "cert.pem").string();
        config.key_path = (tmp.path() / "key.pem").string();

        oc::http::TlsServer server(
            logger, config, [&router](const oc::http::HttpRequest &request) { return router.Dispatch(request); },
            [](const oc::http::HttpRequest &) -> bool { throw std::runtime_error("predicate boom"); });
        REQUIRE(server.Start());

        const std::string response =
            TlsExchange("127.0.0.1", server.port(), "GET /api/v1/ping HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        CHECK(response.find("HTTP/1.1 500 Internal Server Error\r\n") == 0);
        CHECK(response.find("HTTP/1.1 200 OK\r\n") == std::string::npos);
        server.Stop();
    }

    TEST_CASE("self-signed certificate uses the configured organization") {
        const ScopedTempDir tmp;
        NullLogger logger;
        oc::http::TlsServerConfig config;
        config.bind_address = "127.0.0.1";
        config.port = 0;
        config.cert_path = (tmp.path() / "cert.pem").string();
        config.key_path = (tmp.path() / "key.pem").string();
        config.cert_organization = "Acme Bell Co";
        config.cert_common_name = "acme.local";

        oc::http::TlsServer server(
            logger, config, [](const oc::http::HttpRequest &) { return oc::http::JsonHttpError(404, "not_found"); });
        REQUIRE(server.Start());
        CHECK(CertificateOrganization(config.cert_path) == "Acme Bell Co");
        server.Stop();
    }

    TEST_CASE("regenerates a generated certificate when the common name changes") {
        const ScopedTempDir tmp;
        NullLogger logger;
        StartAndStop(logger, CertTestConfig(tmp.path(), "OpenChime", "chime.local"));
        const auto config = CertTestConfig(tmp.path(), "OpenChime", "ring.local");
        StartAndStop(logger, config);
        CHECK(CertificateCommonName(config.cert_path) == "ring.local");
    }

    TEST_CASE("keeps a certificate with the configured common name") {
        const ScopedTempDir tmp;
        NullLogger logger;
        const auto config = CertTestConfig(tmp.path(), "OpenChime", "chime.local");
        StartAndStop(logger, config);
        const std::string first = ReadFile(config.cert_path);
        StartAndStop(logger, config);
        CHECK(ReadFile(config.cert_path) == first);
    }

    TEST_CASE("certificate generated before time sync is valid once the clock is set") {
        const ScopedTempDir tmp;
        NullLogger logger;
        auto config = CertTestConfig(tmp.path(), "OpenChime", "chime.local");
        config.now = [] { return std::time_t{30}; };
        StartAndStop(logger, config);
        CHECK(CertificateValidAt(config.cert_path, 1798761600));

        const std::string first = ReadFile(config.cert_path);
        config.now = [] { return std::time_t{1798761600}; };
        StartAndStop(logger, config);
        CHECK(ReadFile(config.cert_path) == first);
    }

    TEST_CASE("replaces a certificate issued in 1970 even before time sync") {
        const ScopedTempDir tmp;
        NullLogger logger;
        auto config = CertTestConfig(tmp.path(), "OpenChime", "chime.local");
        StartAndStop(logger, config);
        ReissueCertificate(config, 30);
        REQUIRE_FALSE(CertificateValidAt(config.cert_path, 1798761600));

        config.now = [] { return std::time_t{30}; };
        StartAndStop(logger, config);
        CHECK(CertificateValidAt(config.cert_path, 1798761600));
    }

    TEST_CASE("keeps a certificate from another organization") {
        const ScopedTempDir tmp;
        NullLogger logger;
        StartAndStop(logger, CertTestConfig(tmp.path(), "Someone Else", "custom.example"));
        const auto config = CertTestConfig(tmp.path(), "OpenChime", "chime.local");
        StartAndStop(logger, config);
        CHECK(CertificateCommonName(config.cert_path) == "custom.example");
    }

    TEST_CASE("writes generated key with mode 0600 and supports bare relative paths") {
        const ScopedTempDir tmp;
        NullLogger logger;

        const auto original_cwd = std::filesystem::current_path();
        std::filesystem::current_path(tmp.path());
        struct RestoreCwd {
            std::filesystem::path dir;
            ~RestoreCwd() { std::filesystem::current_path(dir); }
        } restore{original_cwd};

        oc::http::TlsServerConfig config;
        config.bind_address = "127.0.0.1";
        config.port = 0;
        config.cert_path = "cert.pem";
        config.key_path = "key.pem";
        config.cert_common_name = "localhost";

        StartAndStop(logger, config);

        struct stat key_st = {};
        REQUIRE(stat((tmp.path() / "key.pem").c_str(), &key_st) == 0);
        CHECK((key_st.st_mode & 0777) == 0600);

        struct stat cert_st = {};
        REQUIRE(stat((tmp.path() / "cert.pem").c_str(), &cert_st) == 0);
        CHECK((cert_st.st_mode & 0777) == 0644);
    }

    TEST_CASE("fails to start when certificate and private key do not match") {
        const ScopedTempDir tmp;
        NullLogger logger;
        const auto dir_a = tmp.path() / "a";
        const auto dir_b = tmp.path() / "b";
        StartAndStop(logger, CertTestConfig(dir_a, "OpenChime", "a.local"));
        StartAndStop(logger, CertTestConfig(dir_b, "OpenChime", "b.local"));

        oc::http::TlsServerConfig mismatched;
        mismatched.bind_address = "127.0.0.1";
        mismatched.port = 0;
        mismatched.cert_path = (dir_a / "cert.pem").string();
        mismatched.key_path = (dir_b / "key.pem").string();

        oc::http::TlsServer server(logger, mismatched, [](const oc::http::HttpRequest &) {
            return oc::http::JsonHttpError(404, "not_found");
        });
        CHECK_FALSE(server.Start());
    }

    TEST_CASE("enforces total request deadline against slowloris trickle clients") {
        const ScopedTempDir tmp;
        NullLogger logger;
        oc::http::HttpRouter router;
        PingRoutes ping;
        ping.Register(router);

        oc::http::TlsServerConfig config;
        config.bind_address = "127.0.0.1";
        config.port = 0;
        config.cert_path = (tmp.path() / "cert.pem").string();
        config.key_path = (tmp.path() / "key.pem").string();
        config.request_timeout = std::chrono::milliseconds(350);

        oc::http::TlsServer server(
            logger, config, [&router](const oc::http::HttpRequest &request) { return router.Dispatch(request); });
        REQUIRE(server.Start());

        auto trickle_client = [port = server.port()]() {
            int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) {
                return std::string("socket_failed");
            }
            timeval timeout_tv{};
            timeout_tv.tv_sec = 2;
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout_tv, sizeof(timeout_tv));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout_tv, sizeof(timeout_tv));

            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(static_cast<uint16_t>(port));
            inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
            if (connect(fd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) != 0) {
                close(fd);
                return std::string("connect_failed");
            }

            SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
            SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
            SSL *ssl = SSL_new(ctx);
            SSL_set_fd(ssl, fd);
            std::string received;
            if (SSL_connect(ssl) == 1) {
                const std::string slow_header = "GET /api/v1/ping HTTP/1.1\r\nX-Slow: ";
                for (const char c : slow_header) {
                    if (SSL_write(ssl, &c, 1) <= 0) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(40));
                }
                std::array<char, 256> buf{};
                const int n = SSL_read(ssl, buf.data(), static_cast<int>(buf.size()));
                if (n > 0) {
                    received.assign(buf.data(), static_cast<std::size_t>(n));
                }
            }
            SSL_shutdown(ssl);
            SSL_free(ssl);
            SSL_CTX_free(ctx);
            close(fd);
            return received;
        };

        std::string slow_resp_1;
        std::string slow_resp_2;
        std::thread t1([&]() { slow_resp_1 = trickle_client(); });
        std::thread t2([&]() { slow_resp_2 = trickle_client(); });

        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        const auto started = std::chrono::steady_clock::now();
        const std::string ok =
            TlsExchange("127.0.0.1", server.port(), "GET /api/v1/ping HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        const auto elapsed = std::chrono::steady_clock::now() - started;

        t1.join();
        t2.join();

        CHECK(ok.find("HTTP/1.1 200 OK\r\n") == 0);
        CHECK(elapsed < std::chrono::seconds(3));
        CHECK(slow_resp_1.empty());
        CHECK(slow_resp_2.empty());

        std::atomic<bool> stop_trickle{false};
        auto raw_tcp_trickle_client = [port = server.port(), &stop_trickle]() {
            int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) {
                return false;
            }
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(static_cast<uint16_t>(port));
            inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
            if (connect(fd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) != 0) {
                close(fd);
                return false;
            }
            const std::array<uint8_t, 6> record_start = {0x16, 0x03, 0x01, 0x40, 0x00, 0x01};
            const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            for (std::size_t sent = 0; !stop_trickle.load() && std::chrono::steady_clock::now() < give_up; ++sent) {
                const uint8_t byte = sent < record_start.size() ? record_start[sent] : 0x00;
                if (send(fd, &byte, 1, 0) <= 0) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            close(fd);
            return true;
        };

        std::thread r1(raw_tcp_trickle_client);
        std::thread r2(raw_tcp_trickle_client);
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        const auto raw_started = std::chrono::steady_clock::now();
        const std::string ok_after_raw =
            TlsExchange("127.0.0.1", server.port(), "GET /api/v1/ping HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        const auto raw_elapsed = std::chrono::steady_clock::now() - raw_started;
        stop_trickle.store(true);
        r1.join();
        r2.join();

        CHECK(ok_after_raw.find("HTTP/1.1 200 OK\r\n") == 0);
        CHECK(raw_elapsed < std::chrono::seconds(2));
        server.Stop();
    }

    TEST_CASE("accepts a slow but steady upload that outlasts the request timeout") {
        const ScopedTempDir tmp;
        NullLogger logger;
        const auto config = TimeoutTestConfig(tmp.path(), std::chrono::milliseconds(300));
        oc::http::TlsServer server(logger, config, BodySizeResponse);
        REQUIRE(server.Start());

        TlsClient client(server.port());
        REQUIRE(client.connected());
        const auto started = std::chrono::steady_clock::now();
        REQUIRE(client.Write("PUT /upload HTTP/1.1\r\nContent-Length: 65536\r\n\r\n"));
        const std::string chunk(4096, 'a');
        for (int i = 0; i < 16; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            REQUIRE(client.Write(chunk));
        }
        const auto upload_elapsed = std::chrono::steady_clock::now() - started;
        const std::string response = client.ReadAll();

        CHECK(upload_elapsed > config.request_timeout);
        CHECK(response.find("HTTP/1.1 200 OK\r\n") == 0);
        CHECK(ResponseBody(response) == "65536");
        server.Stop();
    }

    TEST_CASE("cuts off a stalled or too slow request body") {
        const ScopedTempDir tmp;
        NullLogger logger;
        const auto config = TimeoutTestConfig(tmp.path(), std::chrono::milliseconds(300));
        oc::http::TlsServer server(logger, config, BodySizeResponse);
        REQUIRE(server.Start());

        SUBCASE("stalled body") {
            TlsClient client(server.port());
            REQUIRE(client.connected());
            REQUIRE(client.Write("PUT /upload HTTP/1.1\r\nContent-Length: 65536\r\n\r\n" + std::string(4096, 'a')));
            const auto started = std::chrono::steady_clock::now();
            const std::string response = client.ReadAll();
            const auto elapsed = std::chrono::steady_clock::now() - started;

            CHECK(response.empty());
            CHECK(elapsed < std::chrono::milliseconds(1500));
        }

        SUBCASE("body trickled below the minimum rate") {
            TlsClient client(server.port());
            REQUIRE(client.connected());
            REQUIRE(client.Write("PUT /upload HTTP/1.1\r\nContent-Length: 4096\r\n\r\n"));
            const std::string chunk(64, 'a');
            const auto started = std::chrono::steady_clock::now();
            for (int i = 0; i < 30 && client.Write(chunk); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            const std::string response = client.ReadAll();
            const auto elapsed = std::chrono::steady_clock::now() - started;

            CHECK(response.empty());
            CHECK(elapsed < std::chrono::milliseconds(1500));
        }
        server.Stop();
    }

    TEST_CASE("keeps writing to a slow steady reader and cuts off a stalled reader") {
        const ScopedTempDir tmp;
        NullLogger logger;
        const auto config = TimeoutTestConfig(tmp.path(), std::chrono::milliseconds(500));
        constexpr std::size_t kBodyBytes = 4 * 1024 * 1024;
        oc::http::TlsServer server(logger, config, [](const oc::http::HttpRequest &) {
            oc::http::HttpResponse response;
            response.status = 200;
            response.content_type = "application/octet-stream";
            response.body.assign(kBodyBytes, 'x');
            return response;
        });
        REQUIRE(server.Start());
        const std::string request = "GET /large HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";

        SUBCASE("slow steady reader") {
            TlsClient client(server.port());
            REQUIRE(client.connected());
            REQUIRE(client.Write(request));
            const auto started = std::chrono::steady_clock::now();
            const std::string response = client.ReadAll(16384, std::chrono::milliseconds(5));
            const auto elapsed = std::chrono::steady_clock::now() - started;

            CHECK(elapsed > config.request_timeout);
            CHECK(response.find("HTTP/1.1 200 OK\r\n") == 0);
            CHECK(ResponseBody(response).size() == kBodyBytes);
        }

        SUBCASE("reader that stops reading") {
            TlsClient client(server.port(), 16 * 1024);
            REQUIRE(client.connected());
            REQUIRE(client.Write(request));
            std::this_thread::sleep_for(config.request_timeout * 2);
            const std::string response = client.ReadAll();

            CHECK(ResponseBody(response).size() < kBodyBytes);
        }
        server.Stop();
    }

    TEST_CASE("sets FD_CLOEXEC so spawned children do not inherit listen socket") {
        const ScopedTempDir tmp;
        NullLogger logger;
        const auto config = CertTestConfig(tmp.path(), "OpenChime", "chime.local");
        oc::http::TlsServer server(
            logger, config, [](const oc::http::HttpRequest &) { return oc::http::JsonHttpError(404, "not_found"); });
        REQUIRE(server.Start());
        const int port = server.port();

        int exec_pipe[2] = {-1, -1};
        REQUIRE(pipe(exec_pipe) == 0);
        REQUIRE(fcntl(exec_pipe[1], F_SETFD, FD_CLOEXEC) == 0);

        const pid_t child = fork();
        REQUIRE(child >= 0);
        if (child == 0) {
            close(exec_pipe[0]);
            execl(OC_PROCESS_HELPER, "oc_process_helper", "sleep-ms", "3000", static_cast<char *>(nullptr));
            const char fail = 'E';
            (void)write(exec_pipe[1], &fail, 1);
            _exit(127);
        }

        close(exec_pipe[1]);
        char exec_status = 0;
        const ssize_t exec_bytes = read(exec_pipe[0], &exec_status, 1);
        close(exec_pipe[0]);
        REQUIRE(exec_bytes == 0);

        server.Stop();

        int probe_fd = socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(probe_fd >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(port));
        REQUIRE(inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1);
        const int bind_rc = bind(probe_fd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address));
        close(probe_fd);

        kill(child, SIGTERM);
        int status = 0;
        waitpid(child, &status, 0);

        CHECK(bind_rc == 0);
    }

    TEST_CASE("supports repeated Start and Stop cycles cleanly") {
        const ScopedTempDir tmp;
        NullLogger logger;
        oc::http::HttpRouter router;
        PingRoutes ping;
        ping.Register(router);

        const auto config = CertTestConfig(tmp.path(), "OpenChime", "chime.local");
        oc::http::TlsServer server(
            logger, config, [&router](const oc::http::HttpRequest &request) { return router.Dispatch(request); });

        for (int cycle = 0; cycle < 3; ++cycle) {
            REQUIRE(server.Start());
            CHECK(server.port() > 0);
            const std::string ok =
                TlsExchange("127.0.0.1", server.port(), "GET /api/v1/ping HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            CHECK(ok.find("HTTP/1.1 200 OK\r\n") == 0);
            server.Stop();
        }
    }
}
