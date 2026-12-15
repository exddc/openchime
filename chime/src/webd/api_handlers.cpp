#include "chime/webd_api.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "chime/generated/config_json.h"
#include "chime/webd_apply_manager.h"
#include "chime/webd_auth.h"
#include "chime/webd_config_store.h"
#include "chime/webd_sound_name.h"
#include "chime/webd_ui_assets.h"
#include "oc/config/kv_config.h"
#include "oc/http/json_http.h"
#include "oc/http/static_files.h"
#include "oc/json/json.h"
#include "oc/json/validate.h"
#include "oc/logging/logger.h"
#include "oc/util/filesystem.h"
#include "oc/util/strings.h"
#include "oc/wifi/scan.h"

namespace chime::webd {

using oc::config::ValidationError;
using oc::http::JsonHttpBody;
using oc::http::JsonHttpError;
using oc::http::ServeStaticUi;
using oc::json::JsonParseResult;
using oc::json::JsonValue;
using oc::json::ParseJson;
using oc::json::ReadRequiredString;
using oc::wifi::WifiScanner;
using oc::wifi::WifiScanResult;

namespace {

constexpr const char *kDefaultRingSoundName = "ring-default.wav";
constexpr const char *kReleaseInfoPath = "/etc/openchime-release";
constexpr const char *kAppVersionPath = "/etc/chime-app-version";
constexpr mode_t kRingSoundFileMode = 0644;

uint16_t ReadLe16(std::string_view data, std::size_t offset) {
    return static_cast<uint16_t>(static_cast<unsigned char>(data[offset])) |
           static_cast<uint16_t>(static_cast<uint16_t>(static_cast<unsigned char>(data[offset + 1])) << 8);
}

uint32_t ReadLe32(std::string_view data, std::size_t offset) {
    return static_cast<uint32_t>(static_cast<unsigned char>(data[offset])) |
           (static_cast<uint32_t>(static_cast<unsigned char>(data[offset + 1])) << 8) |
           (static_cast<uint32_t>(static_cast<unsigned char>(data[offset + 2])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(data[offset + 3])) << 24);
}

bool IsValidPcmWav(std::string_view body) {
    if (body.size() < 44 || body.compare(0, 4, "RIFF") != 0 || body.compare(8, 4, "WAVE") != 0) {
        return false;
    }

    bool have_fmt = false;
    bool have_data = false;
    uint16_t audio_format = 0;
    uint16_t channels = 0;
    uint32_t sample_rate = 0;
    uint16_t bits_per_sample = 0;
    std::size_t data_size = 0;

    std::size_t cursor = 12;
    while (cursor <= body.size() - 8) {
        const std::string_view chunk_id = body.substr(cursor, 4);
        const uint32_t chunk_size = ReadLe32(body, cursor + 4);
        const std::size_t chunk_data = cursor + 8;
        if (static_cast<std::size_t>(chunk_size) > body.size() - chunk_data) {
            return false;
        }
        const std::size_t chunk_end = chunk_data + static_cast<std::size_t>(chunk_size);

        if (chunk_id == "fmt ") {
            if (chunk_size < 16) {
                return false;
            }
            audio_format = ReadLe16(body, chunk_data + 0);
            channels = ReadLe16(body, chunk_data + 2);
            sample_rate = ReadLe32(body, chunk_data + 4);
            bits_per_sample = ReadLe16(body, chunk_data + 14);
            have_fmt = true;
        } else if (chunk_id == "data") {
            data_size = static_cast<std::size_t>(chunk_size);
            have_data = true;
        }

        const std::size_t padding = (chunk_size % 2 == 1) ? 1 : 0;
        if (padding > body.size() - chunk_end) {
            return false;
        }
        cursor = chunk_end + padding;
    }

    if (cursor != body.size() || !have_fmt || !have_data) {
        return false;
    }
    if (audio_format != 1 || (channels != 1 && channels != 2) || sample_rate == 0 ||
        (bits_per_sample != 8 && bits_per_sample != 16) || data_size == 0) {
        return false;
    }
    const std::size_t frame_bytes = static_cast<std::size_t>(channels) * static_cast<std::size_t>(bits_per_sample / 8);
    return data_size % frame_bytes == 0;
}

std::filesystem::path ResolveAtomicTarget(const std::filesystem::path &path) {
    std::error_code ec;
    if (!std::filesystem::is_symlink(path, ec) || ec) {
        return path;
    }
    std::filesystem::path target = std::filesystem::read_symlink(path, ec);
    if (ec) {
        return path;
    }
    if (target.is_relative()) {
        target = path.parent_path() / target;
    }
    return target.lexically_normal();
}

void FsyncDirectory(const std::filesystem::path &directory) {
    const int dir_fd = open(directory.c_str(), O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0) {
        return;
    }
    fsync(dir_fd);
    close(dir_fd);
}

bool AtomicCopyFile(const std::filesystem::path &source, const std::filesystem::path &destination, mode_t mode,
                    std::string *error) {
    const std::filesystem::path target = ResolveAtomicTarget(destination);
    const std::filesystem::path directory =
        target.parent_path().empty() ? std::filesystem::path(".") : target.parent_path();

    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        if (error != nullptr) {
            *error = "failed to create directory '" + directory.string() + "': " + ec.message();
        }
        return false;
    }

