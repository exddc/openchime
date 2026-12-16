#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "oc/mdns/responder.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "dns_packet.h"
#include "oc/logging/logger.h"
#include "oc/util/strings.h"

namespace oc::mdns {
namespace {

constexpr uint16_t kMdnsPort = 5353;
constexpr const char *kMdnsGroup = "224.0.0.251";
constexpr uint16_t kDnsTypeA = 1;
constexpr uint16_t kDnsTypeAny = 255;
constexpr std::size_t kMaxDnsNameLength = 255;
constexpr int kMaxCompressionJumps = 8;

constexpr auto kAnnounceInterval = std::chrono::seconds(120);
constexpr auto kIpRefreshInterval = std::chrono::seconds(30);
constexpr auto kQueryIpRefreshInterval = std::chrono::seconds(1);
constexpr int kNoIpRetryMs = 2000;

#if !defined(__linux__) || !defined(SOCK_CLOEXEC) || !defined(SOCK_NONBLOCK)
bool SetFdFlag(int fd, int get_cmd, int set_cmd, int flag) {
    const int current = fcntl(fd, get_cmd, 0);
    if (current < 0) {
        return false;
    }
    return fcntl(fd, set_cmd, current | flag) == 0;
}

bool SetCloexecAndNonblock(int fd) {
    return SetFdFlag(fd, F_GETFD, F_SETFD, FD_CLOEXEC) && SetFdFlag(fd, F_GETFL, F_SETFL, O_NONBLOCK);
}
#endif

bool CreateWakeupPipe(std::array<int, 2> *fds) {
    int raw[2] = {-1, -1};
#if defined(__linux__)
    if (pipe2(raw, O_CLOEXEC | O_NONBLOCK) != 0) {
        return false;
    }
#else
    if (pipe(raw) != 0) {
        return false;
    }
    if (!SetCloexecAndNonblock(raw[0]) || !SetCloexecAndNonblock(raw[1])) {
        close(raw[0]);
        close(raw[1]);
        return false;
    }
#endif
    (*fds)[0] = raw[0];
    (*fds)[1] = raw[1];
    return true;
}

int CreateUdpSocket() {
#if defined(SOCK_CLOEXEC) && defined(SOCK_NONBLOCK)
    return socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
#else
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    if (!SetCloexecAndNonblock(fd)) {
        close(fd);
        return -1;
    }
    return fd;
#endif
}

void DrainPipe(int fd) {
    std::array<uint8_t, 64> buf{};
    while (read(fd, buf.data(), buf.size()) > 0) {
    }
}

bool GetInterfaceIPv4(const std::string &interface_name, struct in_addr *address, std::string *error) {
    if (address == nullptr) {
        if (error != nullptr) {
            *error = "address pointer is null";
        }
        return false;
    }

    struct ifaddrs *addrs = nullptr;
    if (getifaddrs(&addrs) != 0) {
        if (error != nullptr) {
            *error = "getifaddrs failed";
        }
        return false;
    }

    bool found = false;
    in_addr fallback{};
    bool fallback_set = false;

    for (struct ifaddrs *it = addrs; it != nullptr; it = it->ifa_next) {
        if (it->ifa_addr == nullptr || it->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        if ((it->ifa_flags & IFF_LOOPBACK) != 0) {
            continue;
        }

        const auto *ipv4 = reinterpret_cast<const struct sockaddr_in *>(it->ifa_addr);
        if (!fallback_set) {
            fallback = ipv4->sin_addr;
            fallback_set = true;
        }

        if (!interface_name.empty() && interface_name != it->ifa_name) {
            continue;
        }

        *address = ipv4->sin_addr;
        found = true;
        break;
    }

    if (!found && fallback_set) {
        *address = fallback;
        found = true;
    }

    freeifaddrs(addrs);

    if (!found && error != nullptr) {
        *error = "no non-loopback IPv4 address available";
    }

    return found;
}

int PollTimeoutUntil(std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point deadline) {
    if (now >= deadline) {
        return 0;
    }
    const auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return static_cast<int>(std::clamp<long long>(remaining_ms, 1, 30000));
}

} // namespace

namespace detail {

std::vector<uint8_t> EncodeDnsName(const std::string &fqdn) {
    if (fqdn.empty() || fqdn.size() > kMaxDnsNameLength - 2) {
        return {};
    }

    std::vector<uint8_t> output;
    std::size_t start = 0;
    while (start < fqdn.size()) {
        const std::size_t dot = fqdn.find('.', start);
        const std::size_t end = (dot == std::string::npos) ? fqdn.size() : dot;
        const std::size_t length = end - start;
        if (length == 0 || length > 63) {
            return {};
        }
        output.push_back(static_cast<uint8_t>(length));
        for (std::size_t i = start; i < end; ++i) {
            output.push_back(static_cast<uint8_t>(fqdn[i]));
        }
        if (dot == std::string::npos) {
            break;
        }
        start = dot + 1;
    }
    output.push_back(0);
    return output;
}

bool DecodeDnsName(std::span<const uint8_t> packet, std::size_t start, std::string *output, std::size_t *consumed) {
    if (output == nullptr || consumed == nullptr || start >= packet.size()) {
        return false;
    }

    std::size_t offset = start;
    std::size_t local_consumed = 0;
    bool jumped = false;
    bool terminated = false;
    int jumps = 0;
    std::string name;

    while (offset < packet.size()) {
        const uint8_t length = packet[offset];
        if (length == 0) {
            if (!jumped) {
                ++local_consumed;
            }
            terminated = true;
            break;
        }

        const uint8_t label_type = length & 0xC0;
        if (label_type == 0xC0) {
            if (offset + 1 >= packet.size()) {
                return false;
            }
            const uint16_t pointer =
                static_cast<uint16_t>(static_cast<uint16_t>(length & 0x3F) << 8) | packet[offset + 1];
            if (pointer >= packet.size()) {
                return false;
            }
            if (!jumped) {
                local_consumed += 2;
            }
            offset = pointer;
            jumped = true;
            ++jumps;
            if (jumps > kMaxCompressionJumps) {
                return false;
            }
            continue;
        }

        if (label_type != 0) {
            return false;
        }

        if (offset + 1 + length > packet.size()) {
            return false;
        }

        const std::size_t added = length + (name.empty() ? 0 : 1);
        if (name.size() + added > kMaxDnsNameLength) {
            return false;
        }

        if (!name.empty()) {
            name.push_back('.');
        }

        for (std::size_t i = 0; i < length; ++i) {
            name.push_back(static_cast<char>(packet[offset + 1 + i]));
        }

        if (!jumped) {
            local_consumed += 1 + length;
        }
        offset += 1 + length;
    }

    if (!terminated) {
        return false;
    }

    *output = std::move(name);
    *consumed = local_consumed;
    return true;
}

bool QueryRequestsHost(std::span<const uint8_t> packet, const std::string &host_fqdn) {
    if (packet.size() < 12) {
        return false;
    }

    if ((packet[2] & 0x80) != 0) {
        return false;
    }

    const uint16_t qdcount = static_cast<uint16_t>(static_cast<uint16_t>(packet[4]) << 8) | packet[5];

    std::size_t offset = 12;
    const std::string target = oc::util::ToLower(host_fqdn);

    for (uint16_t i = 0; i < qdcount; ++i) {
        std::string name;
        std::size_t consumed = 0;
        if (!DecodeDnsName(packet, offset, &name, &consumed)) {
            return false;
        }
        offset += consumed;
        if (offset + 4 > packet.size()) {
            return false;
        }

        const uint16_t qtype = static_cast<uint16_t>(static_cast<uint16_t>(packet[offset]) << 8) | packet[offset + 1];
        const uint16_t qclass =
            static_cast<uint16_t>(static_cast<uint16_t>(packet[offset + 2]) << 8) | packet[offset + 3];
        offset += 4;

        const bool class_ok = ((qclass & 0x7FFF) == 1);
        const bool type_ok = (qtype == kDnsTypeA || qtype == kDnsTypeAny);

        if (class_ok && type_ok && oc::util::ToLower(name) == target) {
            return true;
        }
    }

    return false;
}

std::vector<uint8_t> BuildAnswerPacket(const std::string &fqdn, const struct in_addr &ip) {
    const std::vector<uint8_t> name = EncodeDnsName(fqdn);
    if (name.empty()) {
        return {};
    }

    std::vector<uint8_t> packet;
    packet.reserve(12 + name.size() + 16);

    packet.push_back(0x00);
    packet.push_back(0x00);
    packet.push_back(0x84);
    packet.push_back(0x00);
    packet.push_back(0x00);
    packet.push_back(0x00);
    packet.push_back(0x00);
    packet.push_back(0x01);
    packet.push_back(0x00);
    packet.push_back(0x00);
    packet.push_back(0x00);
    packet.push_back(0x00);

    packet.insert(packet.end(), name.begin(), name.end());

    packet.push_back(0x00);
    packet.push_back(0x01);
    packet.push_back(0x00);
    packet.push_back(0x01);

    packet.push_back(0x00);
    packet.push_back(0x00);
    packet.push_back(0x00);
    packet.push_back(0x78);

    packet.push_back(0x00);
    packet.push_back(0x04);

    const uint8_t *ip_bytes = reinterpret_cast<const uint8_t *>(&ip.s_addr);
    packet.push_back(ip_bytes[0]);
    packet.push_back(ip_bytes[1]);
    packet.push_back(ip_bytes[2]);
    packet.push_back(ip_bytes[3]);

    return packet;
}

} // namespace detail

MdnsResponder::MdnsResponder(oc::logging::Logger &logger, std::string host_label, std::string interface_name,
                             uint16_t port)
    : logger_(logger), host_label_(std::move(host_label)), interface_name_(std::move(interface_name)),
      configured_port_(port) {}

MdnsResponder::~MdnsResponder() {
    Stop();
}

uint16_t MdnsResponder::port() const {
    return bound_port_ != 0 ? bound_port_ : configured_port_;
}

void MdnsResponder::CloseFds() {
    if (socket_fd_ >= 0) {
        close(socket_fd_);
        socket_fd_ = -1;
    }
    for (int &fd : wakeup_pipe_) {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }
    bound_port_ = 0;
}

bool MdnsResponder::Start() {
    if (running_.load()) {
        return true;
    }
    if (thread_.joinable()) {
        thread_.join();
        CloseFds();
    }

    if (!CreateWakeupPipe(&wakeup_pipe_)) {
        logger_.Error("webd", "mDNS wakeup pipe failed");
        return false;
    }

    socket_fd_ = CreateUdpSocket();
    if (socket_fd_ < 0) {
        logger_.Error("webd", "mDNS socket() failed");
        CloseFds();
        return false;
    }

    const int reuse = 1;
    setsockopt(socket_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#ifdef SO_REUSEPORT
    setsockopt(socket_fd_, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
#endif

    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(configured_port_);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(socket_fd_, reinterpret_cast<struct sockaddr *>(&bind_addr), sizeof(bind_addr)) != 0) {
        logger_.Error("webd", "mDNS bind failed");
        CloseFds();
        return false;
    }

    if (configured_port_ == 0) {
        sockaddr_in actual{};
        socklen_t actual_len = sizeof(actual);
        if (getsockname(socket_fd_, reinterpret_cast<struct sockaddr *>(&actual), &actual_len) != 0) {
            logger_.Error("webd", "mDNS getsockname failed");
            CloseFds();
            return false;
        }
        bound_port_ = ntohs(actual.sin_port);
    } else {
        bound_port_ = configured_port_;
    }

    if (configured_port_ == kMdnsPort) {
        ip_mreq mreq{};
        mreq.imr_multiaddr.s_addr = inet_addr(kMdnsGroup);
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        if (setsockopt(socket_fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0) {
            logger_.Warn("webd", "mDNS multicast join failed");
        }

        const unsigned char ttl = 255;
        setsockopt(socket_fd_, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    }

    try {
        running_.store(true);
        thread_ = std::thread([this]() { Run(); });
    } catch (...) {
        running_.store(false);
        CloseFds();
        logger_.Error("webd", "mDNS thread start failed");
        return false;
    }
    return true;
}

void MdnsResponder::Stop() {
    running_.store(false);

    if (wakeup_pipe_[1] >= 0) {
        const uint8_t wake = 1;
        ssize_t rc = 0;
        do {
            rc = write(wakeup_pipe_[1], &wake, sizeof(wake));
        } while (rc < 0 && errno == EINTR);
    }

    if (thread_.joinable()) {
        thread_.join();
    }

    CloseFds();
}

void MdnsResponder::WaitForRetry(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (running_.load()) {
        const int remaining = PollTimeoutUntil(std::chrono::steady_clock::now(), deadline);
        if (remaining == 0) {
            return;
        }
        pollfd pfd{};
        pfd.fd = wakeup_pipe_[0];
        pfd.events = POLLIN;
        const int rc = poll(&pfd, 1, remaining);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (rc > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            DrainPipe(wakeup_pipe_[0]);
            return;
        }
    }
}

void MdnsResponder::Run() {
    const std::string fqdn = host_label_ + ".local";

    logger_.Info("webd", "mDNS responder started for " + fqdn);

    bool has_cached_answer = false;
    in_addr cached_ip{};
    in_addr announced_ip{};
    std::vector<uint8_t> cached_answer;
    auto last_ip_refresh = std::chrono::steady_clock::now();
    auto last_announce = std::chrono::steady_clock::now();
    bool announced = false;

    const auto refresh_answer = [&](std::chrono::steady_clock::time_point now) {
        in_addr ip_addr{};
        std::string ip_error;
        if (!GetInterfaceIPv4(interface_name_, &ip_addr, &ip_error)) {
            has_cached_answer = false;
            cached_answer.clear();
            logger_.Warn("webd", "mDNS skipped: " + ip_error);
            return false;
        }

        if (!has_cached_answer || cached_ip.s_addr != ip_addr.s_addr) {
            std::vector<uint8_t> answer = detail::BuildAnswerPacket(fqdn, ip_addr);
            if (answer.empty()) {
                has_cached_answer = false;
                cached_answer.clear();
                logger_.Warn("webd", "mDNS failed to build answer packet");
                return false;
            }
            cached_ip = ip_addr;
            cached_answer = std::move(answer);
            has_cached_answer = true;
        }
        last_ip_refresh = now;
        return true;
    };

    while (running_.load()) {
        const auto now = std::chrono::steady_clock::now();

        if ((!has_cached_answer || now - last_ip_refresh >= kIpRefreshInterval) && !refresh_answer(now)) {
            WaitForRetry(kNoIpRetryMs);
            continue;
        }

        const bool ip_changed = announced && announced_ip.s_addr != cached_ip.s_addr;
        if (configured_port_ == kMdnsPort && (!announced || ip_changed || now - last_announce >= kAnnounceInterval)) {
            sockaddr_in multicast_addr{};
            multicast_addr.sin_family = AF_INET;
            multicast_addr.sin_port = htons(kMdnsPort);
            multicast_addr.sin_addr.s_addr = inet_addr(kMdnsGroup);

            sendto(socket_fd_, cached_answer.data(), cached_answer.size(), 0,
                   reinterpret_cast<struct sockaddr *>(&multicast_addr), sizeof(multicast_addr));
            last_announce = now;
            announced = true;
            announced_ip = cached_ip;
        }

        const auto next_refresh = last_ip_refresh + kIpRefreshInterval;
        const auto next_deadline =
            (configured_port_ == kMdnsPort) ? std::min(next_refresh, last_announce + kAnnounceInterval) : next_refresh;
        const int timeout_ms = PollTimeoutUntil(std::chrono::steady_clock::now(), next_deadline);

        std::array<struct pollfd, 2> pfds{};
        pfds[0].fd = socket_fd_;
        pfds[0].events = POLLIN;
        pfds[1].fd = wakeup_pipe_[0];
        pfds[1].events = POLLIN;

        const int poll_rc = poll(pfds.data(), pfds.size(), timeout_ms);
        if (poll_rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            logger_.Error("webd", "mDNS poll failed");
            WaitForRetry(1000);
            continue;
        }

        if ((pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            DrainPipe(wakeup_pipe_[0]);
            if (!running_.load()) {
                break;
            }
        }

        if (poll_rc == 0) {
            continue;
        }

        if ((pfds[0].revents & POLLNVAL) != 0) {
            break;
        }

        if ((pfds[0].revents & POLLIN) == 0) {
            continue;
        }

        std::array<uint8_t, 1500> request_buffer{};
        sockaddr_in source_addr{};
        socklen_t source_len = sizeof(source_addr);
        const ssize_t bytes = recvfrom(socket_fd_, request_buffer.data(), request_buffer.size(), 0,
                                       reinterpret_cast<struct sockaddr *>(&source_addr), &source_len);
        if (bytes <= 0) {
            continue;
        }

        const std::span<const uint8_t> request(request_buffer.data(), static_cast<std::size_t>(bytes));
        if (!detail::QueryRequestsHost(request, fqdn)) {
            continue;
        }

        const auto query_time = std::chrono::steady_clock::now();
        if (query_time - last_ip_refresh >= kQueryIpRefreshInterval && !refresh_answer(query_time)) {
            continue;
        }

        sendto(socket_fd_, cached_answer.data(), cached_answer.size(), 0,
               reinterpret_cast<struct sockaddr *>(&source_addr), source_len);
    }

    running_.store(false);
    logger_.Info("webd", "mDNS responder stopped");
}

} // namespace oc::mdns
