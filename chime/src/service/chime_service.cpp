#include "chime/chime_service.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>

#include "oc/config/kv_config.h"
#include "oc/logging/logger.h"
#include "oc/mqtt/topic.h"
#include "oc/runtime/signal_handler.h"
#include "oc/util/filesystem.h"
#include "oc/util/platform.h"
#include "oc/util/strings.h"
#include "oc/util/time.h"

namespace chime {
namespace {
constexpr std::time_t kMinimumSaneEpoch = 1704067200;
constexpr std::size_t kMaxPayloadLogBytes = 256;
constexpr std::size_t kMaxObservedTopics = 256;
constexpr mode_t kObservedTopicsMode = 0644;

class MosquittoMqttClient final : public MqttClient {
  public:
    MosquittoMqttClient(oc::logging::Logger &logger, oc::mqtt::EventHandler &handler) : client_(logger, handler) {}

    bool Connect(const std::string &host, int port, const oc::mqtt::ConnectOptions &options) override {
        return client_.Connect(host, port, options);
    }

    int Loop(int timeout_ms, int max_packets) override { return client_.Loop(timeout_ms, max_packets); }

    bool Reconnect() override { return client_.Reconnect(); }

    bool Disconnect() override { return client_.Disconnect(); }

    bool Subscribe(const std::string &topic, int qos) override { return client_.Subscribe(topic, qos); }

    bool Publish(const std::string &topic, const std::string &payload, int qos, bool retain) override {
        return client_.Publish(topic, payload, qos, retain);
    }

    std::string LastError() const override { return client_.LastError(); }