    const int src_fd = open(source.c_str(), O_RDONLY);
    if (src_fd < 0) {
        if (error != nullptr) {
            *error = "failed to open source '" + source.string() + "': " + std::strerror(errno);
        }
        return false;
    }

    const std::string template_path = (directory / (target.filename().string() + ".tmpXXXXXX")).string();
    std::vector<char> temp_path(template_path.begin(), template_path.end());
    temp_path.push_back('\0');

    const int dst_fd = mkstemp(temp_path.data());
    if (dst_fd < 0) {
        const int saved_errno = errno;
        close(src_fd);
        if (error != nullptr) {
            *error = "mkstemp failed for '" + target.string() + "': " + std::strerror(saved_errno);
        }
        return false;
    }

    const auto fail = [&](const std::string &message) {
        close(src_fd);
        close(dst_fd);
        std::remove(temp_path.data());
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };

    if (fchmod(dst_fd, mode) != 0) {
        return fail("fchmod failed for temp file: " + std::string(std::strerror(errno)));
    }

    std::array<char, 16384> buffer{};
    for (;;) {
        const ssize_t bytes_read = read(src_fd, buffer.data(), buffer.size());
        if (bytes_read < 0) {
            if (errno == EINTR) {
                continue;
            }
            return fail("read failed for '" + source.string() + "': " + std::strerror(errno));
        }
        if (bytes_read == 0) {
            break;
        }
        std::size_t offset = 0;
        const auto total = static_cast<std::size_t>(bytes_read);
        while (offset < total) {
            const ssize_t written = write(dst_fd, buffer.data() + offset, total - offset);
            if (written < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return fail("write failed for temp file: " + std::string(std::strerror(errno)));
            }
            offset += static_cast<std::size_t>(written);
        }
    }

    if (fsync(dst_fd) != 0) {
        return fail("fsync failed for temp file: " + std::string(std::strerror(errno)));
    }

    close(src_fd);
    if (close(dst_fd) != 0) {
        const int saved_errno = errno;
        std::remove(temp_path.data());
        if (error != nullptr) {
            *error = "close failed for temp file: " + std::string(std::strerror(saved_errno));
        }
        return false;
    }

    if (std::rename(temp_path.data(), target.c_str()) != 0) {
        const int saved_errno = errno;
        std::remove(temp_path.data());
        if (error != nullptr) {
            *error = "rename failed for '" + target.string() + "': " + std::strerror(saved_errno);
        }
        return false;
    }

