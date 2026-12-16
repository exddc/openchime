#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "doctest.h"
#include "fake_process_runner.h"
#include "oc/wifi/scan.h"
#include "test_support.h"

namespace {

std::string_view ExecutableName(std::string_view executable) {
    const auto slash = executable.rfind('/');
    return slash == std::string_view::npos ? executable : executable.substr(slash + 1);
}

oc::process::Result SucceededWith(std::string stdout_data, std::string stderr_data = "") {
    oc::process::Result result = oc::process::Exited(0);
    result.stdout_data = std::move(stdout_data);
    result.stderr_data = std::move(stderr_data);
    return result;
}

oc::process::Result FailedWith(int exit_code, std::string stdout_data, std::string stderr_data = "") {
    oc::process::Result result = oc::process::Exited(exit_code);
    result.stdout_data = std::move(stdout_data);
    result.stderr_data = std::move(stderr_data);
    return result;
}

oc::process::Result SpawnFailedWith(std::string error) {
    oc::process::Result result;
    result.outcome = oc::process::Outcome::SpawnFailed;
    result.error = std::move(error);
    return result;
}

oc::wifi::WifiScannerOptions FastOptions() {
    oc::wifi::WifiScannerOptions options;
    options.poll_delay = std::chrono::milliseconds(0);
    return options;
}

} // namespace