  private:
    oc::mqtt::Client client_;
};

const char *MqttConnackString(int rc) {
    switch (rc) {
    case 0:
        return "Connection Accepted";
    case 1:
        return "Connection Refused: Unacceptable Protocol Version";
    case 2:
        return "Connection Refused: Identifier Rejected";
    case 3:
        return "Connection Refused: Server Unavailable";
    case 4:
        return "Connection Refused: Bad Username or Password";
    case 5:
        return "Connection Refused: Not Authorized";
    default:
        return "Connection Refused";
    }
}

const char *MqttErrorString(int rc) {
    return rc == 0 ? "No error" : "MQTT error";
}

void SleepInterruptible(std::chrono::milliseconds duration, std::chrono::milliseconds slice,
                        const std::function<bool()> &should_stop) {
    const auto effective_slice = std::max(std::chrono::milliseconds(1), slice);
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (!should_stop()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        std::this_thread::sleep_for(std::min(effective_slice, std::max(std::chrono::milliseconds(1), remaining)));
    }
}

} // namespace

ChimeService::ChimeService(const ChimeConfig &config, oc::logging::Logger &logger, AudioPlayer &audio_player,
                           const WifiMonitor &wifi_monitor, std::string observed_topics_path,
                           MqttClientFactory mqtt_client_factory, ChimeServiceTiming timing)
    : config_(config), logger_(logger), audio_player_(audio_player), wifi_monitor_(wifi_monitor),
      observed_topics_path_(std::move(observed_topics_path)), timing_(timing) {
    mqtt_client_ =
        mqtt_client_factory ? mqtt_client_factory(*this) : std::make_unique<MosquittoMqttClient>(logger_, *this);
    if (!mqtt_client_) {
        mqtt_client_ = std::make_unique<MosquittoMqttClient>(logger_, *this);
    }
}

int ChimeService::Run(oc::runtime::SignalHandler &signal_handler) {
    return RunLoop([&signal_handler]() { return signal_handler.ShouldStop(); },
                   [&signal_handler]() { return signal_handler.LastSignal(); });
}

int ChimeService::Run(std::stop_token stop_token) {
    return RunLoop([&stop_token]() { return stop_token.stop_requested(); }, []() { return 0; });
}

int ChimeService::RunLoop(const std::function<bool()> &should_stop, const std::function<int()> &last_signal) {
    reset_backoff_.store(false, std::memory_order_relaxed);
    clock_was_unsynced_ = !oc::util::ClockIsSane(kMinimumSaneEpoch);
    if (clock_was_unsynced_) {
        logger_.Warn("time", "system clock appears unsynchronized (unix=" +
                                 std::to_string(static_cast<long long>(std::time(nullptr))) +
                                 "). verify NTP/time sync");
    }

    logger_.Info("chime", "service starting (pid=" + std::to_string(getpid()) + ")");

    const auto poll_slice = std::max(std::chrono::milliseconds(1), timing_.poll_slice);

    if (!MqttBrokerConfigured(config_)) {
        logger_.Error("mqtt", "mqtt_host is not configured; ring service waiting for setup via chime-webd. "
                              "no broker connection will be attempted");
        auto last_reminder = std::chrono::steady_clock::now();
        while (!should_stop()) {
            SleepInterruptible(std::chrono::seconds(1), poll_slice, should_stop);
            if (should_stop()) {
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - last_reminder >= timing_.health_log_interval) {
                logger_.Warn("mqtt", "mqtt_host is still not configured; waiting for setup via chime-webd");
                last_reminder = now;
            }
        }

        const int sig = last_signal ? last_signal() : 0;
        if (sig != 0) {
            logger_.Info("chime", "shutdown requested by signal " + oc::runtime::SignalHandler::SignalName(sig));
        } else {
            logger_.Info("chime", "shutdown requested");
        }
        logger_.Info("chime", "service stopped");
        return 0;
    }

    logger_.Info("mqtt", "broker=" + config_.mqtt_host + ":" + std::to_string(config_.mqtt_port) +
                             " client_id=" + config_.mqtt_client_id);
    logger_.Info("mqtt", "auth username=" + (config_.mqtt_username.empty() ? "<none>" : config_.mqtt_username) +
                             " password_set=" + oc::util::BoolToString(!config_.mqtt_password.empty()));
    logger_.Info("mqtt",
                 "tls enabled=" + oc::util::BoolToString(config_.mqtt_tls_enabled) +
                     " validate_cert=" + oc::util::BoolToString(config_.mqtt_tls_validate_certificate) +
                     " ca_file=" + (config_.mqtt_tls_ca_file.empty() ? "<default/system>" : config_.mqtt_tls_ca_file));
    logger_.Info("mqtt", "subscribe topics=" + oc::util::Join(config_.mqtt_topics, ",") +
                             " qos=" + std::to_string(config_.mqtt_subscribe_qos));
    logger_.Info("mqtt", "heartbeat interval=" + std::to_string(config_.heartbeat_interval) +
                             "s topic=" + config_.heartbeat_topic);
    logger_.Info("audio", "enabled=" + oc::util::BoolToString(config_.audio_enabled) +
                              " ring_topic=" + config_.ring_topic + " sound_path=" + config_.sound_path);
    logger_.Info("audio", "notifications success_path=" + config_.notification_success_sound_path +
                              " failure_path=" + config_.notification_failure_sound_path +
                              " volume=" + std::to_string(config_.volume_notifications));
    logger_.Info("wifi", "monitor interface=" + config_.wifi_interface +
                             " interval=" + std::to_string(config_.wifi_check_interval) + "s");

    if (config_.audio_enabled && oc::util::IsLinux()) {
        const auto validate_audio_file = [this](const std::string &path, const std::string &label) {
            if (!oc::util::FileExists(path)) {
                logger_.Warn("audio", "configured " + label + " file does not exist or is not readable: " + path);
            }
        };
        validate_audio_file(config_.sound_path, "ring sound");
        validate_audio_file(config_.notification_success_sound_path, "notification success sound");
        validate_audio_file(config_.notification_failure_sound_path, "notification failure sound");
    }

    const auto min_backoff = std::max(std::chrono::milliseconds(1), timing_.reconnect_min_delay);
    const auto max_backoff = std::max(min_backoff, timing_.reconnect_max_delay);
    const int loop_timeout_ms = std::max(1, static_cast<int>(timing_.mqtt_loop_timeout.count()));

    oc::mqtt::ConnectOptions options;
    options.client_id = config_.mqtt_client_id;
    options.username = config_.mqtt_username;
    options.password = config_.mqtt_password;
    options.tls_enabled = config_.mqtt_tls_enabled;
    options.tls_validate_certificate = config_.mqtt_tls_validate_certificate;
    options.tls_ca_file = config_.mqtt_tls_ca_file;
    options.tls_cert_file = config_.mqtt_tls_cert_file;
    options.tls_key_file = config_.mqtt_tls_key_file;
    options.keepalive_seconds = 60;
    options.reconnect_min_seconds =
        std::max(1, static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(min_backoff).count()));
    options.reconnect_max_seconds =
        std::max(options.reconnect_min_seconds,
                 static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(max_backoff).count()));
    options.reconnect_exponential_backoff = true;

    std::chrono::milliseconds current_backoff = min_backoff;
    std::optional<std::chrono::steady_clock::time_point> next_reconnect_at;
    bool mqtt_initialized = false;
    bool needs_reconnect = false;

    const auto schedule_reconnect = [&](std::chrono::steady_clock::time_point now) {
        const auto delay = current_backoff;
        next_reconnect_at = now + delay;
        needs_reconnect = true;
        current_backoff = std::min(current_backoff * 2, max_backoff);
        return delay;
    };

    logger_.Info("mqtt", "connecting to broker");
    if (mqtt_client_->Connect(config_.mqtt_host, config_.mqtt_port, options)) {
        mqtt_initialized = true;
        if (reset_backoff_.exchange(false, std::memory_order_relaxed)) {
            current_backoff = min_backoff;
        }
    } else {
        const auto delay = schedule_reconnect(std::chrono::steady_clock::now());
        logger_.Warn("mqtt", "initial broker connect failed: " + mqtt_client_->LastError() + " (retrying in " +
                                 std::to_string(delay.count()) + "ms)");
    }

    auto last_heartbeat = std::chrono::steady_clock::now();
    auto last_health = last_heartbeat;
    auto last_wifi_check = last_heartbeat;
    std::optional<WifiState> last_wifi_state;

    const auto startup_wifi_state = wifi_monitor_.ReadState(config_.wifi_interface);
    if (startup_wifi_state.has_value()) {
        LogWifiState(*startup_wifi_state);
        last_wifi_state = startup_wifi_state;
    } else {
        logger_.Info("wifi", "monitor unavailable on this platform");
    }

    if (config_.wifi_check_interval <= 0) {
        logger_.Info("wifi", "periodic monitor disabled by config");
    }

    const bool startup_notifications_enabled = config_.audio_enabled;
    bool startup_notification_played = !startup_notifications_enabled;
    bool startup_notification_unknown_logged = false;
    std::optional<std::chrono::steady_clock::time_point> startup_unknown_wifi_begin;
    const auto startup_begin = std::chrono::steady_clock::now();
    const auto refresh_wifi_state = [this, &last_wifi_state]() {
        const auto current_state = wifi_monitor_.ReadState(config_.wifi_interface);
        if (current_state.has_value()) {
            if (WifiStateChanged(last_wifi_state, *current_state)) {
                LogWifiState(*current_state);
            }
            last_wifi_state = current_state;
        } else if (last_wifi_state.has_value()) {
            logger_.Warn("wifi", "state unavailable; connectivity unknown");
            last_wifi_state = std::nullopt;
        }
    };

    while (!should_stop()) {
        if (needs_reconnect) {
            const auto loop_now = std::chrono::steady_clock::now();
            if (!next_reconnect_at.has_value() || loop_now >= *next_reconnect_at) {
                reconnect_attempts_.fetch_add(1, std::memory_order_relaxed);
                bool ok = false;
                if (!mqtt_initialized) {
                    logger_.Info("mqtt", "retrying initial broker connection");
                    ok = mqtt_client_->Connect(config_.mqtt_host, config_.mqtt_port, options);
                    if (ok) {
                        mqtt_initialized = true;
                    }
                } else {
                    ok = mqtt_client_->Reconnect();
                }

                if (reset_backoff_.exchange(false, std::memory_order_relaxed)) {
                    current_backoff = min_backoff;
                }

                if (ok) {
                    needs_reconnect = false;
                    next_reconnect_at = std::nullopt;
                    logger_.Info("mqtt", "reconnect attempt started");
                } else {
                    const auto delay = schedule_reconnect(std::chrono::steady_clock::now());
                    logger_.Warn("mqtt",
                                 mqtt_client_->LastError() + " (retrying in " + std::to_string(delay.count()) + "ms)");
                }
            } else {
                const auto remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(*next_reconnect_at - loop_now);
                std::this_thread::sleep_for(std::min(poll_slice, std::max(std::chrono::milliseconds(1), remaining)));
            }
        } else {
            const int loop_rc = mqtt_client_->Loop(loop_timeout_ms, 1);
            if (reset_backoff_.exchange(false, std::memory_order_relaxed)) {
                current_backoff = min_backoff;
            }
            if (should_stop()) {
                break;
            }
            if (loop_rc != 0) {
                mqtt_connected_.store(false);
                loop_errors_.fetch_add(1, std::memory_order_relaxed);
                const auto delay = schedule_reconnect(std::chrono::steady_clock::now());
                logger_.Warn("mqtt",
                             mqtt_client_->LastError() + " (reconnecting in " + std::to_string(delay.count()) + "ms)");
            }
        }

        if (should_stop()) {
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        bool wifi_state_refreshed = false;

        if (config_.heartbeat_interval > 0) {
            if (now - last_heartbeat >= std::chrono::seconds(config_.heartbeat_interval)) {
                if (!mqtt_connected_.load()) {
                    logger_.Warn("mqtt", "heartbeat skipped (status=degraded, mqtt disconnected)");
                } else if (mqtt_client_->Publish(config_.heartbeat_topic, "alive", 0, false)) {
                    heartbeats_sent_.fetch_add(1, std::memory_order_relaxed);
                    logger_.Info("mqtt", "heartbeat topic='" + config_.heartbeat_topic + "' payload='alive'");
                } else {
                    logger_.Warn("mqtt", mqtt_client_->LastError());
                }
                last_heartbeat = now;
            }
        }

        if (config_.wifi_check_interval > 0) {
            if (now - last_wifi_check >= std::chrono::seconds(config_.wifi_check_interval)) {
                refresh_wifi_state();
                wifi_state_refreshed = true;
                last_wifi_check = now;
            }
        }

        if (!startup_notification_played) {
            if (!wifi_state_refreshed) {
                refresh_wifi_state();
            }
            const bool wifi_state_known = last_wifi_state.has_value();
            const bool wifi_connected = wifi_state_known && WifiStateIsConnected(last_wifi_state);
            const bool mqtt_connected = mqtt_connected_.load();

            if (wifi_connected && mqtt_connected) {
                logger_.Info("audio", "startup checks passed (wifi + mqtt), playing success notification");
                PlayNotification(NotificationSoundType::kSuccess);
                startup_notification_played = true;
            } else if (now - startup_begin >= timing_.startup_notification_timeout) {
                if (!wifi_state_known) {
                    if (!startup_notification_unknown_logged) {
                        logger_.Info("audio", "startup checks deferred: wifi state unknown");
                        startup_notification_unknown_logged = true;
                        startup_unknown_wifi_begin = now;
                    }

                    if (startup_unknown_wifi_begin.has_value()) {
                        if (now - *startup_unknown_wifi_begin >= timing_.startup_unknown_wifi_timeout) {
                            const auto unknown_timeout_s =
                                std::chrono::duration_cast<std::chrono::seconds>(timing_.startup_unknown_wifi_timeout)
                                    .count();
                            logger_.Warn("audio", "startup wifi state remained unknown for " +
                                                      std::to_string(unknown_timeout_s) +
                                                      "s after startup timeout, playing failure notification");
                            PlayNotification(NotificationSoundType::kFailure);
                            startup_notification_played = true;
                        }
                    }
                } else {
                    startup_unknown_wifi_begin = std::nullopt;
                    const auto startup_timeout_s =
                        std::chrono::duration_cast<std::chrono::seconds>(timing_.startup_notification_timeout).count();
                    logger_.Warn("audio", "startup checks incomplete within " + std::to_string(startup_timeout_s) +
                                              "s, playing failure notification");
                    PlayNotification(NotificationSoundType::kFailure);
                    startup_notification_played = true;
                }
            }
        }

        if (now - last_health >= timing_.health_log_interval) {
            const bool clock_sane = oc::util::ClockIsSane(kMinimumSaneEpoch);
            if (clock_was_unsynced_ && clock_sane) {
                logger_.Info("time", "system clock synchronized");
                clock_was_unsynced_ = false;
            }
            LogHealth(clock_sane);
            last_health = now;
        }
    }

    const int sig = last_signal ? last_signal() : 0;
    if (sig != 0) {
        logger_.Info("chime", "shutdown requested by signal " + oc::runtime::SignalHandler::SignalName(sig));
    } else {
        logger_.Info("chime", "shutdown requested");
    }

    if (mqtt_initialized && !needs_reconnect) {
        if (!mqtt_client_->Disconnect()) {
            logger_.Warn("mqtt", mqtt_client_->LastError());
        }
    }

    logger_.Info("chime", "service stopped");
    return 0;
}