    FsyncDirectory(directory);
    return true;
}

std::string MimeTypeOnly(const std::string &content_type) {
    const std::size_t semicolon = content_type.find(';');
    const std::string raw = semicolon == std::string::npos ? content_type : content_type.substr(0, semicolon);
    return oc::util::ToLower(oc::config::trim(raw));
}

bool EnsureDirectoryExists(const std::string &path, std::string *error) {
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        if (error != nullptr) {
            *error = "exists(" + path + ") failed: " + ec.message();
        }
        return false;
    }

    if (exists) {
        const bool is_directory = std::filesystem::is_directory(path, ec);
        if (ec) {
            if (error != nullptr) {
                *error = "is_directory(" + path + ") failed: " + ec.message();
            }
            return false;
        }
        if (!is_directory) {
            if (error != nullptr) {
                *error = "path exists but is not a directory: " + path;
            }
            return false;
        }
        return true;
    }

    std::filesystem::create_directories(path, ec);
    if (ec) {
        if (error != nullptr) {
            *error = "create_directories(" + path + ") failed: " + ec.message();
        }
        return false;
    }
    return true;
}

void TrySeedDefaultRingSound(const std::string &ring_sounds_dir, const std::string &active_ring_sound_path,
                             oc::logging::Logger &logger) {
    std::error_code ec;
    const std::filesystem::path source_path(active_ring_sound_path);
    const std::filesystem::path target_path = std::filesystem::path(ring_sounds_dir) / kDefaultRingSoundName;

    if (!std::filesystem::exists(source_path, ec) || ec || !std::filesystem::is_regular_file(source_path, ec) || ec) {
        return;
    }
    if (std::filesystem::exists(target_path, ec) || ec) {
        return;
    }

    std::string copy_error;
    if (!AtomicCopyFile(source_path, target_path, kRingSoundFileMode, &copy_error)) {
        logger.Warn("webd", "failed to seed default ring sound: " + copy_error);
    }
}

std::vector<std::string> ReadObservedTopicsFromFile(const std::string &path, std::string *error) {
    std::vector<std::string> topics;
    std::ifstream file(path);
    if (!file.is_open()) {
        std::error_code ec;
        if (std::filesystem::exists(path, ec) && !ec && error != nullptr) {
            *error = "failed to open observed topics file";
        }
        return topics;
    }

    std::set<std::string> seen;
    std::string line;
    while (std::getline(file, line)) {
        const std::string topic = oc::config::trim(line);
        if (topic.empty()) {
            continue;
        }
        if (seen.insert(topic).second) {
            topics.push_back(topic);
        }
    }
    return topics;
}

std::map<std::string, std::string> ReadKeyValueFile(const std::string &path) {
    std::map<std::string, std::string> values;
    std::ifstream file(path);
    if (!file.is_open()) {
        return values;
    }

    std::string line;
    while (std::getline(file, line)) {
        const std::string trimmed = oc::config::trim(line);
        if (trimmed.empty() || trimmed[0] == '#') {
            continue;
        }

        const std::size_t separator = trimmed.find('=');
        if (separator == std::string::npos) {
            continue;
        }

        const std::string key = oc::config::trim(trimmed.substr(0, separator));
        const std::string value = oc::config::trim(trimmed.substr(separator + 1));
        if (!key.empty()) {
            values[key] = value;
        }
    }

    return values;
}

std::string ReadValueOrDefault(const std::map<std::string, std::string> &values, const std::string &key,
                               const std::string &fallback) {
    const auto it = values.find(key);
    if (it == values.end() || it->second.empty()) {
        return fallback;
    }
    return it->second;
}

JsonValue SerializeValidationErrors(const std::vector<ValidationError> &validation_errors) {
    std::vector<JsonValue> items;
    items.reserve(validation_errors.size());
    for (const auto &entry : validation_errors) {
        items.push_back(JsonValue::Object({
            {"field", JsonValue::String(entry.field)},
            {"message", JsonValue::String(entry.message)},
        }));
    }
    return JsonValue::Array(std::move(items));
}

