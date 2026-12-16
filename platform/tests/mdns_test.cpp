#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "doctest.h"
#include "mdns/dns_packet.h"
#include "oc/mdns/responder.h"
#include "test_support.h"

namespace {

bool HasNonLoopbackIPv4() {
    ifaddrs *addrs = nullptr;
    if (getifaddrs(&addrs) != 0) {
        return false;
    }
    bool found = false;
    for (ifaddrs *it = addrs; it != nullptr && !found; it = it->ifa_next) {
        found = it->ifa_addr != nullptr && it->ifa_addr->sa_family == AF_INET && (it->ifa_flags & IFF_LOOPBACK) == 0;
    }
    freeifaddrs(addrs);
    return found;
}

std::vector<uint8_t> BuildQueryPacket(const std::string &fqdn, uint16_t flags, uint16_t qtype, uint16_t qclass) {
    const std::vector<uint8_t> name = oc::mdns::detail::EncodeDnsName(fqdn);
    REQUIRE_FALSE(name.empty());

    std::vector<uint8_t> packet = {
        0x00,
        0x00,
        static_cast<uint8_t>((flags >> 8) & 0xFF),
        static_cast<uint8_t>(flags & 0xFF),
        0x00,
        0x01,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
    };
    packet.insert(packet.end(), name.begin(), name.end());
    packet.push_back(static_cast<uint8_t>((qtype >> 8) & 0xFF));
    packet.push_back(static_cast<uint8_t>(qtype & 0xFF));
    packet.push_back(static_cast<uint8_t>((qclass >> 8) & 0xFF));
    packet.push_back(static_cast<uint8_t>(qclass & 0xFF));
    return packet;
}

} // namespace

