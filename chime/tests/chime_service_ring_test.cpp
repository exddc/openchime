#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "chime/chime_config.h"
#include "chime/chime_service.h"
#include "chime/generated/config_types.h"
#include "doctest.h"
#include "oc/config/kv_config.h"
#include "oc/mqtt/client.h"
#include "oc/mqtt/topic.h"
#include "test_support.h"

namespace {

class RecordingLogger final : public oc::logging::Logger {
  public:
    struct Entry {
        oc::logging::Level level = oc::logging::Level::kInfo;
        std::string component;
        std::string message;
    };

    void Log(oc::logging::Level level, std::string_view component, std::string_view message) override {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            entries_.push_back(Entry{level, std::string(component), std::string(message)});
        }
        cv_.notify_all();
    }

    bool WaitForMessage(oc::logging::Level level, const std::string &needle, std::chrono::milliseconds timeout) const {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [&]() {
            for (const auto &entry : entries_) {
                if (entry.level == level && entry.message.find(needle) != std::string::npos) {
                    return true;
                }
            }
            return false;
        });
    }

    bool HasMessage(oc::logging::Level level, const std::string &needle) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &entry : entries_) {
            if (entry.level == level && entry.message.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

  private:
    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    std::vector<Entry> entries_;
};

class ThreadSafeAudioPlayer final : public chime::AudioPlayer {
  public:
    struct PlayCall {
        std::string path;
        int volume_percent = 0;
    };

    void Play(const std::string &path, int volume_percent = 100) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        calls_.push_back({path, volume_percent});
    }

    bool IsPlaying() const override { return false; }

    std::vector<PlayCall> Calls() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }

  private:
    mutable std::mutex mutex_;
    std::vector<PlayCall> calls_;
};

class StaticWifiMonitor final : public chime::WifiMonitor {
  public:
    explicit StaticWifiMonitor(std::optional<chime::WifiState> state) : state_(std::move(state)) {}

    std::optional<chime::WifiState> ReadState(const std::string &) const override { return state_; }

  private:
    std::optional<chime::WifiState> state_;
};

class FakeMqttClient final : public chime::MqttClient {
  public:
    FakeMqttClient(oc::mqtt::EventHandler &handler, int fail_connect_count)
        : handler_(handler), fail_connect_count_(fail_connect_count) {}