JsonValue SerializeTopics(const std::vector<std::string> &topics) {
    std::vector<JsonValue> items;
    items.reserve(topics.size());
    for (const auto &topic : topics) {
        items.push_back(JsonValue::String(topic));
    }
    return JsonValue::Array(std::move(items));
}

JsonValue SerializeApplyStatus(const ApplyStatus &status) {
    return JsonValue::Object({
        {"job_id", JsonValue::Number(static_cast<double>(status.job_id))},
        {"state", JsonValue::String(status.state)},
        {"started_at_utc", JsonValue::String(status.started_at_utc)},
        {"finished_at_utc", JsonValue::String(status.finished_at_utc)},
        {"error", JsonValue::String(status.error)},
    });
}

JsonValue SerializeCoreConfig(const CoreConfigSnapshot &snapshot, const ApplyStatus &apply) {
    auto fields = generated_config_json::CoreConfigFieldsToJson(snapshot.config);
    fields["wifi_password_set"] = JsonValue::Bool(snapshot.wifi_password_set);
    fields["mqtt_password_set"] = JsonValue::Bool(snapshot.mqtt_password_set);
    fields["apply"] = SerializeApplyStatus(apply);
    return JsonValue::Object(std::move(fields));
}

bool IsApiPath(const std::string &path) {
    return path == "/api" || path.rfind("/api/", 0) == 0;
}

bool IsPublicApi(const HttpRequest &request) {
    if (request.method == "GET" && request.path == "/api/v1/system/version") {
        return true;
    }
    if (request.method == "GET" && request.path == "/api/v1/auth/status") {
        return true;
    }
    if (request.method == "POST" && request.path == "/api/v1/auth/pair") {
        return true;
    }
    if (request.method == "POST" && request.path == "/api/v1/auth/login") {
        return true;
    }
    return false;
}

bool IsMutatingMethod(const std::string &method) {
    return method == "POST" || method == "PUT";
}

} // namespace

WebApi::WebApi(oc::logging::Logger &logger, ConfigStore &config_store, WifiScanner &wifi_scanner,
               ApplyManager &apply_manager, AuthStore &auth_store, std::string ui_dist_dir,
               std::string observed_topics_path, std::string ring_sounds_dir, std::string active_ring_sound_path)
    : logger_(logger), config_store_(config_store), wifi_scanner_(wifi_scanner), apply_manager_(apply_manager),
      auth_store_(auth_store), ui_dist_dir_(std::move(ui_dist_dir)),
      observed_topics_path_(std::move(observed_topics_path)), ring_sounds_dir_(std::move(ring_sounds_dir)),
      active_ring_sound_path_(std::move(active_ring_sound_path)) {
    Register(router_);
}

