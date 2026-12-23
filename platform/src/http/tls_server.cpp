#include "oc/http/tls_server.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "oc/http/http.h"
#include "oc/http/json_http.h"
#include "oc/logging/logger.h"
#include "oc/util/filesystem.h"

namespace oc::http {
namespace {

template <typename T, void (*Deleter)(T *)> struct OpenSslDeleter {
    void operator()(T *ptr) const {
        if (ptr != nullptr) {
            Deleter(ptr);
        }
    }
};

using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, OpenSslDeleter<EVP_PKEY_CTX, EVP_PKEY_CTX_free>>;
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, OpenSslDeleter<EVP_PKEY, EVP_PKEY_free>>;
using X509Ptr = std::unique_ptr<X509, OpenSslDeleter<X509, X509_free>>;
using BioPtr = std::unique_ptr<BIO, OpenSslDeleter<BIO, BIO_free_all>>;

bool SetCloseOnExec(int fd) {
    const int flags = fcntl(fd, F_GETFD);
    if (flags < 0) {
        return false;
    }
    return fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

bool SetNonBlocking(int fd, bool non_blocking) {
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return false;
    }
    const int updated = non_blocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return fcntl(fd, F_SETFL, updated) == 0;
}

bool CreateWakeupPipe(int fds[2]) {
#ifdef __linux__
    return pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0;
#else
    if (pipe(fds) != 0) {
        return false;
    }
    if (!SetCloseOnExec(fds[0]) || !SetCloseOnExec(fds[1]) || !SetNonBlocking(fds[0], true) ||
        !SetNonBlocking(fds[1], true)) {
        close(fds[0]);
        close(fds[1]);
        fds[0] = -1;
        fds[1] = -1;
        return false;
    }
    return true;
#endif
}

bool WaitForSslIo(int fd, int ssl_error, std::chrono::steady_clock::time_point deadline) {
    short events = 0;
    if (ssl_error == SSL_ERROR_WANT_READ) {
        events = POLLIN;
    } else if (ssl_error == SSL_ERROR_WANT_WRITE) {
        events = POLLOUT;
    } else {
        return false;
    }

    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;
        }
        const auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int timeout_ms = static_cast<int>(std::clamp<std::int64_t>(remaining_ms, 1, 60000));
        pollfd pfd = {};
        pfd.fd = fd;
        pfd.events = events;
        const int rc = poll(&pfd, 1, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (rc == 0) {
            continue;
        }
        if ((pfd.revents & POLLNVAL) != 0) {
            return false;
        }
        return true;
    }
}

bool SslAcceptWithDeadline(SSL *ssl, int fd, std::chrono::steady_clock::time_point deadline) {
    for (;;) {
        const int rc = SSL_accept(ssl);
        if (rc == 1) {
            return true;
        }
        if (!WaitForSslIo(fd, SSL_get_error(ssl, rc), deadline)) {
            return false;
        }
    }
}

int SslReadWithDeadline(SSL *ssl, int fd, char *buffer, int length, std::chrono::steady_clock::time_point deadline) {
    for (;;) {
        const int bytes = SSL_read(ssl, buffer, length);
        if (bytes > 0) {
            return bytes;
        }
        const int ssl_error = SSL_get_error(ssl, bytes);
        if (ssl_error == SSL_ERROR_ZERO_RETURN) {
            return 0;
        }
        if (!WaitForSslIo(fd, ssl_error, deadline)) {
            return -1;
        }
    }
}

bool WriteAllSsl(SSL *ssl, int fd, const std::string &data, std::chrono::milliseconds stall_timeout) {
    std::size_t offset = 0;
    auto deadline = std::chrono::steady_clock::now() + stall_timeout;
    while (offset < data.size()) {
        const int chunk = static_cast<int>(std::min<std::size_t>(data.size() - offset, 16384));
        const int written = SSL_write(ssl, data.data() + offset, chunk);
        if (written > 0) {
            offset += static_cast<std::size_t>(written);
            deadline = std::chrono::steady_clock::now() + stall_timeout;
            continue;
        }
        if (!WaitForSslIo(fd, SSL_get_error(ssl, written), deadline)) {
            return false;
        }
    }
    return true;
}

std::string SubjectText(X509 *cert, int nid) {
    char text[256] = {};
    if (X509_NAME_get_text_by_NID(X509_get_subject_name(cert), nid, text, sizeof(text)) < 0) {
        return {};
    }
    return text;
}

// 2026-01-01T00:00:00Z. Devices without a real-time clock start in 1970 until time sync completes.
constexpr std::time_t kEarliestIssueTime = 1767225600;

// True for a certificate this server generated (self-signed, same organization) that has expired or whose CN differs
// from common_name.
bool IsStaleGeneratedCertificate(const std::string &cert_path, const std::string &organization,
                                 const std::string &common_name, std::time_t issue_time) {
    FILE *file = std::fopen(cert_path.c_str(), "r");
    if (file == nullptr) {
        return false;
    }
    X509Ptr cert(PEM_read_X509(file, nullptr, nullptr, nullptr));
    std::fclose(file);
    if (!cert) {
        return false;
    }
    return X509_check_issued(cert.get(), cert.get()) == X509_V_OK &&
           SubjectText(cert.get(), NID_organizationName) == organization &&
           (SubjectText(cert.get(), NID_commonName) != common_name ||
            X509_cmp_time(X509_get0_notAfter(cert.get()), &issue_time) < 0);
}

bool GenerateSelfSignedCertificate(const std::string &cert_path, const std::string &key_path,
                                   const std::string &organization, const std::string &common_name,
                                   std::time_t issue_time, std::string *error) {
    EvpPkeyCtxPtr keygen_ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr));
    if (!keygen_ctx) {
        if (error != nullptr) {
            *error = "EVP_PKEY_CTX_new_id failed";
        }
        return false;
    }

    EVP_PKEY *raw_pkey = nullptr;
    if (EVP_PKEY_keygen_init(keygen_ctx.get()) <= 0 || EVP_PKEY_CTX_set_rsa_keygen_bits(keygen_ctx.get(), 2048) <= 0 ||
        EVP_PKEY_keygen(keygen_ctx.get(), &raw_pkey) <= 0 || raw_pkey == nullptr) {
        if (error != nullptr) {
            *error = "EVP_PKEY_keygen failed";
        }
        return false;
    }
    EvpPkeyPtr pkey(raw_pkey);

    X509Ptr cert(X509_new());
    if (!cert) {
        if (error != nullptr) {
            *error = "X509_new failed";
        }
        return false;
    }

    std::uint64_t serial = 0;
    if (RAND_bytes(reinterpret_cast<unsigned char *>(&serial), sizeof(serial)) != 1 ||
        X509_set_version(cert.get(), 2) != 1 ||
        ASN1_INTEGER_set_uint64(X509_get_serialNumber(cert.get()), serial) != 1 ||
        X509_time_adj_ex(X509_getm_notBefore(cert.get()), 0, 0, &issue_time) == nullptr ||
        X509_time_adj_ex(X509_getm_notAfter(cert.get()), 365 * 10, 0, &issue_time) == nullptr ||
        X509_set_pubkey(cert.get(), pkey.get()) != 1) {
        if (error != nullptr) {
            *error = "X509 initialization failed";
        }
        return false;
    }

    X509_NAME *name = X509_get_subject_name(cert.get());
    if (name == nullptr ||
        X509_NAME_add_entry_by_txt(name, "C", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("US"), -1, -1, 0) !=
            1 ||
        (!organization.empty() &&
         X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC,
                                    reinterpret_cast<const unsigned char *>(organization.c_str()), -1, -1, 0) != 1) ||
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char *>(common_name.c_str()), -1, -1, 0) != 1 ||
        X509_set_issuer_name(cert.get(), name) != 1) {
        if (error != nullptr) {
            *error = "X509 subject setup failed";
        }
        return false;
    }

    if (X509_sign(cert.get(), pkey.get(), EVP_sha256()) == 0) {
        if (error != nullptr) {
            *error = "X509_sign failed";
        }
        return false;
    }

    BioPtr key_bio(BIO_new(BIO_s_mem()));
    BioPtr cert_bio(BIO_new(BIO_s_mem()));
    if (!key_bio || !cert_bio) {
        if (error != nullptr) {
            *error = "BIO_new failed";
        }
        return false;
    }
    if (PEM_write_bio_PrivateKey(key_bio.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        if (error != nullptr) {
            *error = "PEM_write_bio_PrivateKey failed";
        }
        return false;
    }
    if (PEM_write_bio_X509(cert_bio.get(), cert.get()) != 1) {
        if (error != nullptr) {
            *error = "PEM_write_bio_X509 failed";
        }
        return false;
    }

    char *key_data = nullptr;
    const long key_len = BIO_get_mem_data(key_bio.get(), &key_data);
    char *cert_data = nullptr;
    const long cert_len = BIO_get_mem_data(cert_bio.get(), &cert_data);
    if (key_data == nullptr || key_len <= 0 || cert_data == nullptr || cert_len <= 0) {
        if (error != nullptr) {
            *error = "failed to serialize TLS material";
        }
        return false;
    }

    std::string key_pem(key_data, static_cast<std::size_t>(key_len));
    const std::string cert_pem(cert_data, static_cast<std::size_t>(cert_len));

    std::string write_error;
    const bool key_ok = oc::util::AtomicWriteFile(key_path, key_pem, 0600, &write_error);
    OPENSSL_cleanse(key_pem.data(), key_pem.size());
    if (!key_ok) {
        if (error != nullptr) {
            *error = "failed to write key file: " + write_error;
        }
        return false;
    }
    if (!oc::util::AtomicWriteFile(cert_path, cert_pem, 0644, &write_error)) {
        if (error != nullptr) {
            *error = "failed to write cert file: " + write_error;
        }
        return false;
    }

    return true;
}

