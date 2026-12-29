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

#include <drivers/graphics/context.h>

#include <cstdint>
#include <functional>

namespace eka2l1::libretro {
    /**
     * \brief The GL context RetroArch hands to the core.
     *
     * It is already current on the thread calling retro_run, which is the only thread the graphics
     * driver runs commands on. Presenting means drawing into the frontend's framebuffer object.
     */
    class gl_context_libretro : public drivers::graphics::gl_context {
        std::function<std::uintptr_t()> get_framebuffer_;

    public:
        explicit gl_context_libretro(const bool is_gles, std::function<std::uintptr_t()> get_framebuffer)
            : get_framebuffer_(std::move(get_framebuffer)) {
            m_opengl_mode = is_gles ? mode::opengl_es : mode::opengl;
        }

        bool make_current() override {
            return true;
        }

        bool clear_current() override {
            return true;
        }

        void swap_buffers() override {
        }

        void update(const std::uint32_t new_width, const std::uint32_t new_height) override {
            m_backbuffer_width = new_width;
            m_backbuffer_height = new_height;
        }

        void set_swap_interval(const std::int32_t interval) override {
        }

        bool is_headless() const override {
            return false;
        }

        std::unique_ptr<gl_context> create_shared_context() override {
            return nullptr;
        }

        unsigned int swapchain_framebuffer() const override {
            return get_framebuffer_ ? static_cast<unsigned int>(get_framebuffer_()) : 0;
        }
    };
}