void WebApi::Register(HttpRouter &router) {
    router.SetMethodNotAllowed(JsonHttpError(405, "method_not_allowed"));
    router.SetNotFound(JsonHttpError(404, "not_found"));
    router.Add("GET", "/api/v1/auth/status",
               [this](const HttpRequest &request) { return auth_store_.HandleStatus(request); });
    router.Add("POST", "/api/v1/auth/pair",
               [this](const HttpRequest &request) { return auth_store_.HandlePair(request); });
    router.Add("POST", "/api/v1/auth/login",
               [this](const HttpRequest &request) { return auth_store_.HandleLogin(request); });
    router.Add("POST", "/api/v1/auth/logout",
               [this](const HttpRequest &request) { return auth_store_.HandleLogout(request); });
    router.Add("GET", "/api/v1/config/core", [this](const HttpRequest &) { return HandleGetCoreConfig(); });
    router.Add("POST", "/api/v1/config/core",
               [this](const HttpRequest &request) { return HandlePostCoreConfig(request); });
    router.Add("GET", "/api/v1/wifi/scan", [this](const HttpRequest &) { return HandleWifiScan(); });
    router.Add("GET", "/api/v1/system/version", [this](const HttpRequest &) { return HandleGetSystemVersion(); });
    router.Add("GET", "/api/v1/mqtt/topics", [this](const HttpRequest &) { return HandleGetObservedTopics(); });
    router.Add("GET", "/api/v1/ring/sounds", [this](const HttpRequest &) { return HandleGetRingSounds(); });
    router.Add("POST", "/api/v1/ring/sounds/select",
               [this](const HttpRequest &request) { return HandleSelectRingSound(request); });
    router.AddPrefix("PUT", "/api/v1/ring/sounds/",
                     [this](const HttpRequest &request) { return HandleUploadRingSound(request); });

    const auto reserved = [this](const HttpRequest &request) { return ReservedNotImplemented(request); };
    router.AddAny("/api/v1/system", reserved);
    router.AddAnyPrefix("/api/v1/system/", reserved);
    router.AddAny("/api/v1/device", reserved);
    router.AddAnyPrefix("/api/v1/device/", reserved);
    router.AddAny("/api/v1/diagnostics", reserved);
    router.AddAnyPrefix("/api/v1/diagnostics/", reserved);

    router.SetFallback([this](const HttpRequest &request) { return HandleFallback(request); });
}

bool WebApi::OffloadToSlowWorker(const HttpRequest &request) {
    return request.method == "POST" && (request.path == "/api/v1/auth/pair" || request.path == "/api/v1/auth/login");
}

HttpResponse WebApi::Handle(const HttpRequest &request) {
    if (!IsApiPath(request.path) || IsPublicApi(request)) {
        return router_.Dispatch(request);
    }
    return AuthorizeAndDispatch(request);
}

HttpResponse WebApi::AuthorizeAndDispatch(const HttpRequest &request) {
    if (!auth_store_.Ready()) {
        return JsonHttpError(503, "auth_unavailable");
    }
    if (!auth_store_.IsPaired()) {
        return JsonHttpError(401, "unpaired");
    }
    const SessionView session = auth_store_.Inspect(request);
    if (!session.authenticated) {
        return JsonHttpError(401, "unauthorized");
    }
    if (IsMutatingMethod(request.method) && !session.csrf_valid) {
        return JsonHttpError(403, "csrf_failed");
    }
    return router_.Dispatch(request);
}

HttpResponse WebApi::HandleGetCoreConfig() {
    SaveResult loaded;
    {
        const std::lock_guard<std::mutex> lock(config_mutex_);
        loaded = config_store_.LoadCoreConfig();
    }
    if (!loaded.success) {
        return JsonHttpError(500, "load_failed", loaded.error);
    }
    return JsonHttpBody(200, SerializeCoreConfig(loaded.snapshot, apply_manager_.CurrentStatus()));
}

