/*
 * Copyright (c) 2026 EKA2L1 Team.
 *
 * This file is part of EKA2L1 project
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include <libretro_frontend/audio_libretro.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace eka2l1::libretro {
    audio_output_stream_libretro::audio_output_stream_libretro(audio_driver_libretro *driver, const std::uint32_t sample_rate,
        const std::uint8_t channels, drivers::data_callback callback)
        : drivers::audio_output_stream(driver, sample_rate, channels)
        , callback_(std::move(callback)) {
        driver->attach(this);
    }

    audio_output_stream_libretro::~audio_output_stream_libretro() {
        static_cast<audio_driver_libretro *>(driver_)->detach(this);
    }

    bool audio_output_stream_libretro::start() {
        std::lock_guard<std::recursive_mutex> guard(static_cast<audio_driver_libretro *>(driver_)->streams_lock_);

        if (pausing_) {
            pausing_ = false;
            return true;
        }

        if (!playing_) {
            playing_ = true;
            ended_ = false;
            idled_frames_ = 0;
            frames_pulled_ = 0;
            pending_.clear();
            phase_ = 0.0;
        }

        return true;
    }

    bool audio_output_stream_libretro::stop() {
        // Taking the mixer lock guarantees the data callback is not running once we return.
        std::lock_guard<std::recursive_mutex> guard(static_cast<audio_driver_libretro *>(driver_)->streams_lock_);

        playing_ = false;
        pausing_ = false;
        pending_.clear();
        phase_ = 0.0;

        return true;
    }

    void audio_output_stream_libretro::pause() {
        std::lock_guard<std::recursive_mutex> guard(static_cast<audio_driver_libretro *>(driver_)->streams_lock_);
        pausing_ = true;
    }

    bool audio_output_stream_libretro::is_playing() {
        return playing_;
    }

    bool audio_output_stream_libretro::is_pausing() {
        return pausing_;
    }

    bool audio_output_stream_libretro::set_volume(const float volume) {
        volume_ = volume;
        return true;
    }

    float audio_output_stream_libretro::get_volume() const {
        return volume_;
    }

    bool audio_output_stream_libretro::current_frame_position(std::uint64_t *pos) {
        std::lock_guard<std::recursive_mutex> guard(static_cast<audio_driver_libretro *>(driver_)->streams_lock_);

        // Frames handed to the mixer, minus the ones still waiting to be played out.
        const std::uint64_t pending_frames = pending_.size() / 2;
        const std::uint64_t played = (frames_pulled_ > pending_frames) ? (frames_pulled_ - pending_frames) : 0;

        *pos = played;
        return true;
    }

    bool audio_output_stream_libretro::mix_into(std::int32_t *dest, const std::size_t out_frames, const std::uint32_t out_rate, const float master) {
        if (!playing_) {
            return false;
        }

        if (pausing_ || driver_->suspending()) {
            idled_frames_ += out_frames;
            return false;
        }

        const double ratio = static_cast<double>(sample_rate) / static_cast<double>(out_rate);

        // Input frames needed to interpolate every output frame (current and next sample).
        const std::size_t needed = static_cast<std::size_t>(std::floor(phase_ + ratio * static_cast<double>(out_frames))) + 2;
        const std::size_t have = pending_.size() / 2;

        bool ran_dry = false;

        if (!ended_ && (have < needed)) {
            const std::size_t to_pull = needed - have;
            pull_buffer_.resize(to_pull * channels);

            const std::size_t got = callback_(pull_buffer_.data(), to_pull);
            frames_pulled_ += got;

            for (std::size_t i = 0; i < got; i++) {
                if (channels == 1) {
                    pending_.push_back(pull_buffer_[i]);
                    pending_.push_back(pull_buffer_[i]);
                } else {
                    pending_.push_back(pull_buffer_[i * channels]);
                    pending_.push_back(pull_buffer_[i * channels + 1]);
                }
            }

            if (got < to_pull) {
                // A short read ends the stream, the same way cubeb treats it.
                ended_ = true;
            }
        }

        const float gain = volume_ * master;
        const std::size_t available = pending_.size() / 2;

        std::size_t produced = 0;
        for (; produced < out_frames; produced++) {
            const std::size_t index = static_cast<std::size_t>(phase_);
            if (index + 1 >= available) {
                break;
            }

            const float frac = static_cast<float>(phase_ - static_cast<double>(index));

            for (int c = 0; c < 2; c++) {
                const float a = pending_[index * 2 + c];
                const float b = pending_[(index + 1) * 2 + c];
                dest[produced * 2 + c] += static_cast<std::int32_t>((a + (b - a) * frac) * gain);
            }

            phase_ += ratio;
        }

        const std::size_t consumed = std::min<std::size_t>(static_cast<std::size_t>(phase_), available);
        pending_.erase(pending_.begin(), pending_.begin() + consumed * 2);
        phase_ -= static_cast<double>(consumed);

        if (ended_ && (produced < out_frames)) {
            // Everything the guest gave us has been played.
            ran_dry = true;
            playing_ = false;
            pending_.clear();
            phase_ = 0.0;
        }

        return ran_dry;
    }

    audio_driver_libretro::audio_driver_libretro(const std::uint32_t initial_master_volume, const drivers::player_type preferred_midi_backend)
        : drivers::audio_driver(initial_master_volume, preferred_midi_backend) {
    }

    audio_driver_libretro::~audio_driver_libretro() {
    }

    void audio_driver_libretro::attach(audio_output_stream_libretro *stream) {
        std::lock_guard<std::recursive_mutex> guard(streams_lock_);
        streams_.push_back(stream);
    }

    void audio_driver_libretro::detach(audio_output_stream_libretro *stream) {
        std::lock_guard<std::recursive_mutex> guard(streams_lock_);
        streams_.erase(std::remove(streams_.begin(), streams_.end(), stream), streams_.end());
    }

    std::unique_ptr<drivers::audio_output_stream> audio_driver_libretro::new_output_stream(const std::uint32_t sample_rate,
        const std::uint8_t channels, drivers::data_callback callback) {
        if ((sample_rate == 0) || (channels == 0)) {
            return nullptr;
        }

        return std::make_unique<audio_output_stream_libretro>(this, sample_rate, channels, std::move(callback));
    }

    std::unique_ptr<drivers::audio_input_stream> audio_driver_libretro::new_input_stream(const std::uint32_t sample_rate,
        const std::uint8_t channels, drivers::data_callback callback) {
        // No microphone through libretro.
        return nullptr;
    }

    std::uint32_t audio_driver_libretro::native_sample_rate() {
        return OUTPUT_SAMPLE_RATE;
    }

    void audio_driver_libretro::render(std::int16_t *out, const std::size_t frames) {
        mix_buffer_.assign(frames * 2, 0);

        {
            std::lock_guard<std::recursive_mutex> guard(streams_lock_);

            const float master = static_cast<float>(master_volume()) / 100.0f;
            const std::vector<audio_output_stream_libretro *> snapshot = streams_;

            for (audio_output_stream_libretro *stream : snapshot) {
                // A drained callback earlier in this loop may have destroyed it.
                if (std::find(streams_.begin(), streams_.end(), stream) == streams_.end()) {
                    continue;
                }

                if (stream->mix_into(mix_buffer_.data(), frames, OUTPUT_SAMPLE_RATE, master)) {
                    if (stream->drained_callback_) {
                        stream->drained_callback_();
                    }
                }
            }
        }

        for (std::size_t i = 0; i < frames * 2; i++) {
            out[i] = static_cast<std::int16_t>(std::clamp<std::int32_t>(mix_buffer_[i], -32768, 32767));
        }
    }
}