void ChimeService::OnConnect(int rc) {
    if (rc != 0) {
        logger_.Error("mqtt",
                      "connect callback failed: code=" + std::to_string(rc) + " '" + MqttConnackString(rc) + "'");
        mqtt_connected_ = false;
        return;
    }

    mqtt_connected_ = true;
    reset_backoff_.store(true, std::memory_order_relaxed);
    logger_.Info("mqtt", "connected");
    for (const auto &topic : config_.mqtt_topics) {
        if (mqtt_client_->Subscribe(topic, config_.mqtt_subscribe_qos)) {
            logger_.Info("mqtt", "subscribed topic='" + topic + "' qos=" + std::to_string(config_.mqtt_subscribe_qos));
        } else {
            logger_.Error("mqtt", mqtt_client_->LastError());
        }
    }
}

void ChimeService::OnDisconnect(int rc) {
    mqtt_connected_ = false;
    if (rc == 0) {
        logger_.Info("mqtt", "disconnected cleanly");
        return;
    }
    logger_.Warn("mqtt", "unexpected disconnect: code=" + std::to_string(rc) + " '" + MqttErrorString(rc) + "'");
}

void ChimeService::OnMessage(const oc::mqtt::Message &message) {
    messages_received_.fetch_add(1, std::memory_order_relaxed);

    std::string payload_for_log = oc::util::SanitizePayloadForLog(message.payload);
    if (payload_for_log.size() > kMaxPayloadLogBytes) {
        payload_for_log = payload_for_log.substr(0, kMaxPayloadLogBytes) + "...";
    }

    logger_.Info("mqtt", "message topic='" + message.topic + "' qos=" + std::to_string(message.qos) +
                             " retain=" + oc::util::BoolToString(message.retain) +
                             " bytes=" + std::to_string(message.payload.size()) + " payload='" + payload_for_log + "'");

    if (config_.audio_enabled && RingTopicMatches(message.topic)) {
        ring_messages_received_.fetch_add(1, std::memory_order_relaxed);
        logger_.Info("chime", "ring received");
        audio_player_.Play(config_.sound_path, config_.volume_ring);
    }

    RecordObservedTopic(message.topic);
}