HttpResponse WebApi::HandlePostCoreConfig(const HttpRequest &request) {
    if (request.body.size() > kMaxJsonBodyBytes) {
        return JsonHttpError(400, "payload_too_large");
    }
    const JsonParseResult parsed = ParseJson(request.body);
    if (!parsed.success) {
        return JsonHttpError(400, "invalid_json", parsed.error);
    }
    if (parsed.value.type() != JsonValue::Type::kObject) {
        return JsonHttpError(400, "invalid_payload", "payload must be an object");
    }

    std::vector<ValidationError> parse_errors;
    SaveRequest save_request;
    generated_config_json::ReadSaveRequestFromJson(parsed.value, &save_request, &parse_errors);

    if (!parse_errors.empty()) {
        return JsonHttpBody(400, JsonValue::Object({
                                     {"error", JsonValue::String("validation_failed")},
                                     {"validation_errors", SerializeValidationErrors(parse_errors)},
                                 }));
    }

    const bool missing_success_sound = !GetObjectField(parsed.value, "notification_success_sound_path").has_value();
    const bool missing_failure_sound = !GetObjectField(parsed.value, "notification_failure_sound_path").has_value();

    SaveResult saved;
    {
        const std::lock_guard<std::mutex> lock(config_mutex_);
        if (missing_success_sound || missing_failure_sound) {
            const SaveResult loaded = config_store_.LoadCoreConfig();
            if (!loaded.success) {
                return JsonHttpError(500, "save_failed", loaded.error);
            }
            if (missing_success_sound) {
                save_request.config.notification_success_sound_path =
                    loaded.snapshot.config.notification_success_sound_path;
            }
            if (missing_failure_sound) {
                save_request.config.notification_failure_sound_path =
                    loaded.snapshot.config.notification_failure_sound_path;
            }
        }
        saved = config_store_.SaveCoreConfig(save_request);
    }

    if (!saved.validation_errors.empty()) {
        return JsonHttpBody(400, JsonValue::Object({
                                     {"error", JsonValue::String("validation_failed")},
                                     {"validation_errors", SerializeValidationErrors(saved.validation_errors)},
                                 }));
    }
    if (!saved.success) {
        return JsonHttpError(500, "save_failed", saved.error);
    }

    const ApplyStatus apply = apply_manager_.StartApply();
    return JsonHttpBody(200, SerializeCoreConfig(saved.snapshot, apply));
}

HttpResponse WebApi::HandleWifiScan() {
    WifiScanResult scan;
    {
        const std::lock_guard<std::mutex> lock(wifi_scan_mutex_);
        scan = wifi_scanner_.Scan();
    }
    if (!scan.success) {
        return JsonHttpError(503, "scan_failed", scan.error);
    }

    std::vector<JsonValue> networks;
    networks.reserve(scan.networks.size());
    for (const auto &network : scan.networks) {
        networks.push_back(JsonValue::Object({
            {"ssid", JsonValue::String(network.ssid)},
            {"signal_dbm", JsonValue::Number(static_cast<double>(network.signal_dbm))},
            {"security", JsonValue::String(network.security)},
        }));
    }
    return JsonHttpBody(200, JsonValue::Object({
                                 {"networks", JsonValue::Array(std::move(networks))},
                             }));
}

HttpResponse WebApi::HandleGetSystemVersion() {
    const std::map<std::string, std::string> release_values = ReadKeyValueFile(kReleaseInfoPath);
    const std::string chime_version_fallback = ReadValueOrDefault(
        release_values, "CHIME_APP_VERSION_FULL", ReadValueOrDefault(release_values, "CHIME_APP_VERSION", "unknown"));
    const std::string app_version_file = oc::util::ReadTrimmedFile(kAppVersionPath);
    const std::string chime_version = app_version_file.empty() ? chime_version_fallback : app_version_file;
    const std::string os_version =
        ReadValueOrDefault(release_values, "OPENCHIME_OS_VERSION_FULL",
                           ReadValueOrDefault(release_values, "OPENCHIME_OS_VERSION", "unknown"));
    const std::string config_version = ReadValueOrDefault(release_values, "CHIME_CONFIG_VERSION", "unknown");

    return JsonHttpBody(200, JsonValue::Object({
                                 {"chime_version", JsonValue::String(chime_version)},
                                 {"os_version", JsonValue::String(os_version)},
                                 {"config_version", JsonValue::String(config_version)},
                             }));
}

HttpResponse WebApi::HandleGetObservedTopics() {
    std::string read_error;
    const std::vector<std::string> topics = ReadObservedTopicsFromFile(observed_topics_path_, &read_error);
    if (!read_error.empty()) {
        logger_.Warn("webd", read_error + " path=" + observed_topics_path_);
    }
    return JsonHttpBody(200, JsonValue::Object({
                                 {"topics", SerializeTopics(topics)},
                             }));
}