TEST_SUITE("wifi_scan") {
    TEST_CASE("wpa_cli parses security, hidden and escaped SSIDs, deduplicates, and sorts") {
        NullLogger logger;
        oc::process::FakeRunner runner;
        runner.SetHandler([](const oc::process::Request &request) {
            const auto name = ExecutableName(request.command.executable);
            if (name == "wpa_cli" && request.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan"}) {
                return SucceededWith("OK\n");
            }
            if (name == "wpa_cli" &&
                request.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan_results"}) {
                return SucceededWith("bssid / frequency / signal level / flags / ssid\r\n"
                                     "aa:bb:cc:dd:ee:01\t2412\t-72\t[WPA2-PSK-CCMP][ESS]\tHome WiFi\r\n"
                                     "aa:bb:cc:dd:ee:02\t5180\t-45\t[WPA3-SAE-CCMP][ESS]\tHome WiFi\r\n"
                                     "aa:bb:cc:dd:ee:03\t2437\t-60\t[RSN-PSK-CCMP][ESS]\tOffice\\x20Net\r\n"
                                     "aa:bb:cc:dd:ee:04\t2462\t-68\t[WPA-PSK-TKIP][ESS]\tLegacyWpa\r\n"
                                     "aa:bb:cc:dd:ee:05\t2417\t-75\t[WEP][ESS]\tOldWep\r\n"
                                     "aa:bb:cc:dd:ee:06\t2422\t-52\t[ESS]\tCafe Open\r\n"
                                     "aa:bb:cc:dd:ee:07\t2412\t-40\t[WPA2-PSK-CCMP][ESS]\t\r\n"
                                     "malformed-line-without-tabs\r\n"
                                     "aa:bb:cc:dd:ee:08\t2412\tnotanumber\t[ESS]\tWeakSignal\r\n");
            }
            return SpawnFailedWith("not available");
        });

        oc::wifi::WifiScanner scanner(logger, "wlan0", &runner, FastOptions());
        const oc::wifi::WifiScanResult result = scanner.Scan();

        REQUIRE(result.success);
        CHECK(result.error.empty());
        REQUIRE(result.networks.size() == 6);

        CHECK(result.networks[0].ssid == "Home WiFi");
        CHECK(result.networks[0].signal_dbm == -45);
        CHECK(result.networks[0].security == "WPA3");

        CHECK(result.networks[1].ssid == "Cafe Open");
        CHECK(result.networks[1].signal_dbm == -52);
        CHECK(result.networks[1].security == "OPEN");

        CHECK(result.networks[2].ssid == "Office\\x20Net");
        CHECK(result.networks[2].signal_dbm == -60);
        CHECK(result.networks[2].security == "WPA2");

        CHECK(result.networks[3].ssid == "LegacyWpa");
        CHECK(result.networks[3].signal_dbm == -68);
        CHECK(result.networks[3].security == "WPA");

        CHECK(result.networks[4].ssid == "OldWep");
        CHECK(result.networks[4].signal_dbm == -75);
        CHECK(result.networks[4].security == "WEP");

        CHECK(result.networks[5].ssid == "WeakSignal");
        CHECK(result.networks[5].signal_dbm == -1000);
        CHECK(result.networks[5].security == "OPEN");

        bool saw_scan = false;
        bool saw_results = false;
        for (const auto &call : runner.Calls()) {
            if (ExecutableName(call.command.executable) != "wpa_cli") {
                continue;
            }
            CHECK(call.capture_stdout);
            CHECK(call.capture_stderr);
            CHECK(call.max_output_bytes == 262144);
            CHECK(call.timeout <= std::chrono::milliseconds(8000));
            CHECK(call.timeout > std::chrono::milliseconds(0));
            if (call.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan"}) {
                saw_scan = true;
                CHECK(call.timeout == std::chrono::milliseconds(8000));
            } else if (call.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan_results"}) {
                saw_results = true;
            }
        }
        CHECK(saw_scan);
        CHECK(saw_results);
    }

    TEST_CASE("wpa_cli busy trigger retries scan_results across empty and transient failures") {
        NullLogger logger;
        oc::process::FakeRunner runner;
        int results_attempts = 0;
        runner.SetHandler([&](const oc::process::Request &request) {
            const auto name = ExecutableName(request.command.executable);
            if (name == "wpa_cli" && request.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan"}) {
                return FailedWith(1, "", "FAIL-BUSY\n");
            }
            if (name == "wpa_cli" &&
                request.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan_results"}) {
                ++results_attempts;
                if (results_attempts == 1) {
                    return SucceededWith("bssid / frequency / signal level / flags / ssid\n");
                }
                if (results_attempts == 2) {
                    return FailedWith(1, "", "temporary ctrl socket error");
                }
                return SucceededWith("bssid / frequency / signal level / flags / ssid\n"
                                     "aa:bb:cc:dd:ee:10\t2412\t-58\t[WPA2-PSK-CCMP][ESS]\tRecoveredNet\n");
            }
            return SpawnFailedWith("not available");
        });

        oc::wifi::WifiScanner scanner(logger, "wlan0", &runner, FastOptions());
        const oc::wifi::WifiScanResult result = scanner.Scan();

        REQUIRE(result.success);
        CHECK(results_attempts == 3);
        REQUIRE(result.networks.size() == 1);
        CHECK(result.networks[0].ssid == "RecoveredNet");
        CHECK(result.networks[0].signal_dbm == -58);
        CHECK(result.networks[0].security == "WPA2");
    }

    TEST_CASE("wpa_cli failure falls back to iw and parses BSS blocks") {
        NullLogger logger;
        oc::process::FakeRunner runner;
        runner.SetHandler([](const oc::process::Request &request) {
            const auto name = ExecutableName(request.command.executable);
            if (name == "wpa_cli") {
                return FailedWith(255, "", "Failed to connect to ctrl_ifname: wlan0");
            }
            if (name == "iw" && request.command.arguments == std::vector<std::string>{"dev", "wlan0", "scan"}) {
                return SucceededWith("BSS aa:bb:cc:dd:ee:01(on wlan0)\n"
                                     "\tfreq: 2412\n"
                                     "\tsignal: -70.00 dBm\n"
                                     "\tcapability: ESS Privacy (0x0411)\n"
                                     "\tSSID: Office\n"
                                     "\tRSN:\t * Version: 1\n"
                                     "BSS aa:bb:cc:dd:ee:02(on wlan0)\n"
                                     "\tsignal: -48.25 dBm\n"
                                     "\tcapability: ESS Privacy (0x0411)\n"
                                     "\tSSID: Office\n"
                                     "\tRSN:\t * Version: 1\n"
                                     "BSS aa:bb:cc:dd:ee:03(on wlan0)\n"
                                     "\tsignal: -63.50 dBm\n"
                                     "\tSSID: LegacyWpa\n"
                                     "\tWPA:\t * Version: 1\n"
                                     "BSS aa:bb:cc:dd:ee:04(on wlan0)\n"
                                     "\tsignal: -71.00 dBm\n"
                                     "\tSSID: OldWep\n"
                                     "\tWEP enabled\n"
                                     "BSS aa:bb:cc:dd:ee:05(on wlan0)\n"
                                     "\tsignal: -55.00 dBm\n"
                                     "\tcapability: ESS (0x0401)\n"
                                     "\tSSID: OpenCafe\n"
                                     "BSS aa:bb:cc:dd:ee:06(on wlan0)\n"
                                     "\tsignal: -40.00 dBm\n"
                                     "\tSSID: \n");
            }
            return SpawnFailedWith("not available");
        });

        oc::wifi::WifiScanner scanner(logger, "wlan0", &runner, FastOptions());
        const oc::wifi::WifiScanResult result = scanner.Scan();

        REQUIRE(result.success);
        REQUIRE(result.networks.size() == 4);

        CHECK(result.networks[0].ssid == "Office");
        CHECK(result.networks[0].signal_dbm == -48);
        CHECK(result.networks[0].security == "WPA2");

        CHECK(result.networks[1].ssid == "OpenCafe");
        CHECK(result.networks[1].signal_dbm == -55);
        CHECK(result.networks[1].security == "OPEN");

        CHECK(result.networks[2].ssid == "LegacyWpa");
        CHECK(result.networks[2].signal_dbm == -63);
        CHECK(result.networks[2].security == "WPA");

        CHECK(result.networks[3].ssid == "OldWep");
        CHECK(result.networks[3].signal_dbm == -71);
        CHECK(result.networks[3].security == "WEP");
    }

    TEST_CASE("wpa_cli scan_results timeout stops retrying and reports combined errors") {
        NullLogger logger;
        oc::process::FakeRunner runner;
        int results_attempts = 0;
        runner.SetHandler([&](const oc::process::Request &request) {
            const auto name = ExecutableName(request.command.executable);
            if (name == "wpa_cli" && request.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan"}) {
                return SucceededWith("OK\n");
            }
            if (name == "wpa_cli" &&
                request.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan_results"}) {
                ++results_attempts;
                return oc::process::TimedOut();
            }
            if (name == "iw") {
                return oc::process::TimedOut();
            }
            return SpawnFailedWith("not available");
        });

        oc::wifi::WifiScanner scanner(logger, "wlan0", &runner, FastOptions());
        const oc::wifi::WifiScanResult result = scanner.Scan();

        CHECK_FALSE(result.success);
        CHECK(results_attempts == 1);
        CHECK(result.error.find("wpa_cli scan_results failed (timed out)") != std::string::npos);
        CHECK(result.error.find("iw scan failed (timed out)") != std::string::npos);
    }

    TEST_CASE("wpa_cli retry loop stops when elapsed deadline expires") {
        NullLogger logger;
        oc::process::FakeRunner runner;
        int results_attempts = 0;
        std::vector<std::chrono::milliseconds> timeouts;
        runner.SetHandler([&](const oc::process::Request &request) {
            const auto name = ExecutableName(request.command.executable);
            if (name == "wpa_cli" && request.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan"}) {
                return SucceededWith("OK\n");
            }
            if (name == "wpa_cli" &&
                request.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan_results"}) {
                ++results_attempts;
                CHECK(request.graceful_shutdown == std::chrono::milliseconds(0));
                timeouts.push_back(request.timeout);
                return SucceededWith("bssid / frequency / signal level / flags / ssid\n");
            }
            if (name == "iw") {
                return FailedWith(1, "", "iw unavailable");
            }
            return SpawnFailedWith("not available");
        });

        oc::wifi::WifiScannerOptions options;
        options.command_timeout = std::chrono::milliseconds(150);
        options.poll_delay = std::chrono::milliseconds(60);

        const auto started = std::chrono::steady_clock::now();
        oc::wifi::WifiScanner scanner(logger, "wlan0", &runner, options);
        const oc::wifi::WifiScanResult result = scanner.Scan();
        const auto elapsed = std::chrono::steady_clock::now() - started;

        CHECK_FALSE(result.success);
        CHECK(results_attempts >= 1);
        CHECK(results_attempts < 6);
        CHECK(elapsed < std::chrono::seconds(1));
        CHECK(result.error.find("wpa_cli scan_results failed (timed out)") != std::string::npos);
        for (const auto timeout : timeouts) {
            CHECK(timeout > std::chrono::milliseconds(0));
            CHECK(timeout <= options.command_timeout);
        }
    }

    TEST_CASE("busy with no cached results and missing binaries report descriptive errors") {
        NullLogger logger;
        oc::process::FakeRunner runner;
        int results_attempts = 0;
        runner.SetHandler([&](const oc::process::Request &request) {
            const auto name = ExecutableName(request.command.executable);
            if (name == "wpa_cli" && request.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan"}) {
                return FailedWith(1, "FAIL-BUSY\n");
            }
            if (name == "wpa_cli" &&
                request.command.arguments == std::vector<std::string>{"-i", "wlan0", "scan_results"}) {
                ++results_attempts;
                return SucceededWith("bssid / frequency / signal level / flags / ssid\n");
            }
            if (name == "iw") {
                return SpawnFailedWith("spawn failed: No such file or directory");
            }
            return SpawnFailedWith("not available");
        });

        oc::wifi::WifiScanner scanner(logger, "wlan0", &runner, FastOptions());
        const oc::wifi::WifiScanResult result = scanner.Scan();

        CHECK_FALSE(result.success);
        CHECK(results_attempts == 6);
        CHECK(result.error.find("wpa_cli scan busy and no cached scan results available") != std::string::npos);
        CHECK(result.error.find("iw scan failed: spawn failed: No such file or directory") != std::string::npos);
    }
}
