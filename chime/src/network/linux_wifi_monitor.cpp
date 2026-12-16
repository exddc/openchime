#include "chime/wifi_monitor.h"

#include <filesystem>
#include <utility>

#include "oc/util/filesystem.h"
#include "oc/util/platform.h"

namespace chime {

bool WifiStateChanged(const std::optional<WifiState> &before, const WifiState &after) {
    if (!before.has_value()) {
        return true;
    }
    return before->interface_present != after.interface_present || before->operstate != after.operstate ||
           before->carrier != after.carrier;
}

LinuxWifiMonitor::LinuxWifiMonitor(std::string sysfs_net_root) : sysfs_net_root_(std::move(sysfs_net_root)) {}

std::optional<WifiState> LinuxWifiMonitor::ReadState(const std::string &interface_name) const {
    if (sysfs_net_root_ == kDefaultSysfsNetRoot && !oc::util::IsLinux()) {
        return std::nullopt;
    }

    WifiState state;
    const std::filesystem::path base_path = std::filesystem::path(sysfs_net_root_) / interface_name;
    const std::string operstate_path = (base_path / "operstate").string();
    const std::string carrier_path = (base_path / "carrier").string();

    if (!oc::util::FileExists(operstate_path)) {
        state.interface_present = false;
        return state;
    }

    state.interface_present = true;
    state.operstate = oc::util::ReadTrimmedFile(operstate_path);

    const std::string carrier_raw = oc::util::ReadTrimmedFile(carrier_path);
    if (carrier_raw == "0") {
        state.carrier = 0;
    } else if (carrier_raw == "1") {
        state.carrier = 1;
    }

    return state;
}

} // namespace chime
