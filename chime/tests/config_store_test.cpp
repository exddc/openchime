#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>

#include "chime/webd_config_store.h"
#include "doctest.h"
#include "test_support.h"
#include "web_test_harness.h"

namespace {

std::string ReadFileText(const std::filesystem::path &path) {
    std::ifstream file(path, std::ios::binary);
    REQUIRE(file.is_open());
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

chime::webd::SaveRequest MakeValidRequest() {
    chime::webd::SaveRequest req;
    req.config.wifi_ssid = "lab-net";
    req.wifi_password = "supersecret";
    req.config.mqtt_host = "mqtt.example";
    req.config.mqtt_port = 1883;
    req.config.mqtt_client_id = "chime-lab";
    req.config.mqtt_username = "user";
    req.mqtt_password = "mqtt-secret";
    req.config.mqtt_tls_enabled = false;
    req.config.mqtt_tls_validate_certificate = true;
    req.config.mqtt_topics = {"ring/pressed"};
    req.config.ring_topic = "ring/pressed";
    req.config.notification_success_sound_path = "/usr/local/share/chime/test.wav";
    req.config.notification_failure_sound_path = "/usr/local/share/chime/ring.wav";
    req.config.volume_ring = 60;
    req.config.volume_notifications = 50;
    return req;
}

} // namespace

TEST_SUITE("config_store") {
    TEST_CASE("preserves 64-hex WPA PSKs unquoted and writes 0600 files") {
        const ScopedTempDir tmp;
        NullLogger logger;
        const auto conf = tmp.WriteFile("chime.conf", kWebHarnessConfig);
        const std::string hex_psk = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        const auto wpa = tmp.WriteFile("wpa.conf", "ctrl_interface=/var/run/wpa_supplicant\n\nnetwork={\n"
                                                   "    ssid=\"old-net\"\n"
                                                   "    psk=" +
                                                       hex_psk + "\n}\n");

        chime::webd::ConfigStore store(logger, conf.string(), wpa.string());

        chime::webd::SaveRequest keep_existing = MakeValidRequest();
        keep_existing.wifi_password.reset();
        const auto saved = store.SaveCoreConfig(keep_existing);
        REQUIRE(saved.success);
        CHECK(saved.snapshot.wifi_password_set);

        const std::string wpa_text = ReadFileText(wpa);
        CHECK(wpa_text.find("psk=" + hex_psk + "\n") != std::string::npos);
        CHECK(wpa_text.find("\"" + hex_psk + "\"") == std::string::npos);

        struct stat conf_st = {};
        struct stat wpa_st = {};
        REQUIRE(::stat(conf.c_str(), &conf_st) == 0);
        REQUIRE(::stat(wpa.c_str(), &wpa_st) == 0);
        CHECK((conf_st.st_mode & 0777) == 0600);
        CHECK((wpa_st.st_mode & 0777) == 0600);

        chime::webd::SaveRequest new_passphrase = MakeValidRequest();
        new_passphrase.wifi_password = "plain-passphrase";
        REQUIRE(store.SaveCoreConfig(new_passphrase).success);
        CHECK(ReadFileText(wpa).find("psk=\"plain-passphrase\"\n") != std::string::npos);
    }

    TEST_CASE("missing initial wifi_password fails validation instead of save") {
        const ScopedTempDir tmp;
        NullLogger logger;
        const auto conf = tmp.WriteFile("chime.conf", kWebHarnessConfig);
        const auto wpa = tmp.path() / "wpa.conf";
        chime::webd::ConfigStore store(logger, conf.string(), wpa.string());

        chime::webd::SaveRequest missing = MakeValidRequest();
        missing.wifi_password.reset();
        const auto missing_res = store.SaveCoreConfig(missing);
        CHECK_FALSE(missing_res.success);
        CHECK(missing_res.error == "validation_failed");
        REQUIRE(missing_res.validation_errors.size() == 1);
        CHECK(missing_res.validation_errors[0].field == "wifi_password");
        CHECK_FALSE(std::filesystem::exists(wpa));

        chime::webd::SaveRequest blank = MakeValidRequest();
        blank.wifi_password = "";
        const auto blank_res = store.SaveCoreConfig(blank);
        CHECK_FALSE(blank_res.success);
        CHECK(blank_res.error == "validation_failed");
        REQUIRE(blank_res.validation_errors.size() == 1);
        CHECK(blank_res.validation_errors[0].field == "wifi_password");
    }

    TEST_CASE("parses and updates network blocks with whitespace around equals") {
        const ScopedTempDir tmp;
        NullLogger logger;
        const auto conf = tmp.WriteFile("chime.conf", kWebHarnessConfig);
        const auto wpa = tmp.WriteFile("wpa.conf", "ctrl_interface=/var/run/wpa_supplicant\n\n"
                                                   "network = {\n"
                                                   "    ssid = \"spaced-net\"\n"
                                                   "    psk = \"old-secret\"\n"
                                                   "}\n");

        chime::webd::ConfigStore store(logger, conf.string(), wpa.string());
        const auto loaded = store.LoadCoreConfig();
        REQUIRE(loaded.success);
        CHECK(loaded.snapshot.config.wifi_ssid == "spaced-net");
        CHECK(loaded.snapshot.wifi_password_set);

        chime::webd::SaveRequest update = MakeValidRequest();
        update.config.wifi_ssid = "updated-net";
        update.wifi_password.reset();
        REQUIRE(store.SaveCoreConfig(update).success);

        const std::string text = ReadFileText(wpa);
        CHECK(text.find("ssid=\"updated-net\"") != std::string::npos);
        CHECK(text.find("psk=\"old-secret\"") != std::string::npos);
        const auto first_net = text.find("network");
        REQUIRE(first_net != std::string::npos);
        CHECK(text.find("network", first_net + 1) == std::string::npos);
    }

    TEST_CASE("rolls back wpa_supplicant.conf when chime.conf save fails") {
        const ScopedTempDir tmp;
        NullLogger logger;
        const auto conf_dir = tmp.path() / "conf_dir";
        std::filesystem::create_directories(conf_dir);
        const auto conf = conf_dir / "chime.conf";
        {
            std::ofstream out(conf);
            REQUIRE(out.is_open());
            out << kWebHarnessConfig;
        }
        const std::string original_wpa = "ctrl_interface=/var/run/wpa_supplicant\n\nnetwork={\n"
                                         "    ssid=\"keep-me\"\n"
                                         "    psk=\"keep-secret\"\n"
                                         "}\n";
        const auto existing_wpa = tmp.WriteFile("existing_wpa.conf", original_wpa);
        const auto new_wpa = tmp.path() / "new_wpa.conf";

        REQUIRE(::chmod(conf_dir.c_str(), 0555) == 0);
        struct RestoreMode {
            std::filesystem::path dir;
            ~RestoreMode() { ::chmod(dir.c_str(), 0700); }
        } restore{conf_dir};

        chime::webd::ConfigStore store_existing(logger, conf.string(), existing_wpa.string());
        const auto failed_existing = store_existing.SaveCoreConfig(MakeValidRequest());
        CHECK_FALSE(failed_existing.success);
        CHECK(failed_existing.validation_errors.empty());
        CHECK(ReadFileText(existing_wpa) == original_wpa);

        chime::webd::ConfigStore store_new(logger, conf.string(), new_wpa.string());
        const auto failed_new = store_new.SaveCoreConfig(MakeValidRequest());
        CHECK_FALSE(failed_new.success);
        CHECK(failed_new.validation_errors.empty());
        CHECK_FALSE(std::filesystem::exists(new_wpa));
    }
}
