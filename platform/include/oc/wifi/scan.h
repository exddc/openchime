#ifndef OC_WIFI_SCAN_H
#define OC_WIFI_SCAN_H

#include <string>
#include <vector>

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

class WifiScanner {
  public:
    WifiScanner(oc::logging::Logger &logger, std::string interface_name);
    virtual ~WifiScanner() = default;

    virtual WifiScanResult Scan() const;

  private:
    WifiScanResult ScanWithWpaCli() const;
    WifiScanResult ScanWithIw() const;

    oc::logging::Logger &logger_;
    std::string interface_name_;
};

} // namespace oc::wifi

#endif