bool ChimeService::RingTopicMatches(const std::string &message_topic) const {
    return oc::mqtt::TopicMatchesFilter(config_.ring_topic, message_topic);
}

void ChimeService::RecordObservedTopic(const std::string &topic) {
    if (topic.empty()) {
        return;
    }
    if (!observed_topics_loaded_) {
        LoadObservedTopics();
    }

    const auto [_, inserted] = observed_topics_set_.insert(topic);
    if (!inserted) {
        return;
    }
    observed_topics_.push_back(topic);
    logger_.Info("mqtt", "observed topic discovered='" + topic + "'");
    while (observed_topics_.size() > kMaxObservedTopics) {
        observed_topics_set_.erase(observed_topics_.front());
        observed_topics_.erase(observed_topics_.begin());
    }

    std::string error;
    if (!PersistObservedTopics(&error)) {
        logger_.Warn("mqtt", "failed to persist observed topics: " + error);
    }
}

void ChimeService::LoadObservedTopics() {
    observed_topics_loaded_ = true;
    observed_topics_.clear();
    observed_topics_set_.clear();

    std::ifstream file(observed_topics_path_);
    if (!file.is_open()) {
        return;
    }

    std::string line;
    while (std::getline(file, line)) {
        const std::string topic = oc::config::trim(line);
        if (topic.empty()) {
            continue;
        }
        if (observed_topics_set_.insert(topic).second) {
            observed_topics_.push_back(topic);
        }
    }
    while (observed_topics_.size() > kMaxObservedTopics) {
        observed_topics_set_.erase(observed_topics_.front());
        observed_topics_.erase(observed_topics_.begin());
    }
}