constexpr int kHandlerWorkers = 2;
constexpr std::chrono::milliseconds kResponseWriteStallTimeout{10000};
constexpr std::int64_t kMinBodyBytesPerSecond = 32 * 1024;
constexpr std::size_t kMaxPendingClients = 16;
constexpr std::size_t kMaxHashJobs = 4;

std::chrono::milliseconds BodyTransferAllowance(std::size_t content_length) {
    const auto capped = static_cast<std::int64_t>(std::min(content_length, kMaxBodyBytes));
    return std::chrono::milliseconds(capped * 1000 / kMinBodyBytesPerSecond);
}

} // namespace

TlsServer::TlsServer(oc::logging::Logger &logger, TlsServerConfig config, RequestHandler handler,
                     RequestPredicate slow_request)
    : logger_(logger), config_(std::move(config)), handler_(std::move(handler)), slow_request_(std::move(slow_request)),
      port_(config_.port) {}

TlsServer::~TlsServer() {
    Stop();
}

bool TlsServer::Start() {
    if (running_.load()) {
        return true;
    }

    std::string error;
    if (!EnsureTlsMaterial(&error)) {
        logger_.Error(config_.log_component, "TLS setup failed: " + error);
        return false;
    }

    OPENSSL_init_ssl(0, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (ctx == nullptr) {
        logger_.Error(config_.log_component, "SSL_CTX_new failed");
        return false;
    }

    auto fail_start = [&]() -> bool {
        if (listen_fd_ >= 0) {
            close(listen_fd_);
            listen_fd_ = -1;
        }
        CloseWakeupPipe();
        SSL_CTX_free(ctx);
        return false;
    };

    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);

    if (SSL_CTX_use_certificate_file(ctx, config_.cert_path.c_str(), SSL_FILETYPE_PEM) != 1) {
        logger_.Error(config_.log_component, "failed to load TLS certificate from " + config_.cert_path);
        return fail_start();
    }

    if (SSL_CTX_use_PrivateKey_file(ctx, config_.key_path.c_str(), SSL_FILETYPE_PEM) != 1) {
        logger_.Error(config_.log_component, "failed to load TLS private key from " + config_.key_path);
        return fail_start();
    }

    if (SSL_CTX_check_private_key(ctx) != 1) {
        logger_.Error(config_.log_component, "TLS private key does not match certificate");
        return fail_start();
    }

    if (!CreateWakeupPipe(wakeup_pipe_)) {
        logger_.Error(config_.log_component, "wakeup pipe creation failed");
        return fail_start();
    }

#ifdef SOCK_CLOEXEC
    listen_fd_ = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
#endif
    if (listen_fd_ < 0) {
        logger_.Error(config_.log_component, "socket() failed");
        return fail_start();
    }

#ifndef SOCK_CLOEXEC
    if (!SetCloseOnExec(listen_fd_)) {
        logger_.Error(config_.log_component, "failed to set FD_CLOEXEC on listen socket");
        return fail_start();
    }
#endif

    if (!SetNonBlocking(listen_fd_, true)) {
        logger_.Error(config_.log_component, "failed to set O_NONBLOCK on listen socket");
        return fail_start();
    }

    const int reuse = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(config_.port));
    if (inet_pton(AF_INET, config_.bind_address.c_str(), &address.sin_addr) != 1) {
        logger_.Error(config_.log_component, "invalid bind address: " + config_.bind_address);
        return fail_start();
    }

    if (bind(listen_fd_, reinterpret_cast<struct sockaddr *>(&address), sizeof(address)) != 0) {
        logger_.Error(config_.log_component,
                      "bind() failed on " + config_.bind_address + ":" + std::to_string(config_.port));
        return fail_start();
    }

    if (config_.port == 0) {
        sockaddr_in actual{};
        socklen_t actual_len = sizeof(actual);
        if (getsockname(listen_fd_, reinterpret_cast<struct sockaddr *>(&actual), &actual_len) != 0) {
            logger_.Error(config_.log_component, "getsockname() failed after bind");
            return fail_start();
        }
        port_ = static_cast<int>(ntohs(actual.sin_port));
    } else {
        port_ = config_.port;
    }

    if (listen(listen_fd_, 16) != 0) {
        logger_.Error(config_.log_component, "listen() failed");
        return fail_start();
    }

    ssl_ctx_ = ctx;
    running_.store(true);
    hash_thread_ = std::thread([this]() { HashLoop(); });
    workers_.clear();
    workers_.reserve(static_cast<std::size_t>(kHandlerWorkers));
    for (int i = 0; i < kHandlerWorkers; ++i) {
        workers_.emplace_back([this]() { WorkerLoop(); });
    }
    accept_thread_ = std::thread([this]() { AcceptLoop(); });

    logger_.Info(config_.log_component,
                 "https server listening on " + config_.bind_address + ":" + std::to_string(port_));
    return true;
}