HttpResponse WebApi::HandleGetRingSounds() {
    const std::lock_guard<std::mutex> lock(sounds_mutex_);

    std::string ensure_error;
    if (!EnsureDirectoryExists(ring_sounds_dir_, &ensure_error)) {
        return JsonHttpError(500, "ring_sounds_unavailable", ensure_error);
    }

    TrySeedDefaultRingSound(ring_sounds_dir_, active_ring_sound_path_, logger_);

    const std::string selected_path = ring_sounds_dir_ + "/selected.txt";
    std::string selected_name = oc::util::ReadTrimmedFile(selected_path);

    std::vector<std::string> sounds;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(ring_sounds_dir_, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (!IsSafeSoundName(name)) {
            continue;
        }
        sounds.push_back(name);
    }
    if (ec) {
        logger_.Warn("webd", "failed to iterate ring sounds directory: " + ring_sounds_dir_ + " error=" + ec.message());
    }
    std::sort(sounds.begin(), sounds.end());

    bool selected_name_valid = IsSafeSoundName(selected_name);
    if (selected_name_valid) {
        selected_name_valid = std::find(sounds.begin(), sounds.end(), selected_name) != sounds.end();
    }
    if (!selected_name_valid && !selected_name.empty()) {
        selected_name.clear();
        std::string clear_error;
        if (!oc::util::AtomicWriteFile(selected_path, "", kRingSoundFileMode, &clear_error)) {
            logger_.Warn("webd",
                         "failed to clear invalid selected sound file: " + selected_path + " error=" + clear_error);
        }
    }

    return JsonHttpBody(200, JsonValue::Object({
                                 {"selected_sound", JsonValue::String(selected_name)},
                                 {"sounds", SerializeTopics(sounds)},
                             }));
}

HttpResponse WebApi::HandleUploadRingSound(const HttpRequest &request) {
    const std::string prefix = "/api/v1/ring/sounds/";
    const std::string sound_name = request.path.substr(prefix.size());
    if (!IsSafeSoundName(sound_name)) {
        return JsonHttpError(400, "invalid_sound_name", "Use ring-*.wav");
    }
    if (request.has_content_type) {
        const std::string mime_type = MimeTypeOnly(request.content_type);
        if (mime_type != "audio/wav" && mime_type != "audio/x-wav") {
            return JsonHttpError(415, "invalid_payload", "payload is not a WAV file");
        }
    }
    if (!IsValidPcmWav(request.body)) {
        return JsonHttpError(415, "invalid_payload", "payload is not a valid PCM WAV file");
    }

    const std::lock_guard<std::mutex> lock(sounds_mutex_);

    std::string ensure_error;
    if (!EnsureDirectoryExists(ring_sounds_dir_, &ensure_error)) {
        return JsonHttpError(500, "ring_sounds_unavailable", ensure_error);
    }

    std::size_t other_files = 0;
    std::uint64_t other_bytes = 0;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(ring_sounds_dir_, ec)) {
        if (ec) {
            break;
        }
        std::error_code file_ec;
        if (!entry.is_regular_file(file_ec) || file_ec) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        if (!IsSafeSoundName(name) || name == sound_name) {
            continue;
        }
        ++other_files;
        const std::uint64_t size = std::filesystem::file_size(entry.path(), file_ec);
        if (!file_ec) {
            other_bytes += size;
        }
    }
    if (ec) {
        return JsonHttpError(500, "ring_sounds_unavailable",
                             "failed to inspect ring sounds directory: " + ec.message());
    }
    if (other_files + 1 > kMaxRingSoundFiles) {
        return JsonHttpError(507, "storage_limit_exceeded", "maximum number of ring sounds reached");
    }
    if (request.body.size() > kMaxRingSoundsTotalBytes ||
        other_bytes > static_cast<std::uint64_t>(kMaxRingSoundsTotalBytes - request.body.size())) {
        return JsonHttpError(507, "storage_limit_exceeded", "ring sound storage quota exceeded");
    }

    const std::filesystem::path sound_path = std::filesystem::path(ring_sounds_dir_) / sound_name;
    std::string write_error;
    if (!oc::util::AtomicWriteFile(sound_path.string(), request.body, kRingSoundFileMode, &write_error)) {
        return JsonHttpError(500, "save_failed", write_error);
    }

    return JsonHttpBody(200, JsonValue::Object({
                                 {"uploaded", JsonValue::String(sound_name)},
                             }));
}

