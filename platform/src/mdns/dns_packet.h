#ifndef OC_MDNS_DNS_PACKET_H
#define OC_MDNS_DNS_PACKET_H

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include <netinet/in.h>

namespace oc::mdns::detail {

std::vector<uint8_t> EncodeDnsName(const std::string &fqdn);

bool DecodeDnsName(std::span<const uint8_t> packet, std::size_t start, std::string *output, std::size_t *consumed);

bool QueryRequestsHost(std::span<const uint8_t> packet, const std::string &host_fqdn);

std::vector<uint8_t> BuildAnswerPacket(const std::string &fqdn, const struct in_addr &ip);

} // namespace oc::mdns::detail

#endif