int TlsServer::port() const {
    return port_;
}

void TlsServer::Stop() {
    if (!running_.exchange(false)) {
        return;
    }

    if (wakeup_pipe_[1] >= 0) {
        const char wake = 'x';
        ssize_t written = 0;
        do {
            written = write(wakeup_pipe_[1], &wake, 1);
        } while (written < 0 && errno == EINTR);
    }

    InterruptClients();
    connection_cv_.notify_all();
    hash_cv_.notify_all();

    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }

    if (listen_fd_ >= 0) {
        close(listen_fd_);
        listen_fd_ = -1;
    }
    CloseWakeupPipe();

    for (auto &worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    workers_.clear();

    hash_cv_.notify_all();
    if (hash_thread_.joinable()) {
        hash_thread_.join();
    }

    {
        const std::lock_guard<std::mutex> lock(connection_mutex_);
        for (const int fd : pending_clients_) {
            close(fd);
        }
        pending_clients_.clear();
        active_client_fds_.clear();
    }

    {
        const std::lock_guard<std::mutex> lock(hash_mutex_);
        for (auto &job : hash_jobs_) {
            if (job.ssl != nullptr) {
                SSL_free(static_cast<SSL *>(job.ssl));
            }
            if (job.client_fd >= 0) {
                close(job.client_fd);
            }
        }
        hash_jobs_.clear();
    }

    if (ssl_ctx_ != nullptr) {
        SSL_CTX_free(static_cast<SSL_CTX *>(ssl_ctx_));
        ssl_ctx_ = nullptr;
    }
}