    bool Connect(const std::string &, int, const oc::mqtt::ConnectOptions &) override {
        bool ok = false;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            connect_attempts_.push_back(std::chrono::steady_clock::now());
            if (fail_connect_count_ < 0 || static_cast<int>(connect_attempts_.size()) <= fail_connect_count_) {
                last_error_ = "connect failed: Network is unreachable";
                ok = false;
            } else {
                pending_connect_callback_ = true;
                last_error_.clear();
                ok = true;
            }
        }
        cv_.notify_all();
        return ok;
    }

    int Loop(int timeout_ms, int) override {
        bool deliver_connect = false;
        bool trigger_error = false;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (pending_connect_callback_) {
                pending_connect_callback_ = false;
                deliver_connect = true;
            } else if (trigger_loop_error_once_) {
                trigger_loop_error_once_ = false;
                last_error_ = "loop error: Connection lost";
                trigger_error = true;
            }
        }
        if (deliver_connect) {
            handler_.OnConnect(0);
            cv_.notify_all();
            return 0;
        }
        if (trigger_error) {
            handler_.OnDisconnect(7);
            cv_.notify_all();
            return 7;
        }
        const int sleep_ms = timeout_ms > 5 ? 5 : (timeout_ms > 0 ? timeout_ms : 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        return 0;
    }

    bool Reconnect() override {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            reconnect_attempts_.push_back(std::chrono::steady_clock::now());
            pending_connect_callback_ = true;
            last_error_.clear();
        }
        cv_.notify_all();
        return true;
    }

    bool Disconnect() override {
        const std::lock_guard<std::mutex> lock(mutex_);
        ++disconnect_calls_;
        return true;
    }

    bool Subscribe(const std::string &topic, int) override {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            subscriptions_.push_back(topic);
        }
        cv_.notify_all();
        return true;
    }

    bool Publish(const std::string &topic, const std::string &payload, int, bool) override {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            publishes_.emplace_back(topic, payload);
        }
        cv_.notify_all();
        return true;
    }

    std::string LastError() const override {
        const std::lock_guard<std::mutex> lock(mutex_);
        return last_error_;
    }

    void TriggerLoopErrorOnce() {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            trigger_loop_error_once_ = true;
        }
        cv_.notify_all();
    }

    bool WaitForConnectAttempts(std::size_t count, std::chrono::milliseconds timeout) const {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [&]() { return connect_attempts_.size() >= count; });
    }

    bool WaitForSubscriptions(std::size_t count, std::chrono::milliseconds timeout) const {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [&]() { return subscriptions_.size() >= count; });
    }

    std::vector<std::chrono::steady_clock::time_point> ConnectAttempts() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return connect_attempts_;
    }

    std::vector<std::chrono::steady_clock::time_point> ReconnectAttempts() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return reconnect_attempts_;
    }

    std::vector<std::string> Subscriptions() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return subscriptions_;
    }

    std::vector<std::pair<std::string, std::string>> Publishes() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return publishes_;
    }

    int DisconnectCalls() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return disconnect_calls_;
    }

  private:
    oc::mqtt::EventHandler &handler_;
    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    int fail_connect_count_ = 0;
    bool pending_connect_callback_ = false;
    bool trigger_loop_error_once_ = false;
    int disconnect_calls_ = 0;
    std::string last_error_;
    std::vector<std::chrono::steady_clock::time_point> connect_attempts_;
    std::vector<std::chrono::steady_clock::time_point> reconnect_attempts_;
    std::vector<std::string> subscriptions_;
    std::vector<std::pair<std::string, std::string>> publishes_;
};

class ScopedCurrentPath {
  public:
    explicit ScopedCurrentPath(const std::filesystem::path &target) : previous_(std::filesystem::current_path()) {
        std::filesystem::current_path(target);
    }

    ~ScopedCurrentPath() {
        std::error_code ec;
        std::filesystem::current_path(previous_, ec);
    }

    ScopedCurrentPath(const ScopedCurrentPath &) = delete;
    ScopedCurrentPath &operator=(const ScopedCurrentPath &) = delete;

  private:
    std::filesystem::path previous_;
};

std::vector<std::string> ReadLines(const std::filesystem::path &path) {
    std::ifstream in(path);
    REQUIRE(in.is_open());
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(line);
    }
    return lines;
}

