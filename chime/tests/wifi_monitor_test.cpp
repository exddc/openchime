#include <filesystem>
#include <optional>
#include <string>

#include "chime/wifi_monitor.h"
#include "doctest.h"
#include "test_support.h"

namespace {

void WriteInterfaceFiles(const ScopedTempDir &tmp, const std::string &iface, const std::string &operstate,
                         const std::optional<std::string> &carrier) {
    const auto iface_dir = tmp.path() / iface;
    std::filesystem::create_directories(iface_dir);
    tmp.WriteFile(iface + "/operstate", operstate + "\n");
    if (carrier.has_value()) {
        tmp.WriteFile(iface + "/carrier", *carrier + "\n");
    }
}

} // namespace

TEST_SUITE("wifi_monitor") {
    TEST_CASE("missing interface reports not present and disconnected") {
        const ScopedTempDir tmp;
        const chime::LinuxWifiMonitor monitor(tmp.path().string());

        const auto state = monitor.ReadState("wlan0");
        REQUIRE(state.has_value());
        CHECK_FALSE(state->interface_present);
        CHECK_FALSE(state->IsConnected());
    }

    TEST_CASE("operstate and carrier determine connectivity") {
        const ScopedTempDir tmp;
        WriteInterfaceFiles(tmp, "wlan_up", "up", "1");
        WriteInterfaceFiles(tmp, "wlan_down", "down", "1");
        WriteInterfaceFiles(tmp, "wlan_nocarrier", "up", "0");
        WriteInterfaceFiles(tmp, "wlan_missing_carrier", "up", std::nullopt);

        const chime::LinuxWifiMonitor monitor(tmp.path().string());

        const auto up = monitor.ReadState("wlan_up");
        REQUIRE(up.has_value());
        CHECK(up->interface_present);
        CHECK(up->operstate == "up");
        CHECK(up->carrier == 1);
        CHECK(up->IsConnected());

        const auto down = monitor.ReadState("wlan_down");
        REQUIRE(down.has_value());
        CHECK(down->interface_present);
        CHECK(down->operstate == "down");
        CHECK(down->carrier == 1);
        CHECK_FALSE(down->IsConnected());

        const auto no_carrier = monitor.ReadState("wlan_nocarrier");
        REQUIRE(no_carrier.has_value());
        CHECK(no_carrier->interface_present);
        CHECK(no_carrier->operstate == "up");
        CHECK(no_carrier->carrier == 0);
        CHECK_FALSE(no_carrier->IsConnected());

        const auto missing_carrier = monitor.ReadState("wlan_missing_carrier");
        REQUIRE(missing_carrier.has_value());
        CHECK(missing_carrier->interface_present);
        CHECK(missing_carrier->carrier == -1);
        CHECK_FALSE(missing_carrier->IsConnected());
    }

    TEST_CASE("WifiStateChanged detects transitions and ignores identical states") {
        const chime::WifiState connected{true, "up", 1};
        const chime::WifiState carrier_lost{true, "up", 0};
        const chime::WifiState down{true, "down", 0};
        const chime::WifiState missing{false, "unknown", -1};

        CHECK(chime::WifiStateChanged(std::nullopt, connected));
        CHECK_FALSE(chime::WifiStateChanged(connected, connected));
        CHECK(chime::WifiStateChanged(connected, carrier_lost));
        CHECK(chime::WifiStateChanged(carrier_lost, down));
        CHECK(chime::WifiStateChanged(down, missing));
        CHECK(chime::WifiStateChanged(missing, connected));
    }
}