bool ChimeService::PersistObservedTopics(std::string *error) const {
    if (error == nullptr) {
        return false;
    }

    std::string content;
    for (const auto &topic : observed_topics_) {
        content += topic;
        content.push_back('\n');
    }
    return oc::util::AtomicWriteFile(observed_topics_path_, content, kObservedTopicsMode, error);
}

bool ChimeService::WifiStateIsConnected(const std::optional<WifiState> &state) const {
    return state.has_value() && state->IsConnected();
}

void ChimeService::PlayNotification(NotificationSoundType type) {
    if (!config_.audio_enabled) {
        return;
    }

    if (type == NotificationSoundType::kSuccess) {
        audio_player_.Play(config_.notification_success_sound_path, config_.volume_notifications);
        return;
    }

    audio_player_.Play(config_.notification_failure_sound_path, config_.volume_notifications);
}

void ChimeService::LogWifiState(const WifiState &state) const {
    if (!state.interface_present) {
        logger_.Warn("wifi", "interface '" + config_.wifi_interface + "' not found");
        return;
    }

    std::string message = "interface=" + config_.wifi_interface + " operstate=" + state.operstate;
    if (state.carrier >= 0) {
        message += " carrier=" + std::to_string(state.carrier);
    }

    if (state.IsConnected()) {
        logger_.Info("wifi", message);
    } else {
        logger_.Warn("wifi", message + " (connectivity degraded)");
    }
}

void ChimeService::LogHealth(bool clock_sane) {
    logger_.Info("health", "clock_sane=" + oc::util::BoolToString(clock_sane) +
                               " mqtt_connected=" + oc::util::BoolToString(mqtt_connected_.load()) +
                               " messages=" + std::to_string(messages_received_.load(std::memory_order_relaxed)) +
                               " rings=" + std::to_string(ring_messages_received_.load(std::memory_order_relaxed)) +
                               " loop_errors=" + std::to_string(loop_errors_.load(std::memory_order_relaxed)) +
                               " reconnects=" + std::to_string(reconnect_attempts_.load(std::memory_order_relaxed)) +
                               " heartbeats=" + std::to_string(heartbeats_sent_.load(std::memory_order_relaxed)) +
                               " audio_playing=" + oc::util::BoolToString(audio_player_.IsPlaying()));
}

} // namespace chime
