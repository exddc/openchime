#ifndef OC_MDNS_RESPONDER_H
#define OC_MDNS_RESPONDER_H

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace oc::logging {
class Logger;
}

namespace oc::mdns {

class MdnsResponder {
  public:
    MdnsResponder(oc::logging::Logger &logger, std::string host_label, std::string interface_name,
                  uint16_t port = 5353);
    ~MdnsResponder();

    MdnsResponder(const MdnsResponder &) = delete;
    MdnsResponder &operator=(const MdnsResponder &) = delete;

    bool Start();
    void Stop();
    uint16_t port() const;

  private:
    void Run();
    void CloseFds();
    void WaitForRetry(int timeout_ms);

    oc::logging::Logger &logger_;
    std::string host_label_;
    std::string interface_name_;
    uint16_t configured_port_ = 5353;
    uint16_t bound_port_ = 0;

    std::atomic<bool> running_{false};
    int socket_fd_ = -1;
    std::array<int, 2> wakeup_pipe_{-1, -1};
    std::thread thread_;
};

} // namespace oc::mdns

#endif