TEST_SUITE("mdns") {
    TEST_CASE("DecodeDnsName decodes normal and compressed names") {
        struct Case {
            const char *label;
            std::vector<uint8_t> packet;
            std::size_t start;
            const char *expected_name;
            std::size_t expected_consumed;
        };

        const Case cases[] = {
            {
                "normal labels",
                {5, 'c', 'h', 'i', 'm', 'e', 5, 'l', 'o', 'c', 'a', 'l', 0},
                0,
                "chime.local",
                13,
            },
            {
                "compression pointer",
                {5, 'l', 'o', 'c', 'a', 'l', 0, 5, 'c', 'h', 'i', 'm', 'e', 0xC0, 0x00},
                7,
                "chime.local",
                8,
            },
        };

        for (const auto &tc : cases) {
            CAPTURE(tc.label);
            std::string decoded;
            std::size_t consumed = 0;
            REQUIRE(oc::mdns::detail::DecodeDnsName(tc.packet, tc.start, &decoded, &consumed));
            CHECK(decoded == tc.expected_name);
            CHECK(consumed == tc.expected_consumed);
        }
    }

    TEST_CASE("DecodeDnsName rejects malformed names") {
        struct Case {
            const char *label;
            std::vector<uint8_t> packet;
        };

        const Case cases[] = {
            {"self compression loop", {0xC0, 0x00}},
            {"two-node compression loop", {0xC0, 0x02, 0xC0, 0x00}},
            {"reserved label bits 0x40", {0x41, 'a', 0x00}},
            {"reserved label bits 0x80", {0x81, 'a', 0x00}},
            {"truncated without root terminator", {5, 'c', 'h', 'i', 'm', 'e', 5, 'l', 'o', 'c', 'a', 'l'}},
            {"truncated label payload", {5, 'c', 'h', 'i'}},
            {"out-of-bounds pointer", {0xC0, 0x7F}},
            {"truncated pointer byte", {0xC0}},
        };

        for (const auto &tc : cases) {
            CAPTURE(tc.label);
            std::string decoded;
            std::size_t consumed = 0;
            CHECK_FALSE(oc::mdns::detail::DecodeDnsName(tc.packet, 0, &decoded, &consumed));
        }
    }

    TEST_CASE("QueryRequestsHost matches valid queries and rejects responses or mismatches") {
        struct Case {
            const char *label;
            std::vector<uint8_t> packet;
            bool expected;
        };

        const Case cases[] = {
            {"matching A query", BuildQueryPacket("chime.local", 0x0000, 1, 1), true},
            {"matching ANY query with QU bit", BuildQueryPacket("chime.local", 0x0000, 255, 0x8001), true},
            {"case-insensitive match", BuildQueryPacket("ChImE.LoCaL", 0x0000, 1, 1), true},
            {"DNS response QR=1 rejected", BuildQueryPacket("chime.local", 0x8400, 1, 1), false},
            {"wrong host", BuildQueryPacket("other.local", 0x0000, 1, 1), false},
            {"wrong record type (AAAA)", BuildQueryPacket("chime.local", 0x0000, 28, 1), false},
            {"wrong class", BuildQueryPacket("chime.local", 0x0000, 1, 3), false},
            {"malformed short header", {0x00, 0x00, 0x00, 0x00, 0x00, 0x01}, false},
            {
                "truncated question without terminator",
                {0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 5, 'c', 'h', 'i', 'm', 'e'},
                false,
            },
        };

        for (const auto &tc : cases) {
            CAPTURE(tc.label);
            CHECK(oc::mdns::detail::QueryRequestsHost(tc.packet, "chime.local") == tc.expected);
        }
    }

    TEST_CASE("BuildAnswerPacket encodes authoritative A record response") {
        in_addr ip{};
        REQUIRE(inet_pton(AF_INET, "192.168.1.42", &ip) == 1);

        const std::vector<uint8_t> packet = oc::mdns::detail::BuildAnswerPacket("chime.local", ip);
        REQUIRE(packet.size() == 12 + 13 + 14);

        CHECK((packet[2] & 0x84) == 0x84);
        CHECK(packet[4] == 0x00);
        CHECK(packet[5] == 0x00);
        CHECK(packet[6] == 0x00);
        CHECK(packet[7] == 0x01);

        std::string decoded;
        std::size_t consumed = 0;
        REQUIRE(oc::mdns::detail::DecodeDnsName(packet, 12, &decoded, &consumed));
        CHECK(decoded == "chime.local");

        const std::size_t rr = 12 + consumed;
        REQUIRE(rr + 14 == packet.size());
        CHECK(packet[rr] == 0x00);
        CHECK(packet[rr + 1] == 0x01);
        CHECK(packet[rr + 2] == 0x00);
        CHECK(packet[rr + 3] == 0x01);
        CHECK(packet[rr + 8] == 0x00);
        CHECK(packet[rr + 9] == 0x04);
        CHECK(packet[rr + 10] == 192);
        CHECK(packet[rr + 11] == 168);
        CHECK(packet[rr + 12] == 1);
        CHECK(packet[rr + 13] == 42);

        CHECK_FALSE(oc::mdns::detail::QueryRequestsHost(packet, "chime.local"));
    }

    TEST_CASE("MdnsResponder starts and stops promptly across repeated cycles") {
        NullLogger logger;
        oc::mdns::MdnsResponder responder(logger, "test-chime", "", 0);

        for (int i = 0; i < 5; ++i) {
            CAPTURE(i);
            REQUIRE(responder.Start());
            CHECK(responder.port() > 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));

            const auto started = std::chrono::steady_clock::now();
            responder.Stop();
            const auto elapsed = std::chrono::steady_clock::now() - started;
            CHECK(elapsed < std::chrono::milliseconds(200));
        }

        responder.Stop();
    }

    TEST_CASE("MdnsResponder answers host queries over UDP and ignores DNS responses") {
        if (!HasNonLoopbackIPv4()) {
            MESSAGE("skipped: host has no non-loopback IPv4 address");
            return;
        }
        NullLogger logger;
        oc::mdns::MdnsResponder responder(logger, "test-chime", "", 0);
        REQUIRE(responder.Start());

        const int fd = socket(AF_INET, SOCK_DGRAM, 0);
        REQUIRE(fd >= 0);
        timeval receive_timeout{};
        receive_timeout.tv_usec = 500000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &receive_timeout, sizeof(receive_timeout));
        sockaddr_in destination{};
        destination.sin_family = AF_INET;
        destination.sin_port = htons(responder.port());
        destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        const auto exchange = [&](const std::vector<uint8_t> &packet) {
            sendto(fd, packet.data(), packet.size(), 0, reinterpret_cast<const sockaddr *>(&destination),
                   sizeof(destination));
            std::array<uint8_t, 1500> buffer{};
            const ssize_t received = recv(fd, buffer.data(), buffer.size(), 0);
            return received > 0 ? std::vector<uint8_t>(buffer.begin(), buffer.begin() + received)
                                : std::vector<uint8_t>{};
        };

        CHECK(exchange(BuildQueryPacket("test-chime.local", 0x8400, 1, 1)).empty());

        const std::vector<uint8_t> answer = exchange(BuildQueryPacket("test-chime.local", 0x0000, 1, 1));
        REQUIRE(answer.size() >= 12);
        CHECK(answer[2] == 0x84);
        CHECK(answer[7] == 1);

        close(fd);
        responder.Stop();
    }
}