bool HasTmpSibling(const std::filesystem::path &dir) {
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().filename().string().find(".tmp") != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_SUITE("chime_service_ring") {
    TEST_CASE("matching ring topic invokes the audio seam") {
        const ScopedTempDir tmp;
        chime::ChimeConfig config;
        config.audio_enabled = true;
        config.ring_topic = "ring/+/pressed";
        config.sound_path = "/usr/local/share/chime/ring.wav";
        config.volume_ring = 80;

        NullLogger logger;
        RecordingAudioPlayer audio;
        NullWifiMonitor wifi;
        chime::ChimeService service(config, logger, audio, wifi, (tmp.path() / "observed_topics.txt").string());

        oc::mqtt::Message matching;
        matching.topic = "ring/2OG/pressed";
        matching.payload = "ding";
        service.OnMessage(matching);

        REQUIRE(audio.calls().size() == 1);
        CHECK(audio.calls()[0].path == config.sound_path);
        CHECK(audio.calls()[0].volume_percent == 80);

        oc::mqtt::Message non_matching;
        non_matching.topic = "ring/status";
        service.OnMessage(non_matching);
        CHECK(audio.calls().size() == 1);
    }

    TEST_CASE("default ring topic plays for every Ring button") {
        const ScopedTempDir tmp;
        chime::ChimeConfig config;
        config.audio_enabled = true;

        NullLogger logger;
        RecordingAudioPlayer audio;
        NullWifiMonitor wifi;
        chime::ChimeService service(config, logger, audio, wifi, (tmp.path() / "observed_topics.txt").string());

        for (const char *topic : {"ring/front/pressed/1", "ring/back/pressed/4"}) {
            oc::mqtt::Message press;
            press.topic = topic;
            service.OnMessage(press);
        }
        CHECK(audio.calls().size() == 2);

        oc::mqtt::Message status;
        status.topic = "ring/front/status";
        service.OnMessage(status);
        CHECK(audio.calls().size() == 2);
    }

    TEST_CASE("shipped subscriptions deliver every Ring button press") {
        const auto topics = oc::config::split_csv(chime::FindConfigField("mqtt_topics")->repair_text);
        for (const char *press : {"ring/front/pressed/1", "ring/back/pressed/4"}) {
            CHECK(oc::mqtt::TopicMatchesFilter(chime::ChimeConfig{}.ring_topic, press));
            bool subscribed = false;
            for (const auto &filter : topics) {
                subscribed = subscribed || oc::mqtt::TopicMatchesFilter(filter, press);
            }
            CHECK(subscribed);
        }
    }

    TEST_CASE("disabled audio does not play on a matching topic") {
        const ScopedTempDir tmp;
        chime::ChimeConfig config;
        config.audio_enabled = false;
        config.ring_topic = "ring/pressed";

        NullLogger logger;
        RecordingAudioPlayer audio;
        NullWifiMonitor wifi;
        chime::ChimeService service(config, logger, audio, wifi, (tmp.path() / "observed_topics.txt").string());

        oc::mqtt::Message matching;
        matching.topic = "ring/pressed";
        service.OnMessage(matching);
        CHECK(audio.calls().empty());
    }

    TEST_CASE("offline boot survives, plays failure chime, honors exponential backoff, and resets on connect") {
        const ScopedTempDir tmp;
        chime::ChimeConfig config;
        config.mqtt_host = "192.0.2.1";
        config.mqtt_topics = {"ring/#"};
        config.audio_enabled = true;
        config.heartbeat_interval = 0;
        config.wifi_check_interval = 0;
        config.notification_failure_sound_path = "/usr/local/share/chime/failure.wav";
        config.volume_notifications = 65;

        RecordingLogger logger;
        ThreadSafeAudioPlayer audio;
        StaticWifiMonitor wifi(chime::WifiState{true, "up", 1});

        FakeMqttClient *fake_client = nullptr;
        chime::ChimeServiceTiming timing;
        timing.mqtt_loop_timeout = std::chrono::milliseconds(10);
        timing.poll_slice = std::chrono::milliseconds(10);
        timing.reconnect_min_delay = std::chrono::milliseconds(50);
        timing.reconnect_max_delay = std::chrono::milliseconds(200);
        timing.startup_notification_timeout = std::chrono::milliseconds(120);

        chime::ChimeService service(
            config, logger, audio, wifi, (tmp.path() / "observed_topics.txt").string(),
            [&](oc::mqtt::EventHandler &handler) {
                auto client = std::make_unique<FakeMqttClient>(handler, 4);
                fake_client = client.get();
                return client;
            },
            timing);

        std::stop_source stop_source;
        int exit_code = -1;
        std::jthread worker([&]() { exit_code = service.Run(stop_source.get_token()); });

        REQUIRE(fake_client->WaitForSubscriptions(1, std::chrono::milliseconds(3000)));

        const auto audio_calls = audio.Calls();
        REQUIRE(audio_calls.size() == 1);
        CHECK(audio_calls[0].path == config.notification_failure_sound_path);
        CHECK(audio_calls[0].volume_percent == 65);

        const auto connects = fake_client->ConnectAttempts();
        REQUIRE(connects.size() == 5);
        const auto d0 = std::chrono::duration_cast<std::chrono::milliseconds>(connects[1] - connects[0]).count();
        const auto d1 = std::chrono::duration_cast<std::chrono::milliseconds>(connects[2] - connects[1]).count();
        const auto d2 = std::chrono::duration_cast<std::chrono::milliseconds>(connects[3] - connects[2]).count();
        const auto d3 = std::chrono::duration_cast<std::chrono::milliseconds>(connects[4] - connects[3]).count();
        CHECK(d0 >= 40);
        CHECK(d1 >= 85);
        CHECK(d1 > d0);
        CHECK(d2 >= 175);
        CHECK(d2 > d1);
        CHECK(d3 >= 175);
        CHECK(d3 < 800);
        CHECK(d3 < d2 + 100);

        const auto drop_time = std::chrono::steady_clock::now();
        fake_client->TriggerLoopErrorOnce();
        REQUIRE(fake_client->WaitForSubscriptions(2, std::chrono::milliseconds(1500)));

        const auto reconnects = fake_client->ReconnectAttempts();
        REQUIRE(reconnects.size() == 1);
        CHECK(fake_client->ConnectAttempts().size() == 5);
        const auto reset_delay =
            std::chrono::duration_cast<std::chrono::milliseconds>(reconnects[0] - drop_time).count();
        CHECK(reset_delay >= 35);
        CHECK(reset_delay < 500);
        CHECK(reset_delay < d1);

        stop_source.request_stop();
        worker.join();
        CHECK(exit_code == 0);
        CHECK(fake_client->Subscriptions() == std::vector<std::string>{"ring/#", "ring/#"});
    }

    TEST_CASE("stop request while disconnected exits promptly") {
        const ScopedTempDir tmp;
        chime::ChimeConfig config;
        config.mqtt_host = "192.0.2.1";
        config.audio_enabled = false;
        config.heartbeat_interval = 0;
        config.wifi_check_interval = 0;

        NullLogger logger;
        ThreadSafeAudioPlayer audio;
        NullWifiMonitor wifi;

        FakeMqttClient *fake_client = nullptr;
        chime::ChimeService service(config, logger, audio, wifi, (tmp.path() / "observed_topics.txt").string(),
                                    [&](oc::mqtt::EventHandler &handler) {
                                        auto client = std::make_unique<FakeMqttClient>(handler, -1);
                                        fake_client = client.get();
                                        return client;
                                    });

        std::stop_source stop_source;
        int exit_code = -1;
        std::jthread worker([&]() { exit_code = service.Run(stop_source.get_token()); });

        REQUIRE(fake_client->WaitForConnectAttempts(1, std::chrono::milliseconds(1000)));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));

        const auto stop_started = std::chrono::steady_clock::now();
        stop_source.request_stop();
        worker.join();
        const auto shutdown_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stop_started)
                .count();

        CHECK(exit_code == 0);
        CHECK(shutdown_ms < 800);
        CHECK(fake_client->DisconnectCalls() == 0);
    }

    TEST_CASE("disconnected heartbeat logs degraded locally without publishing") {
        const ScopedTempDir tmp;
        chime::ChimeConfig config;
        config.mqtt_host = "192.0.2.1";
        config.audio_enabled = false;
        config.heartbeat_interval = 1;
        config.wifi_check_interval = 0;

        RecordingLogger logger;
        ThreadSafeAudioPlayer audio;
        NullWifiMonitor wifi;

        FakeMqttClient *fake_client = nullptr;
        chime::ChimeServiceTiming timing;
        timing.poll_slice = std::chrono::milliseconds(20);
        timing.reconnect_min_delay = std::chrono::milliseconds(5000);
        timing.reconnect_max_delay = std::chrono::milliseconds(5000);

        chime::ChimeService service(
            config, logger, audio, wifi, (tmp.path() / "observed_topics.txt").string(),
            [&](oc::mqtt::EventHandler &handler) {
                auto client = std::make_unique<FakeMqttClient>(handler, -1);
                fake_client = client.get();
                return client;
            },
            timing);

        std::stop_source stop_source;
        int exit_code = -1;
        std::jthread worker([&]() { exit_code = service.Run(stop_source.get_token()); });

        REQUIRE(logger.WaitForMessage(oc::logging::Level::kWarn, "status=degraded", std::chrono::milliseconds(3000)));

        stop_source.request_stop();
        worker.join();
        CHECK(exit_code == 0);
        CHECK(fake_client->Publishes().empty());
    }

    TEST_CASE("CONNACK codes 0 to 5 log explicit reasons and only code 0 subscribes") {
        const ScopedTempDir tmp;
        chime::ChimeConfig config;
        config.mqtt_topics = {"ring/#"};
        config.audio_enabled = false;

        RecordingLogger logger;
        ThreadSafeAudioPlayer audio;
        NullWifiMonitor wifi;
        FakeMqttClient *fake_client = nullptr;

        chime::ChimeService service(config, logger, audio, wifi, (tmp.path() / "observed_topics.txt").string(),
                                    [&](oc::mqtt::EventHandler &handler) {
                                        auto client = std::make_unique<FakeMqttClient>(handler, 0);
                                        fake_client = client.get();
                                        return client;
                                    });

        const std::pair<int, const char *> cases[] = {
            {1, "Unacceptable Protocol Version"}, {2, "Identifier Rejected"}, {3, "Server Unavailable"},
            {4, "Bad Username or Password"},      {5, "Not Authorized"},
        };

        for (const auto &[rc, reason] : cases) {
            service.OnConnect(rc);
            CHECK(logger.HasMessage(oc::logging::Level::kError, reason));
        }
        CHECK(fake_client->Subscriptions().empty());

        service.OnConnect(0);
        CHECK(fake_client->Subscriptions() == std::vector<std::string>{"ring/#"});
    }

    TEST_CASE("observed topics persist atomically for nested and bare relative paths with FIFO cap") {
        chime::ChimeConfig config;
        config.audio_enabled = false;

        {
            const ScopedTempDir tmp;
            const auto nested_path = tmp.path() / "nested" / "state" / "observed_topics.txt";
            NullLogger logger;
            RecordingAudioPlayer audio;
            NullWifiMonitor wifi;
            chime::ChimeService service(config, logger, audio, wifi, nested_path.string());

            for (int i = 0; i < 260; ++i) {
                oc::mqtt::Message msg;
                msg.topic = "sensor/" + std::to_string(i);
                service.OnMessage(msg);
            }
            oc::mqtt::Message dup;
            dup.topic = "sensor/259";
            service.OnMessage(dup);

            const auto lines = ReadLines(nested_path);
            REQUIRE(lines.size() == 256);
            CHECK(lines.front() == "sensor/4");
            CHECK(lines.back() == "sensor/259");
            CHECK_FALSE(HasTmpSibling(nested_path.parent_path()));
        }

        {
            const ScopedTempDir tmp;
            const ScopedCurrentPath cwd(tmp.path());
            NullLogger logger;
            RecordingAudioPlayer audio;
            NullWifiMonitor wifi;
            chime::ChimeService service(config, logger, audio, wifi, "observed_topics.txt");

            oc::mqtt::Message msg;
            msg.topic = "ring/front/pressed/1";
            service.OnMessage(msg);

            const auto lines = ReadLines(tmp.path() / "observed_topics.txt");
            REQUIRE(lines.size() == 1);
            CHECK(lines[0] == "ring/front/pressed/1");
            CHECK_FALSE(HasTmpSibling(tmp.path()));
        }
    }
}
