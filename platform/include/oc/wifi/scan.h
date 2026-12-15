#ifndef OC_WIFI_SCAN_H
#define OC_WIFI_SCAN_H

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

#include "oc/process/posix_runner.h"

namespace oc::logging {
class Logger;
}

namespace oc::wifi {

struct WifiNetwork {
    std::string ssid;
    int signal_dbm = -1000;
    std::string security;
};

struct WifiScanResult {
    bool success = false;
    std::string error;
    std::vector<WifiNetwork> networks;
};

struct WifiScannerOptions {
    std::chrono::milliseconds command_timeout{8000};
    std::chrono::milliseconds poll_delay{750};
    std::size_t max_output_bytes = 262144;
};

class WifiScanner {
  public:
    WifiScanner(oc::logging::Logger &logger, std::string interface_name, oc::process::Runner *runner = nullptr,
                WifiScannerOptions options = {});
    virtual ~WifiScanner() = default;

    virtual WifiScanResult Scan() const;

  private:
    oc::process::Result RunCommand(const std::string &executable, std::vector<std::string> arguments,
                                   std::chrono::milliseconds timeout) const;
#if defined(__APPLE__)
    WifiScanResult ScanWithAirport() const;
#endif
    WifiScanResult ScanWithWpaCli() const;
    WifiScanResult ScanWithIw() const;

    oc::logging::Logger &logger_;
    std::string interface_name_;
    mutable oc::process::PosixRunner default_runner_;
    oc::process::Runner *runner_ = nullptr;
    WifiScannerOptions options_;
};

} // namespace oc::wifi

#endif
