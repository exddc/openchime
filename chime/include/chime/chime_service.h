#ifndef CHIME_CHIME_SERVICE_H
#define CHIME_CHIME_SERVICE_H

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <unordered_set>
#include <vector>

#include "chime/audio_player.h"
#include "chime/chime_config.h"
#include "chime/wifi_monitor.h"
#include "oc/mqtt/client.h"

namespace oc::logging {
class Logger;
}

namespace oc::runtime {
class SignalHandler;
}

namespace chime {

class MqttClient {
  public:
    virtual ~MqttClient() = default;
    virtual bool Connect(const std::string &host, int port, const oc::mqtt::ConnectOptions &options) = 0;
    virtual int Loop(int timeout_ms, int max_packets) = 0;
    virtual bool Reconnect() = 0;
    virtual bool Disconnect() = 0;
    virtual bool Subscribe(const std::string &topic, int qos) = 0;
    virtual bool Publish(const std::string &topic, const std::string &payload, int qos, bool retain) = 0;
    virtual std::string LastError() const = 0;
};

using MqttClientFactory = std::function<std::unique_ptr<MqttClient>(oc::mqtt::EventHandler &)>;

struct ChimeServiceTiming {
    std::chrono::milliseconds mqtt_loop_timeout{100};
    std::chrono::milliseconds poll_slice{50};
    std::chrono::milliseconds reconnect_min_delay{2000};
    std::chrono::milliseconds reconnect_max_delay{10000};
    std::chrono::milliseconds startup_notification_timeout{10000};
    std::chrono::milliseconds startup_unknown_wifi_timeout{30000};
    std::chrono::milliseconds health_log_interval{60000};
};

class ChimeService final : public oc::mqtt::EventHandler {
  public:
    ChimeService(const ChimeConfig &config, oc::logging::Logger &logger, AudioPlayer &audio_player,
                 const WifiMonitor &wifi_monitor,
                 std::string observed_topics_path = "/var/lib/chime/observed_topics.txt",
                 MqttClientFactory mqtt_client_factory = {}, ChimeServiceTiming timing = {});

    int Run(oc::runtime::SignalHandler &signal_handler);
    int Run(std::stop_token stop_token);

    void OnConnect(int rc) override;
    void OnDisconnect(int rc) override;
    void OnMessage(const oc::mqtt::Message &message) override;

  private:
    enum class NotificationSoundType { kSuccess, kFailure };

    int RunLoop(const std::function<bool()> &should_stop, const std::function<int()> &last_signal);
    void LogWifiState(const WifiState &state) const;
    void LogHealth(bool clock_sane);
    bool RingTopicMatches(const std::string &message_topic) const;
    bool WifiStateIsConnected(const std::optional<WifiState> &state) const;
    void PlayNotification(NotificationSoundType type);
    void RecordObservedTopic(const std::string &topic);
    void LoadObservedTopics();
    bool PersistObservedTopics(std::string *error) const;

    const ChimeConfig &config_;
    oc::logging::Logger &logger_;
    AudioPlayer &audio_player_;
    const WifiMonitor &wifi_monitor_;
    std::string observed_topics_path_;
    ChimeServiceTiming timing_;

    std::atomic<bool> mqtt_connected_{false};
    std::atomic<bool> reset_backoff_{false};
    std::atomic<unsigned long long> messages_received_{0};
    std::atomic<unsigned long long> ring_messages_received_{0};
    std::atomic<unsigned long long> loop_errors_{0};
    std::atomic<unsigned long long> reconnect_attempts_{0};
    std::atomic<unsigned long long> heartbeats_sent_{0};

    bool clock_was_unsynced_ = false;
    std::vector<std::string> observed_topics_;
    std::unordered_set<std::string> observed_topics_set_;
    bool observed_topics_loaded_ = false;
    std::unique_ptr<MqttClient> mqtt_client_;
};

} // namespace chime

#endif
