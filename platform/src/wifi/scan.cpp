#include "oc/wifi/scan.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <map>
#if defined(__APPLE__)
#include <regex>
#endif
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

#include "oc/config/kv_config.h"
#include "oc/logging/logger.h"
#include "oc/process/runner.h"
#include "oc/util/strings.h"

namespace oc::wifi {
namespace {

#if defined(__APPLE__)
constexpr const char *kAirportPath =
    "/System/Library/PrivateFrameworks/Apple80211.framework/Versions/Current/Resources/airport";
#endif

std::string SecurityFromFlags(const std::string &flags);

std::string ResolveExecutable(const std::string &executable) {
    if (executable.find('/') != std::string::npos) {
        return executable;
    }

    constexpr const char *kLookupDirs[] = {"/usr/sbin", "/sbin", "/usr/bin", "/bin"};
    for (const char *directory : kLookupDirs) {
        const std::string candidate = std::string(directory) + "/" + executable;
        if (access(candidate.c_str(), X_OK) == 0) {
            return candidate;
        }
    }
    return executable;
}

std::vector<std::string> SplitLines(const std::string &input) {
    std::vector<std::string> lines;
    std::istringstream stream(input);
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }
    return lines;
}

std::vector<std::string> SplitTabs(const std::string &input) {
    std::vector<std::string> fields;
    std::string current;
    for (const char c : input) {
        if (c == '\t') {
            fields.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    fields.push_back(current);
    return fields;
}

std::string OneLineOutput(std::string output, std::size_t max_chars) {
    for (char &ch : output) {
        if (ch == '\n' || ch == '\r' || ch == '\t') {
            ch = ' ';
        }
    }
    output = oc::config::trim(output);
    if (output.size() <= max_chars) {
        return output;
    }
    return output.substr(0, max_chars) + "...";
}

std::string CombinedOutput(const oc::process::Result &result) {
    if (result.stdout_data.empty()) {
        return result.stderr_data;
    }
    if (result.stderr_data.empty()) {
        return result.stdout_data;
    }
    return result.stdout_data + " " + result.stderr_data;
}

std::string DescribeCommandFailure(const std::string &command, const oc::process::Result &command_result) {
    std::string details = command + " failed";
    switch (command_result.outcome) {
    case oc::process::Outcome::TimedOut:
        details += " (timed out)";
        break;
    case oc::process::Outcome::Cancelled:
        details += " (cancelled)";
        break;
    case oc::process::Outcome::Exited:
        details += " (exit=" + std::to_string(command_result.exit_code) + ")";
        break;
    case oc::process::Outcome::Signaled:
        details += " (signal=" + std::to_string(command_result.terminating_signal) + ")";
        break;
    case oc::process::Outcome::SpawnFailed:
        break;
    }

    const std::string output = OneLineOutput(CombinedOutput(command_result), 180);
    if (!output.empty()) {
        details += ": " + output;
    } else if (!command_result.error.empty()) {
        details += ": " + command_result.error;
    }
    return details;
}

bool ContainsBusySignal(const std::string &output) {
    const std::string lowered = oc::util::ToLower(output);
    return lowered.find("busy") != std::string::npos;
}

std::vector<WifiNetwork> ParseWpaCliScanResults(const std::string &output) {
    std::vector<WifiNetwork> networks;
    for (const auto &line : SplitLines(output)) {
        if (line.empty() || line.rfind("bssid", 0) == 0) {
            continue;
        }

        const std::vector<std::string> fields = SplitTabs(line);
        if (fields.size() < 5) {
            continue;
        }

        int signal = -1000;
        if (!fields[2].empty()) {
            char *end = nullptr;
            const long parsed = std::strtol(fields[2].c_str(), &end, 10);
            if (end != nullptr && *end == '\0') {
                signal = static_cast<int>(parsed);
            }
        }

        WifiNetwork network;
        network.ssid = fields[4];
        network.signal_dbm = signal;
        network.security = SecurityFromFlags(fields[3]);
        if (!network.ssid.empty()) {
            networks.push_back(std::move(network));
        }
    }
    return networks;
}

std::string SecurityFromFlags(const std::string &flags) {
    if (flags.find("WPA3") != std::string::npos) {
        return "WPA3";
    }
    if (flags.find("WPA2") != std::string::npos || flags.find("RSN") != std::string::npos) {
        return "WPA2";
    }
    if (flags.find("WPA") != std::string::npos) {
        return "WPA";
    }
    if (flags.find("WEP") != std::string::npos) {
        return "WEP";
    }
    return "OPEN";
}

std::vector<WifiNetwork> DeduplicateStrongest(const std::vector<WifiNetwork> &input) {
    std::map<std::string, WifiNetwork> deduped;
    for (const auto &network : input) {
        if (network.ssid.empty()) {
            continue;
        }
        const auto it = deduped.find(network.ssid);
        if (it == deduped.end() || network.signal_dbm > it->second.signal_dbm) {
            deduped[network.ssid] = network;
        }
    }

    std::vector<WifiNetwork> output;
    output.reserve(deduped.size());
    for (const auto &[_, network] : deduped) {
        output.push_back(network);
    }

    std::sort(output.begin(), output.end(),
              [](const WifiNetwork &a, const WifiNetwork &b) { return a.signal_dbm > b.signal_dbm; });
    return output;
}

#if defined(__APPLE__)
std::string JoinFieldsFrom(const std::vector<std::string> &fields, std::size_t start_index) {
    if (start_index >= fields.size()) {
        return "";
    }

    std::string output;
    for (std::size_t i = start_index; i < fields.size(); ++i) {
        if (i > start_index) {
            output.push_back(' ');
        }
        output += fields[i];
    }
    return output;
}
#endif

} // namespace

WifiScanner::WifiScanner(oc::logging::Logger &logger, std::string interface_name, oc::process::Runner *runner,
                         WifiScannerOptions options)
    : logger_(logger), interface_name_(std::move(interface_name)), runner_(runner), options_(options) {}

oc::process::Result WifiScanner::RunCommand(const std::string &executable, std::vector<std::string> arguments,
                                            std::chrono::milliseconds timeout) const {
    oc::process::Request request;
    request.command.executable = ResolveExecutable(executable);
    request.command.arguments = std::move(arguments);
    request.timeout = timeout;
    request.graceful_shutdown = std::chrono::milliseconds(0);
    request.capture_stdout = true;
    request.capture_stderr = true;
    request.max_output_bytes = options_.max_output_bytes;
    oc::process::Runner &active_runner = runner_ != nullptr ? *runner_ : default_runner_;
    return active_runner.Run(request);
}

#if defined(__APPLE__)
WifiScanResult WifiScanner::ScanWithAirport() const {
    WifiScanResult result;

    const oc::process::Result scan_output = RunCommand(kAirportPath, {"-s"}, options_.command_timeout);
    if (!oc::process::Succeeded(scan_output)) {
        result.error = DescribeCommandFailure("airport scan", scan_output);
        return result;
    }

    static const std::regex bssid_regex("([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}");

    std::vector<WifiNetwork> networks;
    for (const auto &raw_line : SplitLines(scan_output.stdout_data)) {
        const std::string line = oc::config::trim(raw_line);
        if (line.empty() || line.rfind("SSID", 0) == 0) {
            continue;
        }

        std::smatch match;
        if (!std::regex_search(line, match, bssid_regex)) {
            continue;
        }

        const std::string ssid = oc::config::trim(line.substr(0, match.position()));
        if (ssid.empty()) {
            continue;
        }

        const std::string remainder = oc::config::trim(line.substr(match.position() + match.length()));
        std::istringstream remainder_stream(remainder);
        std::vector<std::string> fields;
        std::string token;
        while (remainder_stream >> token) {
            fields.push_back(token);
        }
        if (fields.empty()) {
            continue;
        }

        int signal_dbm = -1000;
        char *end = nullptr;
        const long parsed = std::strtol(fields[0].c_str(), &end, 10);
        if (end != nullptr && *end == '\0') {
            signal_dbm = static_cast<int>(parsed);
        }

        const std::string security_field = JoinFieldsFrom(fields, 4);

        WifiNetwork network;
        network.ssid = ssid;
        network.signal_dbm = signal_dbm;
        network.security = SecurityFromFlags(security_field);
        networks.push_back(std::move(network));
    }

    result.networks = DeduplicateStrongest(networks);
    result.success = true;
    return result;
}
#endif

WifiScanResult WifiScanner::Scan() const {
#if defined(__APPLE__)
    WifiScanResult airport_result = ScanWithAirport();
    if (airport_result.success) {
        return airport_result;
    }
    logger_.Warn("webd", "airport scan failed, falling back to Linux scanners");
#endif

    WifiScanResult primary = ScanWithWpaCli();
    if (primary.success) {
        return primary;
    }

    logger_.Warn("webd", "wpa_cli scan failed, falling back to iw: " + primary.error);
    WifiScanResult fallback = ScanWithIw();
    if (fallback.success) {
        return fallback;
    }

    logger_.Warn("webd", "iw scan failed: " + fallback.error);
    WifiScanResult result;
    result.success = false;
    result.error = "wifi scan failed: " + primary.error + " | " + fallback.error;
    return result;
}

WifiScanResult WifiScanner::ScanWithWpaCli() const {
    WifiScanResult result;

    const oc::process::Result trigger =
        RunCommand("wpa_cli", {"-i", interface_name_, "scan"}, options_.command_timeout);
    const bool trigger_ok = oc::process::Succeeded(trigger);
    const bool trigger_busy =
        !trigger_ok && (ContainsBusySignal(trigger.stdout_data) || ContainsBusySignal(trigger.stderr_data));
    if (!trigger_ok && !trigger_busy) {
        result.error = DescribeCommandFailure("wpa_cli scan", trigger);
        return result;
    }

    constexpr int kScanResultsAttempts = 6;
    const auto poll_deadline = std::chrono::steady_clock::now() + options_.command_timeout;
    std::vector<WifiNetwork> networks;
    std::string last_scan_results_error;

    auto remaining_ms = [&]() {
        const auto now = std::chrono::steady_clock::now();
        if (now >= poll_deadline) {
            return std::chrono::milliseconds{0};
        }
        return std::chrono::duration_cast<std::chrono::milliseconds>(poll_deadline - now);
    };

    for (int attempt = 0; attempt < kScanResultsAttempts; ++attempt) {
        auto remaining = remaining_ms();
        if (options_.poll_delay.count() > 0) {
            if (remaining > options_.poll_delay) {
                std::this_thread::sleep_for(options_.poll_delay);
                remaining = remaining_ms();
            } else {
                remaining = std::chrono::milliseconds{0};
            }
        }
        if (remaining.count() <= 0) {
            if (last_scan_results_error.empty()) {
                last_scan_results_error = "wpa_cli scan_results failed (timed out)";
            }
            break;
        }

        const oc::process::Result scan_results =
            RunCommand("wpa_cli", {"-i", interface_name_, "scan_results"}, remaining);
        if (!oc::process::Succeeded(scan_results)) {
            last_scan_results_error = DescribeCommandFailure("wpa_cli scan_results", scan_results);
            if (scan_results.outcome == oc::process::Outcome::TimedOut) {
                break;
            }
            continue;
        }

        networks = ParseWpaCliScanResults(scan_results.stdout_data);
        if (!networks.empty()) {
            break;
        }
    }

    if (networks.empty()) {
        if (!last_scan_results_error.empty()) {
            result.error = last_scan_results_error;
        } else if (trigger_busy) {
            result.error = "wpa_cli scan busy and no cached scan results available";
        } else {
            result.error = "wpa_cli returned no scan results";
        }
        return result;
    }

    result.networks = DeduplicateStrongest(networks);
    result.success = true;
    return result;
}

WifiScanResult WifiScanner::ScanWithIw() const {
    WifiScanResult result;
    const oc::process::Result iw_output = RunCommand("iw", {"dev", interface_name_, "scan"}, options_.command_timeout);
    if (!oc::process::Succeeded(iw_output)) {
        result.error = DescribeCommandFailure("iw scan", iw_output);
        return result;
    }

    std::vector<WifiNetwork> networks;
    WifiNetwork current;
    bool in_block = false;

    auto push_current = [&]() {
        if (in_block && !current.ssid.empty()) {
            if (current.security.empty()) {
                current.security = "OPEN";
            }
            networks.push_back(current);
        }
        current = WifiNetwork{};
        in_block = false;
    };

    for (const auto &line : SplitLines(iw_output.stdout_data)) {
        const std::string trimmed = oc::config::trim(line);
        if (trimmed.rfind("BSS ", 0) == 0) {
            push_current();
            in_block = true;
            continue;
        }

        if (!in_block) {
            continue;
        }

        if (trimmed.rfind("SSID:", 0) == 0) {
            current.ssid = oc::config::trim(trimmed.substr(5));
            continue;
        }

        if (trimmed.rfind("signal:", 0) == 0) {
            std::string value = oc::config::trim(trimmed.substr(7));
            const auto space = value.find(' ');
            if (space != std::string::npos) {
                value = value.substr(0, space);
            }
            char *end = nullptr;
            const double parsed = std::strtod(value.c_str(), &end);
            if (end != nullptr && *end == '\0') {
                current.signal_dbm = static_cast<int>(parsed);
            }
            continue;
        }

        if (trimmed.rfind("RSN:", 0) == 0) {
            current.security = "WPA2";
            continue;
        }

        if (trimmed.rfind("WPA:", 0) == 0) {
            current.security = "WPA";
            continue;
        }

        if (trimmed.find("WEP") != std::string::npos) {
            current.security = "WEP";
        }
    }

    push_current();

    result.networks = DeduplicateStrongest(networks);
    result.success = true;
    return result;
}

} // namespace oc::wifi
