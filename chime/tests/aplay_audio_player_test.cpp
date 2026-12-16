#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "chime/audio_player.h"
#include "doctest.h"
#include "fake_process_runner.h"
#include "oc/logging/logger.h"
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
        const std::lock_guard<std::mutex> lock(mutex_);
        entries_.push_back(Entry{level, std::string(component), std::string(message)});
    }

    std::vector<Entry> Entries() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return entries_;
    }

  private:
    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
};

bool WaitIdle(const chime::AplayAudioPlayer &player) {
    for (int i = 0; i < 100; ++i) {
        if (!player.IsPlaying()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return !player.IsPlaying();
}

bool HasMessage(const std::vector<RecordingLogger::Entry> &entries, oc::logging::Level level,
                const std::string &needle) {
    for (const auto &entry : entries) {
        if (entry.level == level && entry.message.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

int CountMessages(const std::vector<RecordingLogger::Entry> &entries, oc::logging::Level level,
                  const std::string &needle) {
    int count = 0;
    for (const auto &entry : entries) {
        if (entry.level == level && entry.message.find(needle) != std::string::npos) {
            ++count;
        }
    }
    return count;
}

void AppendLe16(std::string *out, uint16_t value) {
    out->push_back(static_cast<char>(value & 0xFF));
    out->push_back(static_cast<char>((value >> 8) & 0xFF));
}

void AppendLe32(std::string *out, uint32_t value) {
    out->push_back(static_cast<char>(value & 0xFF));
    out->push_back(static_cast<char>((value >> 8) & 0xFF));
    out->push_back(static_cast<char>((value >> 16) & 0xFF));
    out->push_back(static_cast<char>((value >> 24) & 0xFF));
}

std::string MakePcmWav(uint16_t bits_per_sample, const std::vector<uint8_t> &pcm_data) {
    const uint16_t channels = 1;
    const uint32_t sample_rate = 8000;
    const uint16_t block_align = static_cast<uint16_t>(channels * (bits_per_sample / 8));
    const uint32_t byte_rate = sample_rate * block_align;
    const uint32_t data_size = static_cast<uint32_t>(pcm_data.size());
    const uint32_t padding = data_size % 2;
    const uint32_t riff_size = 36 + data_size + padding;

    std::string wav;
    wav.reserve(44 + pcm_data.size() + padding);
    wav.append("RIFF", 4);
    AppendLe32(&wav, riff_size);
    wav.append("WAVE", 4);
    wav.append("fmt ", 4);
    AppendLe32(&wav, 16);
    AppendLe16(&wav, 1);
    AppendLe16(&wav, channels);
    AppendLe32(&wav, sample_rate);
    AppendLe32(&wav, byte_rate);
    AppendLe16(&wav, block_align);
    AppendLe16(&wav, bits_per_sample);
    wav.append("data", 4);
    AppendLe32(&wav, data_size);
    wav.append(reinterpret_cast<const char *>(pcm_data.data()), pcm_data.size());
    if (padding == 1) {
        wav.push_back('\0');
    }
    return wav;
}

int16_t ReadSampleLe16(const std::string &wav, std::size_t sample_index) {
    const std::size_t offset = 44 + sample_index * 2;
    return static_cast<int16_t>(static_cast<uint16_t>(static_cast<unsigned char>(wav[offset])) |
                                (static_cast<uint16_t>(static_cast<unsigned char>(wav[offset + 1])) << 8));
}

} // namespace

TEST_SUITE("aplay_audio_player") {
    TEST_CASE("playback requests are serialized and cancellation reaches aplay") {
        const ScopedTempDir tmp;
        const auto wav = tmp.WriteFile("ring ; literal.wav", "RIFF");
        RecordingLogger logger;
        oc::process::FakeRunner processes;
        std::atomic<bool> entered{false};
        processes.SetHandler([&](const oc::process::Request &request) {
            if (request.command.executable == "aplay") {
                entered.store(true);
                while (!request.stop.stop_requested()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            return oc::process::Exited(0);
        });
        {
            chime::AplayAudioPlayer player(logger, processes, true);
            player.Play(wav.string(), 150);
            for (int i = 0; i < 100 && !entered.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            REQUIRE(entered.load());
            player.Play(wav.string(), 20);
            CHECK(processes.Calls().size() == 2);
        }
        const auto calls = processes.Calls();
        REQUIRE(calls.size() == 2);
        CHECK(calls[0].command.arguments.back() == "100%");
        CHECK(calls[0].timeout == std::chrono::seconds(3));
        CHECK(calls[1].command.arguments.back() == wav.string());
        CHECK(calls[1].timeout == std::chrono::seconds(30));
        CHECK(HasMessage(logger.Entries(), oc::logging::Level::kWarn, "already playing"));
        CHECK(HasMessage(logger.Entries(), oc::logging::Level::kInfo, "playback cancelled"));
    }

    TEST_CASE("mixer-less hardware caches failure, skips amixer on later rings, and cleans temp wav") {
        const ScopedTempDir tmp;
        const auto path = tmp.WriteFile("ring.wav", MakePcmWav(16, {0xe8, 0x03}));
        RecordingLogger logger;
        oc::process::FakeRunner processes;
        std::vector<std::string> played_paths;
        std::string last_scaled;
        processes.SetHandler([&](const oc::process::Request &request) {
            if (request.command.executable == "amixer") {
                return oc::process::Exited(1);
            }
            const std::string &played = request.command.arguments.back();
            played_paths.push_back(played);
            std::ifstream file(played, std::ios::binary);
            last_scaled.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            return oc::process::Exited(0);
        });
        chime::AplayAudioPlayer player(logger, processes, true);

        player.Play(path.string(), 50);
        REQUIRE(WaitIdle(player));
        REQUIRE(last_scaled.size() == 46);
        CHECK(ReadSampleLe16(last_scaled, 0) == 500);
        REQUIRE(played_paths.size() == 1);
        CHECK(played_paths[0] != path.string());
        CHECK_FALSE(std::filesystem::exists(played_paths[0]));
        CHECK(processes.Calls().size() == 10);

        player.Play(path.string(), 50);
        REQUIRE(WaitIdle(player));
        CHECK(processes.Calls().size() == 11);
        CHECK(processes.Calls().back().command.executable == "aplay");
        REQUIRE(played_paths.size() == 2);
        CHECK(played_paths[1] != path.string());
        CHECK_FALSE(std::filesystem::exists(played_paths[1]));

        player.Play(path.string(), 100);
        REQUIRE(WaitIdle(player));
        CHECK(processes.Calls().size() == 12);
        CHECK(processes.Calls().back().command.executable == "aplay");
        REQUIRE(played_paths.size() == 3);
        CHECK(played_paths[2] == path.string());
        CHECK(CountMessages(logger.Entries(), oc::logging::Level::kWarn, "failed to set volume via amixer") == 1);
    }

    TEST_CASE("working non-first mixer control is cached and re-probed if it later fails") {
        const ScopedTempDir tmp;
        const auto wav = tmp.WriteFile("ring.wav", "RIFF");
        RecordingLogger logger;
        oc::process::FakeRunner processes;
        std::string working_control = "Master";
        processes.SetHandler([&](const oc::process::Request &request) {
            if (request.command.executable == "amixer") {
                if (request.command.arguments.size() >= 3 && request.command.arguments[2] == working_control) {
                    return oc::process::Exited(0);
                }
                return oc::process::Exited(1);
            }
            return oc::process::Exited(0);
        });
        chime::AplayAudioPlayer player(logger, processes, true);

        player.Play(wav.string(), 80);
        REQUIRE(WaitIdle(player));
        auto calls = processes.Calls();
        REQUIRE(calls.size() == 4);
        CHECK(calls[0].command.arguments[2] == "PCM");
        CHECK(calls[1].command.arguments[2] == "Speaker");
        CHECK(calls[2].command.arguments[2] == "Master");
        CHECK(calls[3].command.executable == "aplay");

        player.Play(wav.string(), 60);
        REQUIRE(WaitIdle(player));
        calls = processes.Calls();
        REQUIRE(calls.size() == 6);
        CHECK(calls[4].command.executable == "amixer");
        CHECK(calls[4].command.arguments[2] == "Master");
        CHECK(calls[4].command.arguments[3] == "60%");
        CHECK(calls[5].command.executable == "aplay");

        working_control = "DAC";
        player.Play(wav.string(), 40);
        REQUIRE(WaitIdle(player));
        calls = processes.Calls();
        REQUIRE(calls.size() == 13);
        CHECK(calls[6].command.arguments[2] == "Master");
        CHECK(calls[7].command.arguments[2] == "PCM");
        CHECK(calls[8].command.arguments[2] == "Speaker");
        CHECK(calls[9].command.arguments[2] == "Digital");
        CHECK(calls[10].command.arguments[2] == "Playback");
        CHECK(calls[11].command.arguments[2] == "DAC");
        CHECK(calls[12].command.executable == "aplay");

        player.Play(wav.string(), 30);
        REQUIRE(WaitIdle(player));
        calls = processes.Calls();
        REQUIRE(calls.size() == 15);
        CHECK(calls[13].command.executable == "amixer");
        CHECK(calls[13].command.arguments[2] == "DAC");
        CHECK(calls[13].command.arguments[3] == "30%");
        CHECK(calls[14].command.executable == "aplay");
    }

    TEST_CASE("amixer and aplay are invoked with argv arrays and option separator") {
        const ScopedTempDir tmp;
        const auto wav = tmp.WriteFile("-ring.wav", "RIFF");
        RecordingLogger logger;
        oc::process::FakeRunner processes;
        chime::AplayAudioPlayer player(logger, processes, true);

        player.Play(wav.string(), 80);
        REQUIRE(WaitIdle(player));

        const auto calls = processes.Calls();
        REQUIRE(calls.size() >= 2);
        CHECK(calls[0].command.executable == "amixer");
        REQUIRE(calls[0].command.arguments.size() == 4);
        CHECK(calls[0].command.arguments[0] == "-q");
        CHECK(calls[0].command.arguments[1] == "sset");
        CHECK(calls[0].command.arguments[2] == "PCM");
        CHECK(calls[0].command.arguments[3] == "80%");

        CHECK(calls.back().command.executable == "aplay");
        REQUIRE(calls.back().command.arguments.size() == 3);
        CHECK(calls.back().command.arguments[0] == "-q");
        CHECK(calls.back().command.arguments[1] == "--");
        CHECK(calls.back().command.arguments[2] == wav.string());
        CHECK(HasMessage(logger.Entries(), oc::logging::Level::kInfo, "playback complete"));
    }

    TEST_CASE("software scaling rounds 16-bit and 8-bit PCM samples accurately") {
        const ScopedTempDir tmp;
        std::vector<uint8_t> pcm16;
        for (const int16_t s : std::vector<int16_t>{0, 1, -1, 3, -3, 50, -50, 32767, -32768}) {
            const auto u = static_cast<uint16_t>(s);
            pcm16.push_back(static_cast<uint8_t>(u & 0xFF));
            pcm16.push_back(static_cast<uint8_t>((u >> 8) & 0xFF));
        }
        const auto path16 = tmp.WriteFile("pcm16.wav", MakePcmWav(16, pcm16));
        const auto path8 = tmp.WriteFile("pcm8.wav", MakePcmWav(8, {0, 127, 128, 129, 255}));

        RecordingLogger logger;
        oc::process::FakeRunner processes;
        std::string captured;
        processes.SetHandler([&](const oc::process::Request &request) {
            if (request.command.executable == "amixer") {
                return oc::process::Exited(1);
            }
            std::ifstream file(request.command.arguments.back(), std::ios::binary);
            captured.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            return oc::process::Exited(0);
        });
        chime::AplayAudioPlayer player(logger, processes, true);

        player.Play(path16.string(), 50);
        REQUIRE(WaitIdle(player));
        REQUIRE(captured.size() == 44 + 18);
        CHECK(ReadSampleLe16(captured, 0) == 0);
        CHECK(ReadSampleLe16(captured, 1) == 1);
        CHECK(ReadSampleLe16(captured, 2) == -1);
        CHECK(ReadSampleLe16(captured, 3) == 2);
        CHECK(ReadSampleLe16(captured, 4) == -2);
        CHECK(ReadSampleLe16(captured, 5) == 25);
        CHECK(ReadSampleLe16(captured, 6) == -25);
        CHECK(ReadSampleLe16(captured, 7) == 16384);
        CHECK(ReadSampleLe16(captured, 8) == -16384);

        player.Play(path16.string(), 29);
        REQUIRE(WaitIdle(player));
        REQUIRE(captured.size() == 44 + 18);
        CHECK(ReadSampleLe16(captured, 5) == 15);
        CHECK(ReadSampleLe16(captured, 6) == -15);

        player.Play(path8.string(), 50);
        REQUIRE(WaitIdle(player));
        REQUIRE(captured.size() == 50);
        CHECK(static_cast<unsigned char>(captured[44]) == 64);
        CHECK(static_cast<unsigned char>(captured[45]) == 127);
        CHECK(static_cast<unsigned char>(captured[46]) == 128);
        CHECK(static_cast<unsigned char>(captured[47]) == 129);
        CHECK(static_cast<unsigned char>(captured[48]) == 192);

        player.Play(path8.string(), 0);
        REQUIRE(WaitIdle(player));
        REQUIRE(captured.size() == 50);
        CHECK(static_cast<unsigned char>(captured[44]) == 128);
        CHECK(static_cast<unsigned char>(captured[48]) == 128);
    }

    TEST_CASE("amixer timeout does not permanently disable hardware mixer probing") {
        const ScopedTempDir tmp;
        const auto path = tmp.WriteFile("ring.wav", MakePcmWav(16, {0xe8, 0x03}));
        RecordingLogger logger;
        oc::process::FakeRunner processes;
        bool timed_out_phase = true;
        processes.SetHandler([&](const oc::process::Request &request) {
            if (request.command.executable == "amixer") {
                if (timed_out_phase) {
                    return oc::process::TimedOut();
                }
                return oc::process::Exited(0);
            }
            return oc::process::Exited(0);
        });
        chime::AplayAudioPlayer player(logger, processes, true);

        player.Play(path.string(), 50);
        REQUIRE(WaitIdle(player));
        CHECK(processes.Calls().size() == 10);

        timed_out_phase = false;
        player.Play(path.string(), 50);
        REQUIRE(WaitIdle(player));
        REQUIRE(processes.Calls().size() == 12);
        CHECK(processes.Calls()[10].command.executable == "amixer");
        CHECK(processes.Calls()[11].command.executable == "aplay");
        CHECK(processes.Calls()[11].command.arguments.back() == path.string());
    }

    TEST_CASE("cached mixer control that times out once is retried on the next ring") {
        const ScopedTempDir tmp;
        const auto path = tmp.WriteFile("ring.wav", MakePcmWav(16, {0xe8, 0x03}));
        RecordingLogger logger;
        oc::process::FakeRunner processes;
        bool master_times_out = false;
        processes.SetHandler([&](const oc::process::Request &request) {
            if (request.command.executable == "amixer") {
                if (request.command.arguments.size() >= 3 && request.command.arguments[2] == "Master") {
                    return master_times_out ? oc::process::TimedOut() : oc::process::Exited(0);
                }
                return oc::process::Exited(1);
            }
            return oc::process::Exited(0);
        });
        chime::AplayAudioPlayer player(logger, processes, true);

        player.Play(path.string(), 80);
        REQUIRE(WaitIdle(player));
        REQUIRE(processes.Calls().size() == 4);

        master_times_out = true;
        player.Play(path.string(), 60);
        REQUIRE(WaitIdle(player));
        REQUIRE(processes.Calls().size() == 14);
        CHECK(processes.Calls().back().command.executable == "aplay");

        master_times_out = false;
        player.Play(path.string(), 40);
        REQUIRE(WaitIdle(player));
        const auto calls = processes.Calls();
        REQUIRE(calls.size() == 18);
        CHECK(calls[16].command.executable == "amixer");
        CHECK(calls[16].command.arguments[2] == "Master");
        CHECK(calls[16].command.arguments[3] == "40%");
        CHECK(calls[17].command.executable == "aplay");
        CHECK(calls[17].command.arguments.back() == path.string());
        CHECK(CountMessages(logger.Entries(), oc::logging::Level::kWarn, "failed to set volume via amixer") == 0);
    }

    TEST_CASE("fallback warning is not repeated while amixer keeps timing out") {
        const ScopedTempDir tmp;
        const auto path = tmp.WriteFile("ring.wav", MakePcmWav(16, {0xe8, 0x03}));
        RecordingLogger logger;
        oc::process::FakeRunner processes;
        processes.SetHandler([](const oc::process::Request &request) {
            if (request.command.executable == "amixer") {
                return oc::process::TimedOut();
            }
            return oc::process::Exited(0);
        });
        chime::AplayAudioPlayer player(logger, processes, true);

        player.Play(path.string(), 50);
        REQUIRE(WaitIdle(player));
        player.Play(path.string(), 50);
        REQUIRE(WaitIdle(player));
        CHECK(CountMessages(logger.Entries(), oc::logging::Level::kWarn, "failed to set volume via amixer") == 0);
    }

    TEST_CASE("oversized and corrupt wav files fall back safely without crashing") {
        const ScopedTempDir tmp;
        std::string corrupt_wav = MakePcmWav(16, {0xe8, 0x03, 0x18, 0xfc});
        const std::string_view data_size_bytes("\xff\xff\x00\x00", 4);
        corrupt_wav.replace(40, 4, data_size_bytes);
        const auto corrupt = tmp.WriteFile("corrupt.wav", corrupt_wav);
        const auto oversized = tmp.WriteFile("huge.wav", "RIFF");
        std::filesystem::resize_file(oversized, 16 * 1024 * 1024 + 1);

        RecordingLogger logger;
        oc::process::FakeRunner processes;
        processes.SetHandler([](const oc::process::Request &request) {
            if (request.command.executable == "amixer") {
                return oc::process::Exited(1);
            }
            return oc::process::Exited(0);
        });
        chime::AplayAudioPlayer player(logger, processes, true);

        player.Play(corrupt.string(), 50);
        REQUIRE(WaitIdle(player));
        CHECK_FALSE(player.IsPlaying());
        CHECK(processes.Calls().back().command.arguments.back() == corrupt.string());
        CHECK(HasMessage(logger.Entries(), oc::logging::Level::kWarn,
                         "software volume fallback unavailable: corrupt wav chunk size"));

        player.Play(oversized.string(), 50);
        REQUIRE(WaitIdle(player));
        CHECK_FALSE(player.IsPlaying());
        CHECK(processes.Calls().back().command.arguments.back() == oversized.string());
        CHECK(HasMessage(logger.Entries(), oc::logging::Level::kWarn, "exceeds max size"));
    }

    TEST_CASE("aplay failure is logged and clears the playing flag") {
        const ScopedTempDir tmp;
        const auto wav = tmp.WriteFile("ring.wav", "RIFF");
        RecordingLogger logger;
        oc::process::FakeRunner processes;
        processes.SetHandler([](const oc::process::Request &request) {
            if (request.command.executable == "aplay") {
                return oc::process::Exited(1);
            }
            return oc::process::Exited(0);
        });
        chime::AplayAudioPlayer player(logger, processes, true);

        player.Play(wav.string(), 40);
        REQUIRE(WaitIdle(player));
        CHECK_FALSE(player.IsPlaying());
        CHECK(HasMessage(logger.Entries(), oc::logging::Level::kError, "aplay failed: exit code 1"));
    }

    TEST_CASE("aplay timeout is logged and clears the playing flag") {
        const ScopedTempDir tmp;
        const auto wav = tmp.WriteFile("ring.wav", "RIFF");
        RecordingLogger logger;
        oc::process::FakeRunner processes;
        processes.SetHandler([](const oc::process::Request &request) {
            if (request.command.executable == "aplay") {
                return oc::process::TimedOut();
            }
            return oc::process::Exited(0);
        });
        chime::AplayAudioPlayer player(logger, processes, true);

        player.Play(wav.string(), 100);
        REQUIRE(WaitIdle(player));
        CHECK_FALSE(player.IsPlaying());
        CHECK(HasMessage(logger.Entries(), oc::logging::Level::kError, "aplay failed: timed out"));
    }

    TEST_CASE("destroying the player cancels in-flight playback") {
        const ScopedTempDir tmp;
        const auto wav = tmp.WriteFile("ring.wav", "RIFF");
        RecordingLogger logger;
        oc::process::FakeRunner processes;
        std::atomic<bool> entered{false};
        std::atomic<bool> saw_stop{false};
        processes.SetHandler([&](const oc::process::Request &request) {
            entered.store(true);
            while (!request.stop.stop_requested()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            saw_stop.store(true);
            oc::process::Result result;
            result.outcome = oc::process::Outcome::Cancelled;
            result.error = "cancelled";
            return result;
        });

        {
            chime::AplayAudioPlayer player(logger, processes, true);
            player.Play(wav.string(), 80);
            for (int i = 0; i < 50 && !entered.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            REQUIRE(entered.load());
        }
        CHECK(saw_stop.load());
    }
}