void TlsServer::CloseWakeupPipe() {
    if (wakeup_pipe_[0] >= 0) {
        close(wakeup_pipe_[0]);
        wakeup_pipe_[0] = -1;
    }
    if (wakeup_pipe_[1] >= 0) {
        close(wakeup_pipe_[1]);
        wakeup_pipe_[1] = -1;
    }
}

void TlsServer::AcceptLoop() {
    while (running_.load()) {
        struct pollfd fds[2] = {};
        fds[0].fd = listen_fd_;
        fds[0].events = POLLIN;
        fds[1].fd = wakeup_pipe_[0];
        fds[1].events = POLLIN;

        const int ready = poll(fds, 2, -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (!running_.load()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if ((fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0 || !running_.load()) {
            break;
        }
        if ((fds[0].revents & (POLLERR | POLLNVAL)) != 0) {
            if (!running_.load()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if ((fds[0].revents & POLLIN) == 0) {
            continue;
        }

        for (;;) {
            sockaddr_in client_addr{};
            socklen_t client_len = sizeof(client_addr);
#ifdef __linux__
            const int client_fd = accept4(listen_fd_, reinterpret_cast<struct sockaddr *>(&client_addr), &client_len,
                                          SOCK_CLOEXEC | SOCK_NONBLOCK);
#else
            const int client_fd = accept(listen_fd_, reinterpret_cast<struct sockaddr *>(&client_addr), &client_len);
#endif
            if (client_fd < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED) {
                    break;
                }
                if (!running_.load()) {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                break;
            }
#ifndef __linux__
            if (!SetCloseOnExec(client_fd) || !SetNonBlocking(client_fd, true)) {
                close(client_fd);
                continue;
            }
#endif
            EnqueueClient(client_fd);
        }
    }
}

void TlsServer::EnqueueClient(int client_fd) {
    std::lock_guard<std::mutex> lock(connection_mutex_);
    if (!running_.load() || pending_clients_.size() >= kMaxPendingClients) {
        close(client_fd);
        return;
    }
    pending_clients_.push_back(client_fd);
    active_client_fds_.insert(client_fd);
    connection_cv_.notify_one();
}

void TlsServer::WorkerLoop() {
    for (;;) {
        int client_fd = -1;
        {
            std::unique_lock<std::mutex> lock(connection_mutex_);
            connection_cv_.wait(lock, [this]() { return !running_.load() || !pending_clients_.empty(); });
            if (!running_.load()) {
                for (const int fd : pending_clients_) {
                    active_client_fds_.erase(fd);
                    close(fd);
                }
                pending_clients_.clear();
                return;
            }
            if (pending_clients_.empty()) {
                continue;
            }
            client_fd = pending_clients_.front();
            pending_clients_.pop_front();
        }
        HandleConnection(client_fd);
    }
}

void TlsServer::HashLoop() {
    for (;;) {
        HashJob job;
        {
            std::unique_lock<std::mutex> lock(hash_mutex_);
            hash_cv_.wait(lock, [this]() { return !running_.load() || !hash_jobs_.empty(); });
            if (!running_.load()) {
                std::deque<HashJob> leftover = std::move(hash_jobs_);
                hash_jobs_.clear();
                lock.unlock();
                for (auto &pending : leftover) {
                    ReleaseConnection(pending.ssl, pending.client_fd);
                }
                return;
            }
            if (hash_jobs_.empty()) {
                continue;
            }
            job = std::move(hash_jobs_.front());
            hash_jobs_.pop_front();
        }
        CompleteConnection(job.ssl, job.client_fd, InvokeHandler(job.request));
    }
}

bool TlsServer::EnqueueHashJob(int client_fd, void *ssl, HttpRequest request) {
    const std::lock_guard<std::mutex> lock(hash_mutex_);
    if (!running_.load() || hash_jobs_.size() >= kMaxHashJobs) {
        return false;
    }
    HashJob job;
    job.client_fd = client_fd;
    job.ssl = ssl;
    job.request = std::move(request);
    hash_jobs_.push_back(std::move(job));
    hash_cv_.notify_one();
    return true;
}

void TlsServer::CompleteConnection(void *ssl, int client_fd, const HttpResponse &response) {
    if (ssl != nullptr) {
        const auto stall_timeout = config_.request_timeout.count() > 0
                                       ? std::min(config_.request_timeout, kResponseWriteStallTimeout)
                                       : kResponseWriteStallTimeout;
        WriteAllSsl(static_cast<SSL *>(ssl), client_fd, FormatHttpResponse(response), stall_timeout);
    }
    ReleaseConnection(ssl, client_fd);
}

void TlsServer::ReleaseConnection(void *ssl, int client_fd) {
    if (ssl != nullptr) {
        SSL_shutdown(static_cast<SSL *>(ssl));
        SSL_free(static_cast<SSL *>(ssl));
    }
    UnregisterClientFd(client_fd);
    if (client_fd >= 0) {
        close(client_fd);
    }
}

void TlsServer::UnregisterClientFd(int client_fd) {
    const std::lock_guard<std::mutex> lock(connection_mutex_);
    active_client_fds_.erase(client_fd);
}

void TlsServer::InterruptClients() {
    const std::lock_guard<std::mutex> lock(connection_mutex_);
    for (const int fd : active_client_fds_) {
        shutdown(fd, SHUT_RDWR);
    }
}

void TlsServer::HandleConnection(int client_fd) {
    const auto request_timeout = config_.request_timeout.count() > 0 ? config_.request_timeout : kDefaultRequestTimeout;
    const auto header_deadline = std::chrono::steady_clock::now() + request_timeout;

    SSL *ssl = SSL_new(static_cast<SSL_CTX *>(ssl_ctx_));
    if (ssl == nullptr) {
        ReleaseConnection(nullptr, client_fd);
        return;
    }

    SSL_set_fd(ssl, client_fd);
    if (!SslAcceptWithDeadline(ssl, client_fd, header_deadline)) {
        ReleaseConnection(ssl, client_fd);
        return;
    }

    HttpRequest request;
    std::string read_error;
    bool io_failed = false;
    std::optional<std::chrono::steady_clock::time_point> body_deadline;
    const HttpReadFn reader = [ssl, client_fd, header_deadline, request_timeout, &body_deadline,
                               &io_failed](char *buffer, std::size_t length) -> int {
        const auto deadline = body_deadline
                                  ? std::min(*body_deadline, std::chrono::steady_clock::now() + request_timeout)
                                  : header_deadline;
        const int to_read = static_cast<int>(std::min(length, static_cast<std::size_t>(16384)));
        const int bytes = SslReadWithDeadline(ssl, client_fd, buffer, to_read, deadline);
        if (bytes <= 0) {
            io_failed = true;
            return bytes;
        }
        return bytes;
    };
    const HttpHeadersParsedFn on_headers = [request_timeout, &body_deadline](std::size_t content_length) {
        body_deadline = std::chrono::steady_clock::now() + request_timeout + BodyTransferAllowance(content_length);
    };
    if (!ReadHttpRequest(reader, &request, &read_error, on_headers)) {
        if (io_failed) {
            ReleaseConnection(ssl, client_fd);
            return;
        }
        CompleteConnection(ssl, client_fd, JsonHttpError(400, "bad_request", read_error));
        return;
    }

    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    char ip[INET_ADDRSTRLEN] = {};
    if (getpeername(client_fd, reinterpret_cast<struct sockaddr *>(&peer), &peer_len) == 0 &&
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip)) != nullptr) {
        request.peer_address = ip;
    }

    bool slow = false;
    try {
        slow = IsSlowRequest(request);
    } catch (const std::exception &ex) {
        logger_.Error(config_.log_component, std::string("request predicate threw: ") + ex.what());
        CompleteConnection(ssl, client_fd, JsonHttpError(500, "internal_error"));
        return;
    } catch (...) {
        logger_.Error(config_.log_component, "request predicate threw");
        CompleteConnection(ssl, client_fd, JsonHttpError(500, "internal_error"));
        return;
    }

    if (slow) {
        if (!EnqueueHashJob(client_fd, ssl, std::move(request))) {
            CompleteConnection(ssl, client_fd, JsonHttpError(429, "rate_limited"));
        }
        return;
    }

    CompleteConnection(ssl, client_fd, InvokeHandler(request));
}

bool TlsServer::EnsureTlsMaterial(std::string *error) const {
    const bool cert_exists = std::filesystem::exists(config_.cert_path);
    const bool key_exists = std::filesystem::exists(config_.key_path);
    const std::time_t issue_time = std::max(config_.now(), kEarliestIssueTime);
    if (cert_exists && key_exists) {
        if (!IsStaleGeneratedCertificate(config_.cert_path, config_.cert_organization, config_.cert_common_name,
                                         issue_time)) {
            return true;
        }
        logger_.Info(config_.log_component, "regenerating TLS certificate for CN " + config_.cert_common_name);
    }

    std::error_code ec;
    const auto cert_parent = std::filesystem::path(config_.cert_path).parent_path();
    if (!cert_parent.empty()) {
        std::filesystem::create_directories(cert_parent, ec);
        if (ec) {
            if (error != nullptr) {
                *error = "failed to create cert directory: " + ec.message();
            }
            return false;
        }
    }

    const auto key_parent = std::filesystem::path(config_.key_path).parent_path();
    if (!key_parent.empty()) {
        std::filesystem::create_directories(key_parent, ec);
        if (ec) {
            if (error != nullptr) {
                *error = "failed to create key directory: " + ec.message();
            }
            return false;
        }
    }

    return GenerateSelfSignedCertificate(config_.cert_path, config_.key_path, config_.cert_organization,
                                         config_.cert_common_name, issue_time, error);
}

bool TlsServer::IsSlowRequest(const HttpRequest &request) const {
    return static_cast<bool>(slow_request_) && slow_request_(request);
}

HttpResponse TlsServer::InvokeHandler(const HttpRequest &request) const {
    try {
        return handler_(request);
    } catch (const std::exception &ex) {
        logger_.Error(config_.log_component, std::string("request handler threw: ") + ex.what());
        return JsonHttpError(500, "internal_error");
    } catch (...) {
        logger_.Error(config_.log_component, "request handler threw");
        return JsonHttpError(500, "internal_error");
    }
}

} // namespace oc::http
