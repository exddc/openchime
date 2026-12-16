#include "chime/audio_player.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <exception>
#include <fstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <cstdio>
#include <unistd.h>

#include "oc/logging/logger.h"
#include "oc/process/runner.h"
#include "oc/util/filesystem.h"

namespace chime {
namespace {

constexpr auto kAmixerTimeout = std::chrono::seconds(3);
constexpr auto kAplayTimeout = std::chrono::seconds(30);
constexpr std::size_t kMaxWavBytes = 16 * 1024 * 1024;

constexpr std::array<const char *, 9> kMixerControlCandidates = {
    "PCM",
    "Speaker",
    "Master",
    "Digital",
    "Playback",
    "DAC",
    "Headphone",
    "PCM Playback Volume",
    "Digital Playback Volume",
};

enum class AmixerAttempt {
    kSucceeded,
    kFailed,
    kTimedOut,
    kCancelled,
};

struct ProbeResult {
    bool success = false;
    bool cancelled = false;
    bool had_timeout = false;
    std::string control_name;
};

struct PlaybackThreadCleanup {
    std::string *temporary_scaled_path = nullptr;
    std::atomic<bool> *playing = nullptr;

    ~PlaybackThreadCleanup() {
        if (temporary_scaled_path != nullptr && !temporary_scaled_path->empty()) {
            std::remove(temporary_scaled_path->c_str());
        }
        if (playing != nullptr) {
            playing->store(false);
        }
    }
};

uint16_t ReadLe16(const std::vector<uint8_t> &data, std::size_t offset) {
    return static_cast<uint16_t>(data[offset]) | (static_cast<uint16_t>(data[offset + 1]) << 8);
}

uint32_t ReadLe32(const std::vector<uint8_t> &data, std::size_t offset) {
    return static_cast<uint32_t>(data[offset]) | (static_cast<uint32_t>(data[offset + 1]) << 8) |
           (static_cast<uint32_t>(data[offset + 2]) << 16) | (static_cast<uint32_t>(data[offset + 3]) << 24);
}

bool ReadFileBytes(const std::string &path, std::vector<uint8_t> *output, std::string *error) {
    if (output == nullptr) {
        if (error != nullptr) {
            *error = "internal error";
        }
        return false;
    }
    output->clear();

    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        if (error != nullptr) {
            *error = "failed to read source wav";
        }
        return false;
    }

    const std::streampos end_pos = file.tellg();
    if (end_pos < 0) {
        if (error != nullptr) {
            *error = "failed to determine source wav size";
        }
        return false;
    }

    const auto file_size = static_cast<std::uintmax_t>(end_pos);
    if (file_size > kMaxWavBytes) {
        if (error != nullptr) {
            *error = "source wav exceeds max size (" + std::to_string(kMaxWavBytes) + " bytes)";
        }
        return false;
    }

    file.seekg(0, std::ios::beg);
    if (!file.good()) {
        if (error != nullptr) {
            *error = "failed to seek source wav";
        }
        return false;
    }

