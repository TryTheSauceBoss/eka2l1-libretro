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

#pragma once

#include <drivers/audio/audio.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace eka2l1::libretro {
    class audio_driver_libretro;

    /**
     * \brief Output stream that is pulled by the libretro frontend once per retro_run, instead of
     *        by a host audio thread. Every stream is resampled to the core's output rate and mixed.
     */
    struct audio_output_stream_libretro : public drivers::audio_output_stream {
    private:
        friend class audio_driver_libretro;

        drivers::data_callback callback_;

        bool playing_ = false;
        bool pausing_ = false;
        bool ended_ = false;
        float volume_ = 1.0f;

        // Interleaved stereo frames pulled from the guest but not yet resampled out.
        std::deque<std::int16_t> pending_;
        double phase_ = 0.0;

        std::uint64_t frames_pulled_ = 0;
        std::uint64_t idled_frames_ = 0;

        std::vector<std::int16_t> pull_buffer_;

        // Returns true if the stream ran dry during this mix.
        bool mix_into(std::int32_t *dest, const std::size_t out_frames, const std::uint32_t out_rate, const float master);

    public:
        explicit audio_output_stream_libretro(audio_driver_libretro *driver, const std::uint32_t sample_rate,
            const std::uint8_t channels, drivers::data_callback callback);
        ~audio_output_stream_libretro() override;

        bool start() override;
        bool stop() override;
        void pause() override;

        bool is_playing() override;
        bool is_pausing() override;

        bool set_volume(const float volume) override;
        float get_volume() const override;

        bool current_frame_position(std::uint64_t *pos) override;
    };

    class audio_driver_libretro : public drivers::audio_driver {
        friend struct audio_output_stream_libretro;

        std::recursive_mutex streams_lock_;
        std::vector<audio_output_stream_libretro *> streams_;
        std::vector<std::int32_t> mix_buffer_;

        void attach(audio_output_stream_libretro *stream);
        void detach(audio_output_stream_libretro *stream);

    public:
        static constexpr std::uint32_t OUTPUT_SAMPLE_RATE = 48000;

        explicit audio_driver_libretro(const std::uint32_t initial_master_volume = 100,
            const drivers::player_type preferred_midi_backend = drivers::player_type_tsf);
        ~audio_driver_libretro() override;

        std::unique_ptr<drivers::audio_output_stream> new_output_stream(const std::uint32_t sample_rate,
            const std::uint8_t channels, drivers::data_callback callback) override;

        std::unique_ptr<drivers::audio_input_stream> new_input_stream(const std::uint32_t sample_rate,
            const std::uint8_t channels, drivers::data_callback callback) override;

        std::uint32_t native_sample_rate() override;

        /**
         * \brief Produce interleaved stereo S16 frames at OUTPUT_SAMPLE_RATE.
         */
        void render(std::int16_t *out, const std::size_t frames);
    };
}