HttpResponse WebApi::HandleSelectRingSound(const HttpRequest &request) {
    if (request.body.size() > kMaxJsonBodyBytes) {
        return JsonHttpError(400, "payload_too_large");
    }
    const JsonParseResult parsed = ParseJson(request.body);
    if (!parsed.success || parsed.value.type() != JsonValue::Type::kObject) {
        return JsonHttpError(400, "invalid_json", "payload must be an object");
    }

    std::vector<ValidationError> parse_errors;
    const auto sound_name = ReadRequiredString(parsed.value, "name", &parse_errors);
    if (!parse_errors.empty() || !sound_name.has_value() || !IsSafeSoundName(*sound_name)) {
        return JsonHttpError(400, "invalid_sound_name", "Use ring-*.wav");
    }

    const std::lock_guard<std::mutex> lock(sounds_mutex_);

    std::string ensure_error;
    if (!EnsureDirectoryExists(ring_sounds_dir_, &ensure_error)) {
        return JsonHttpError(500, "ring_sounds_unavailable", ensure_error);
    }

    const std::filesystem::path source = std::filesystem::path(ring_sounds_dir_) / *sound_name;
    std::error_code ec;
    const bool source_exists = std::filesystem::exists(source, ec);
    if (ec) {
        return JsonHttpError(500, "ring_sounds_unavailable", "failed to inspect sound file: " + ec.message());
    }
    const bool source_regular = source_exists && std::filesystem::is_regular_file(source, ec);
    if (ec) {
        return JsonHttpError(500, "ring_sounds_unavailable", "failed to inspect sound file: " + ec.message());
    }
    if (!source_regular) {
        return JsonHttpError(404, "not_found", "sound file does not exist");
    }

    const std::filesystem::path target_path(active_ring_sound_path_);
    std::string activate_error;
    if (!AtomicCopyFile(source, target_path, kRingSoundFileMode, &activate_error)) {
        return JsonHttpError(500, "activate_failed", activate_error);
    }

    bool selection_persisted = true;
    const std::string selected_path = ring_sounds_dir_ + "/selected.txt";
    std::string selected_error;
    if (!oc::util::AtomicWriteFile(selected_path, *sound_name + "\n", kRingSoundFileMode, &selected_error)) {
        selection_persisted = false;
        logger_.Warn("webd", "failed to write selected file: " + selected_path + " error=" + selected_error);
    }

    return JsonHttpBody(200, JsonValue::Object({
                                 {"selected", JsonValue::String(*sound_name)},
                                 {"selection_persisted", JsonValue::Bool(selection_persisted)},
                             }));
}

HttpResponse WebApi::ReservedNotImplemented(const HttpRequest &request) const {
    return JsonHttpBody(501, JsonValue::Object({
                                 {"error", JsonValue::String("not_implemented")},
                                 {"message", JsonValue::String("reserved endpoint")},
                                 {"path", JsonValue::String(request.path)},
                             }));
}

HttpResponse WebApi::HandleFallback(const HttpRequest &request) const {
    if (const auto ui_response = ServeStaticUi(ui_dist_dir_, request); ui_response.has_value()) {
        return *ui_response;
    }
    if (request.method == "GET" && request.path == "/") {
        HttpResponse response;
        response.status = 200;
        response.content_type = "text/html; charset=utf-8";
        response.body = MainPageHtml();
        return response;
    }
    return JsonHttpError(404, "not_found");
}

} // namespace chime::webd