    output->resize(static_cast<std::size_t>(file_size));
    if (file_size > 0) {
        file.read(reinterpret_cast<char *>(output->data()), static_cast<std::streamsize>(file_size));
        if (!file || file.gcount() != static_cast<std::streamsize>(file_size)) {
            output->clear();
            if (error != nullptr) {
                *error = "failed to read source wav";
            }
            return false;
        }
    }
    return true;
}

bool WriteAllToFileDescriptor(int fd, const std::vector<uint8_t> &data) {
    const uint8_t *buffer = data.data();
    std::size_t remaining = data.size();
    while (remaining > 0) {
        const ssize_t written = write(fd, buffer, static_cast<size_t>(remaining));
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (written == 0) {
            return false;
        }
        buffer += static_cast<std::size_t>(written);
        remaining -= static_cast<std::size_t>(written);
    }
    return true;
}

bool ScalePcmWavInMemory(std::vector<uint8_t> *wav_bytes, int effective_volume, std::string *error) {
    if (wav_bytes == nullptr) {
        if (error != nullptr) {
            *error = "internal error";
        }
        return false;
    }
    if (wav_bytes->size() < 44) {
        if (error != nullptr) {
            *error = "wav too small";
        }
        return false;
    }

    const std::string_view riff(reinterpret_cast<const char *>(wav_bytes->data()), 4);
    const std::string_view wave(reinterpret_cast<const char *>(wav_bytes->data() + 8), 4);
    if (riff != "RIFF" || wave != "WAVE") {
        if (error != nullptr) {
            *error = "not a RIFF/WAVE file";
        }
        return false;
    }

    bool have_fmt = false;
    bool have_data = false;
    uint16_t audio_format = 0;
    uint16_t bits_per_sample = 0;
    std::size_t data_offset = 0;
    std::size_t data_size = 0;

    std::size_t cursor = 12;
    while (cursor <= wav_bytes->size() - 8) {
        const std::size_t chunk_header = cursor;
        const uint32_t chunk_size = ReadLe32(*wav_bytes, chunk_header + 4);
        const std::size_t chunk_data = chunk_header + 8;
        if (static_cast<std::size_t>(chunk_size) > wav_bytes->size() - chunk_data) {
            if (error != nullptr) {
                *error = "corrupt wav chunk size";
            }
            return false;
        }
        const std::size_t chunk_end = chunk_data + static_cast<std::size_t>(chunk_size);

        const std::string_view chunk_id(reinterpret_cast<const char *>(wav_bytes->data() + chunk_header), 4);
        if (chunk_id == "fmt ") {
            if (chunk_size < 16) {
                if (error != nullptr) {
                    *error = "invalid fmt chunk";
                }
                return false;
            }
            audio_format = ReadLe16(*wav_bytes, chunk_data + 0);
            bits_per_sample = ReadLe16(*wav_bytes, chunk_data + 14);
            have_fmt = true;
        } else if (chunk_id == "data") {
            data_offset = chunk_data;
            data_size = static_cast<std::size_t>(chunk_size);
            have_data = true;
        }

        const std::size_t padding = (chunk_size % 2 == 1) ? 1 : 0;
        if (padding > wav_bytes->size() - chunk_end) {
            if (error != nullptr) {
                *error = "corrupt wav chunk padding";
            }
            return false;
        }
        cursor = chunk_end + padding;
    }

    if (!have_fmt || !have_data) {
        if (error != nullptr) {
            *error = "missing fmt or data chunk";
        }
        return false;
    }
    if (audio_format != 1) {
        if (error != nullptr) {
            *error = "unsupported wav encoding (only PCM supported)";
        }
        return false;
    }

    if (bits_per_sample == 16) {
        if (data_size % 2 != 0) {
            if (error != nullptr) {
                *error = "invalid 16-bit PCM data size";
            }
            return false;
        }
        uint8_t *const samples = wav_bytes->data() + data_offset;
        for (std::size_t i = 0; i < data_size; i += 2) {
            const int16_t sample =
                static_cast<int16_t>(static_cast<uint16_t>(samples[i]) | (static_cast<uint16_t>(samples[i + 1]) << 8));
            const int32_t product = static_cast<int32_t>(sample) * effective_volume;
            const int32_t scaled = (product + (product >= 0 ? 50 : -50)) / 100;
            const auto clamped =
                static_cast<uint16_t>(static_cast<int16_t>(std::clamp<int32_t>(scaled, -32768, 32767)));
            samples[i] = static_cast<uint8_t>(clamped & 0xFF);
            samples[i + 1] = static_cast<uint8_t>((clamped >> 8) & 0xFF);
        }
        return true;
    }

    if (bits_per_sample == 8) {
        uint8_t *const samples = wav_bytes->data() + data_offset;
        for (std::size_t i = 0; i < data_size; ++i) {
            const int32_t centered = static_cast<int32_t>(samples[i]) - 128;
            const int32_t product = centered * effective_volume;
            const int32_t scaled = (product + (product >= 0 ? 50 : -50)) / 100;
            samples[i] = static_cast<uint8_t>(std::clamp<int32_t>(scaled + 128, 0, 255));
        }
        return true;
    }

    if (error != nullptr) {
        *error = "unsupported bits_per_sample=" + std::to_string(bits_per_sample);
    }
    return false;
}

bool CreateSoftwareScaledWav(const std::string &source_path, int effective_volume, std::string *output_path,
                             std::string *error) {
    if (output_path == nullptr) {
        if (error != nullptr) {
            *error = "internal error";
        }
        return false;
    }

    std::vector<uint8_t> wav_bytes;
    if (!ReadFileBytes(source_path, &wav_bytes, error)) {
        return false;
    }
    if (!ScalePcmWavInMemory(&wav_bytes, effective_volume, error)) {
        return false;
    }

    char temp_path[] = "/tmp/chime-softvol-XXXXXX";
    const int fd = mkstemp(temp_path);
    if (fd < 0) {
        if (error != nullptr) {
            *error = "failed to create temp file";
        }
        return false;
    }
    const bool write_ok = WriteAllToFileDescriptor(fd, wav_bytes);
    const int close_rc = close(fd);
    if (!write_ok || close_rc != 0) {
        std::remove(temp_path);
        if (error != nullptr) {
            *error = "failed to write scaled wav";
        }
        return false;
    }

    *output_path = temp_path;
    return true;
}

AmixerAttempt RunAmixerSet(oc::process::Runner &runner, const std::string &control_name, int effective_volume,
                           std::stop_token stop) {
    if (stop.stop_requested()) {
        return AmixerAttempt::kCancelled;
    }
    oc::process::Request request;
    request.command.executable = "amixer";
    request.command.arguments = {"-q", "sset", control_name, std::to_string(effective_volume) + "%"};
    request.timeout = kAmixerTimeout;
    request.stop = stop;
    const oc::process::Result result = runner.Run(request);
    if (stop.stop_requested() || result.outcome == oc::process::Outcome::Cancelled) {
        return AmixerAttempt::kCancelled;
    }
    if (result.outcome == oc::process::Outcome::TimedOut) {
        return AmixerAttempt::kTimedOut;
    }
    return oc::process::Succeeded(result) ? AmixerAttempt::kSucceeded : AmixerAttempt::kFailed;
}

ProbeResult ProbeMixerControls(oc::process::Runner &runner, int effective_volume, std::string_view skip_control,
                               std::stop_token stop) {
    bool had_timeout = false;
    for (const char *control_name : kMixerControlCandidates) {
        if (!skip_control.empty() && skip_control == control_name) {
            continue;
        }
        const AmixerAttempt attempt = RunAmixerSet(runner, control_name, effective_volume, stop);
        if (attempt == AmixerAttempt::kCancelled) {
            return {false, true, false, {}};
        }
        if (attempt == AmixerAttempt::kSucceeded) {
            return {true, false, false, control_name};
        }
        if (attempt == AmixerAttempt::kTimedOut) {
            had_timeout = true;
        }
    }
    return {false, false, had_timeout, {}};
}

oc::process::Result PlayWithAplay(oc::process::Runner &runner, const std::string &path, std::stop_token stop) {
    oc::process::Request request;
    request.command.executable = "aplay";
    request.command.arguments = {"-q", "--", path};
    request.timeout = kAplayTimeout;
    request.stop = stop;
    return runner.Run(request);
}

std::string MixerCandidatesForLog() {
    std::string out;
    for (std::size_t i = 0; i < kMixerControlCandidates.size(); ++i) {
        if (i > 0) {
            out += ", ";
        }
        out += kMixerControlCandidates[i];
    }
    return out;
}

} // namespace

AplayAudioPlayer::AplayAudioPlayer(oc::logging::Logger &logger, oc::process::Runner &runner, bool execute_commands)
    : logger_(logger), runner_(runner), execute_commands_(execute_commands) {}

AplayAudioPlayer::~AplayAudioPlayer() {
    std::lock_guard<std::mutex> lock(playback_thread_mutex_);
    if (playback_thread_.joinable()) {
        playback_thread_.request_stop();
        playback_thread_.join();
    }
}

AplayAudioPlayer::MixerSetResult AplayAudioPlayer::ApplyMixerVolume(int effective_volume, std::stop_token stop) {
    MixerState cached_state = MixerState::kUnknown;
    std::string cached_control;
    {
        std::lock_guard<std::mutex> lock(mixer_cache_mutex_);
        cached_state = mixer_state_;
        cached_control = cached_mixer_control_;
    }

    if (cached_state == MixerState::kUnavailable) {
        return {};
    }

    if (cached_state == MixerState::kAvailable) {
        const AmixerAttempt attempt = RunAmixerSet(runner_, cached_control, effective_volume, stop);
        if (attempt == AmixerAttempt::kCancelled) {
            return {.cancelled = true};
        }
        if (attempt == AmixerAttempt::kSucceeded) {
            return {.success = true, .control_name = cached_control};
        }
        {
            std::lock_guard<std::mutex> lock(mixer_cache_mutex_);
            mixer_state_ = MixerState::kUnknown;
            cached_mixer_control_.clear();
        }
    }

    const bool reprobing_after_cached_failure = cached_state == MixerState::kAvailable;
    const std::string_view skip_control =
        reprobing_after_cached_failure ? std::string_view(cached_control) : std::string_view{};
    const ProbeResult probe = ProbeMixerControls(runner_, effective_volume, skip_control, stop);
    if (probe.cancelled) {
        return {.cancelled = true};
    }

    bool newly_unavailable = false;
    {
        std::lock_guard<std::mutex> lock(mixer_cache_mutex_);
        if (probe.success) {
            mixer_state_ = MixerState::kAvailable;
            cached_mixer_control_ = probe.control_name;
        } else if (!probe.had_timeout && !reprobing_after_cached_failure) {
            mixer_state_ = MixerState::kUnavailable;
            cached_mixer_control_.clear();
            newly_unavailable = true;
        }
    }

    if (probe.success) {
        return {.success = true, .control_name = probe.control_name};
    }
    return {.newly_unavailable = newly_unavailable};
}

void AplayAudioPlayer::Play(const std::string &path, int volume_percent) {
    bool expected = false;
    if (!playing_.compare_exchange_strong(expected, true)) {
        logger_.Warn("audio", "already playing, skipping new request");
        return;
    }

    if (!execute_commands_) {
        logger_.Info("audio", "(local) would play '" + path + "' volume=" + std::to_string(volume_percent) + "%");
        playing_ = false;
        return;
    }

    if (!oc::util::FileExists(path)) {
        logger_.Error("audio", "sound file not found: " + path);
        playing_ = false;
        return;
    }

    const int effective_volume = std::clamp(volume_percent, 0, 100);

    std::lock_guard<std::mutex> lock(playback_thread_mutex_);
    if (playback_thread_.joinable()) {
        playback_thread_.join();
    }
    try {
        playback_thread_ = std::jthread([this, path, effective_volume](std::stop_token stop) {
            std::string temporary_scaled_path;
            const PlaybackThreadCleanup cleanup{&temporary_scaled_path, &playing_};

            try {
                const auto started = std::chrono::steady_clock::now();
                logger_.Info("audio", "playing '" + path + "' at " + std::to_string(effective_volume) + "%");

                const MixerSetResult mixer_result = ApplyMixerVolume(effective_volume, stop);
                if (mixer_result.cancelled || stop.stop_requested()) {
                    logger_.Info("audio", "playback cancelled");
                    return;
                }

                std::string playback_path = path;
                if (!mixer_result.success) {
                    if (mixer_result.newly_unavailable) {
                        logger_.Warn("audio", "failed to set volume via amixer using known controls; using software "
                                              "volume fallback for subsequent rings (tried: " +
                                                  MixerCandidatesForLog() + ")");
                    }

                    if (effective_volume < 100) {
                        std::string scale_error;
                        if (CreateSoftwareScaledWav(path, effective_volume, &temporary_scaled_path, &scale_error)) {
                            playback_path = temporary_scaled_path;
                            logger_.Info("audio", "using software-scaled wav fallback at " +
                                                      std::to_string(effective_volume) + "%");
                        } else {
                            logger_.Warn("audio", "software volume fallback unavailable: " + scale_error);
                        }
                    }
                } else {
                    logger_.Info("audio", "applied mixer control '" + mixer_result.control_name + "' to " +
                                              std::to_string(effective_volume) + "%");
                }

                const oc::process::Result play_result = PlayWithAplay(runner_, playback_path, stop);
                const auto elapsed_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
                        .count();
                if (stop.stop_requested() || play_result.outcome == oc::process::Outcome::Cancelled) {
                    logger_.Info("audio", "playback cancelled");
                } else if (!oc::process::Succeeded(play_result)) {
                    logger_.Error("audio", "aplay failed: " + oc::process::Describe(play_result));
                } else {
                    logger_.Info("audio", "playback complete in " + std::to_string(elapsed_ms) + "ms");
                }
            } catch (const std::exception &error) {
                logger_.Error("audio", "playback thread exception: " + std::string(error.what()));
            } catch (...) {
                logger_.Error("audio", "playback thread exception: unknown");
            }
        });
    } catch (const std::exception &error) {
        playing_.store(false);
        logger_.Error("audio", "failed to start playback thread: " + std::string(error.what()));
    }
}

bool AplayAudioPlayer::IsPlaying() const {
    return playing_.load();
}

} // namespace chime
