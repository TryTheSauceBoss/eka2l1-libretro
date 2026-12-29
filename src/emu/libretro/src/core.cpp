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

// libretro frontend for EKA2L1.
//
// Threads:
//  - The frontend thread (retro_run) owns the GL context. It runs the graphics driver's queued
//    command lists, mixes audio and feeds input.
//  - The "Symbian OS thread" runs the emulated system loop, like on the other frontends.
//
// Content:
//  - N-Gage 1.0 game card dumps (.zip/.7z of the card, or any .app inside an extracted card),
//    mounted as drive E: and launched directly.
//  - SIS/SISX installers (N-Gage 2.0 and other S60 games): installed on first load, then launched.
//  - .n-gage files: copied into E:\N-Gage\ and the N-Gage app is started.
//  - .eka2l1 text files: launch an app that is already installed ("uid=0x..." or "app=Name").

#include <libretro.h>

#include <libretro_frontend/audio_libretro.h>
#include <libretro_frontend/context_libretro.h>

#include <common/applauncher.h>
#include <common/cvt.h>
#include <common/fileutils.h>
#include <common/log.h>
#include <common/path.h>
#include <common/platform.h>
#include <common/thread.h>

#include <config/app_settings.h>
#include <config/config.h>

#include <drivers/graphics/backend/ogl/graphics_ogl.h>
#include <drivers/graphics/graphics.h>
#include <drivers/itc.h>
#include <drivers/sensor/sensor.h>
#include <drivers/ui/input_dialog.h>

#include <kernel/kernel.h>
#include <package/manager.h>

#include <services/applist/applist.h>
#include <services/drm/rights/rights.h>
#include <services/window/screen.h>
#include <services/window/window.h>

#include <system/devices.h>
#include <system/epoc.h>
#include <system/installation/firmware.h>
#include <system/installation/rpkg.h>

#include <utils/apacmd.h>
#include <vfs/vfs.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------------------------
// Frontend callbacks
// ---------------------------------------------------------------------------------------------

static retro_environment_t environ_cb = nullptr;
static retro_video_refresh_t video_cb = nullptr;
static retro_audio_sample_t audio_cb = nullptr;
static retro_audio_sample_batch_t audio_batch_cb = nullptr;
static retro_input_poll_t input_poll_cb = nullptr;
static retro_input_state_t input_state_cb = nullptr;
static retro_log_printf_t log_cb = nullptr;

static retro_hw_render_callback hw_render = {};

static void core_log(enum retro_log_level level, const char *fmt, ...) {
    char buffer[2048];

    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);

    if (log_cb) {
        log_cb(level, "[EKA2L1] %s\n", buffer);
    } else {
        std::fprintf(stderr, "[EKA2L1] %s\n", buffer);
    }
}

static void show_message(const std::string &text, const unsigned frames = 600) {
    core_log(RETRO_LOG_INFO, "%s", text.c_str());

    if (!environ_cb) {
        return;
    }

    retro_message msg;
    msg.msg = text.c_str();
    msg.frames = frames;
    environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &msg);
}

// ---------------------------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------------------------

namespace {
    // Symbian standard scan codes, as sent by the Android frontend.
    constexpr int SYM_KEY_UP = 0x10;
    constexpr int SYM_KEY_DOWN = 0x11;
    constexpr int SYM_KEY_LEFT = 0x0E;
    constexpr int SYM_KEY_RIGHT = 0x0F;
    constexpr int SYM_KEY_OK = 0xA7;
    constexpr int SYM_KEY_SOFT_LEFT = 0xA4;
    constexpr int SYM_KEY_SOFT_RIGHT = 0xA5;
    constexpr int SYM_KEY_CLEAR = 0x01;
    constexpr int SYM_KEY_CALL = 0xB4;
    constexpr int SYM_KEY_END = 0xB5;
    constexpr int SYM_KEY_EDIT = 0x12;
    constexpr int SYM_KEY_STAR = '*';
    constexpr int SYM_KEY_HASH = 0x7F;
    constexpr int SYM_KEY_NONE = -1;

    struct key_choice {
        const char *value;
        int code;
    };

    // The value strings are what the core options show.
    const key_choice KEY_CHOICES[] = {
        { "5", '5' },
        { "7", '7' },
        { "9", '9' },
        { "OK (Fire)", SYM_KEY_OK },
        { "Left Soft", SYM_KEY_SOFT_LEFT },
        { "Right Soft", SYM_KEY_SOFT_RIGHT },
        { "*", SYM_KEY_STAR },
        { "#", SYM_KEY_HASH },
        { "0", '0' },
        { "1", '1' },
        { "2", '2' },
        { "3", '3' },
        { "4", '4' },
        { "6", '6' },
        { "8", '8' },
        { "Clear (C)", SYM_KEY_CLEAR },
        { "Call (Green)", SYM_KEY_CALL },
        { "End (Red)", SYM_KEY_END },
        { "Edit (Pencil)", SYM_KEY_EDIT },
        { "Up", SYM_KEY_UP },
        { "Down", SYM_KEY_DOWN },
        { "Left", SYM_KEY_LEFT },
        { "Right", SYM_KEY_RIGHT },
        { "None", SYM_KEY_NONE },
    };

    struct pad_button {
        unsigned id;
        const char *option_key;
        const char *description;
        const char *default_value;
    };

    const pad_button PAD_BUTTONS[] = {
        { RETRO_DEVICE_ID_JOYPAD_A, "eka2l1_map_a", "RetroPad A", "5" },
        { RETRO_DEVICE_ID_JOYPAD_B, "eka2l1_map_b", "RetroPad B", "7" },
        { RETRO_DEVICE_ID_JOYPAD_X, "eka2l1_map_x", "RetroPad X", "OK (Fire)" },
        { RETRO_DEVICE_ID_JOYPAD_Y, "eka2l1_map_y", "RetroPad Y", "9" },
        { RETRO_DEVICE_ID_JOYPAD_L, "eka2l1_map_l", "RetroPad L", "*" },
        { RETRO_DEVICE_ID_JOYPAD_R, "eka2l1_map_r", "RetroPad R", "#" },
        { RETRO_DEVICE_ID_JOYPAD_L2, "eka2l1_map_l2", "RetroPad L2", "1" },
        { RETRO_DEVICE_ID_JOYPAD_R2, "eka2l1_map_r2", "RetroPad R2", "3" },
        { RETRO_DEVICE_ID_JOYPAD_L3, "eka2l1_map_l3", "RetroPad L3", "0" },
        { RETRO_DEVICE_ID_JOYPAD_R3, "eka2l1_map_r3", "RetroPad R3", "Clear (C)" },
        { RETRO_DEVICE_ID_JOYPAD_SELECT, "eka2l1_map_select", "RetroPad Select", "Right Soft" },
        { RETRO_DEVICE_ID_JOYPAD_START, "eka2l1_map_start", "RetroPad Start", "Left Soft" },
    };

    constexpr std::size_t PAD_BUTTON_COUNT = sizeof(PAD_BUTTONS) / sizeof(PAD_BUTTONS[0]);

    int key_code_from_choice(const char *value) {
        if (!value) {
            return SYM_KEY_NONE;
        }

        for (const key_choice &choice : KEY_CHOICES) {
            if (std::strcmp(choice.value, value) == 0) {
                return choice.code;
            }
        }

        return SYM_KEY_NONE;
    }

    enum class content_kind {
        ngage1_card,
        sis_package,
        ngage2_file,
        launcher_file,
        unknown
    };

    struct launch_file_info {
        std::optional<std::uint32_t> uid;
        std::string app_name;
        std::string device;
    };
}

// ---------------------------------------------------------------------------------------------
// Emulator state
// ---------------------------------------------------------------------------------------------

namespace {
    struct core_state {
        fs::path previous_cwd;
        fs::path base_dir;

        eka2l1::config::state conf;
        std::unique_ptr<eka2l1::config::app_settings> app_settings;
        std::unique_ptr<eka2l1::system> symsys;
        std::unique_ptr<eka2l1::libretro::audio_driver_libretro> audio_driver;
        std::unique_ptr<eka2l1::drivers::sensor_driver> sensor_driver;
        std::unique_ptr<eka2l1::drivers::graphics_driver> graphics_driver;

        eka2l1::window_server *winserv = nullptr;
        std::vector<std::pair<eka2l1::epoc::screen *, std::size_t>> redraw_handles;

        std::thread os_thread;
        std::atomic<bool> should_quit{ false };
        std::atomic<bool> app_exited{ false };
        std::atomic<bool> context_lost{ false };
        bool shutdown_requested = false;

        int present_status = 0;

        // Framebuffer the guest screen is drawn into, in pixels.
        std::atomic<int> fb_width{ 176 };
        std::atomic<int> fb_height{ 208 };
        std::atomic<int> drawn_width{ 176 };
        std::atomic<int> drawn_height{ 208 };

        int geometry_width = 0;
        int geometry_height = 0;

        bool is_gles = false;
        bool pointer_down = false;

        int key_map[PAD_BUTTON_COUNT];
        bool pad_held[PAD_BUTTON_COUNT];
        bool dpad_held[4];

        std::mutex input_lock;
    };

    std::unique_ptr<core_state> state;

    // Options (read on load and whenever the frontend says they changed)
    int opt_scale = 2;
    bool opt_nearest = true;
    bool opt_touch = true;
    bool opt_analog_dpad = true;
    int opt_frame_wait_ms = 10;
    std::string opt_device = "auto";
}

// ---------------------------------------------------------------------------------------------
// UI hooks the emulator calls into (text input and yes/no dialogs).
// libretro has no dialogs: text input keeps the suggested text and questions take the first answer.
// ---------------------------------------------------------------------------------------------

namespace eka2l1::drivers::ui {
    bool open_input_view(const std::u16string &initial_text, const int max_len, input_dialog_complete_callback complete_callback) {
        std::u16string text = initial_text;
        if (text.empty()) {
            text = u"Player";
        }

        if ((max_len > 0) && (text.length() > static_cast<std::size_t>(max_len))) {
            text.resize(max_len);
        }

        if (complete_callback) {
            complete_callback(text);
        }

        return true;
    }

    void close_input_view() {
    }

    dialog_cancel_callback show_yes_no_dialog(const std::u16string &text, const std::u16string &button1_text, const std::u16string &button2_text,
        yes_no_dialog_complete_callback complete_callback) {
        show_message(common::ucs2_to_utf8(text), 240);

        if (complete_callback) {
            complete_callback(0);
        }

        return {};
    }
}

#if !EKA2L1_PLATFORM(ANDROID) && !EKA2L1_PLATFORM(IOS)
// Android and iOS builds have their own in common/. On desktop the Qt frontend provides it.
namespace eka2l1::common {
    bool launch_browser(const std::string &url) {
        show_message("EKA2L1: the game wants to open " + url, 300);
        return false;
    }
}
#endif

// ---------------------------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------------------------

static std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

static const char *get_option(const char *key) {
    retro_variable var = { key, nullptr };
    if (environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
        return var.value;
    }

    return nullptr;
}

static void read_options() {
    if (const char *v = get_option("eka2l1_resolution")) {
        opt_scale = std::clamp(std::atoi(v), 1, 4);
    }

    if (const char *v = get_option("eka2l1_filter")) {
        opt_nearest = (std::strcmp(v, "nearest") == 0);
    }

    if (const char *v = get_option("eka2l1_touch")) {
        opt_touch = (std::strcmp(v, "enabled") == 0);
    }

    if (const char *v = get_option("eka2l1_analog_dpad")) {
        opt_analog_dpad = (std::strcmp(v, "enabled") == 0);
    }

    if (const char *v = get_option("eka2l1_frame_wait")) {
        opt_frame_wait_ms = std::clamp(std::atoi(v), 0, 33);
    }

    if (const char *v = get_option("eka2l1_device")) {
        opt_device = v;
    }

    if (state) {
        std::lock_guard<std::mutex> guard(state->input_lock);
        for (std::size_t i = 0; i < PAD_BUTTON_COUNT; i++) {
            const char *v = get_option(PAD_BUTTONS[i].option_key);
            state->key_map[i] = key_code_from_choice(v ? v : PAD_BUTTONS[i].default_value);
        }

        state->conf.nearest_neighbor_filtering = opt_nearest;
    }
}

static eka2l1::applist_server *get_applist_server() {
    eka2l1::kernel_system *kern = state->symsys->get_kernel_system();
    if (!kern) {
        return nullptr;
    }

    return reinterpret_cast<eka2l1::applist_server *>(kern->get_by_name<eka2l1::service::server>(
        eka2l1::get_app_list_server_name_by_epocver(kern->get_epoc_version())));
}

static eka2l1::window_server *get_window_server() {
    eka2l1::kernel_system *kern = state->symsys->get_kernel_system();
    if (!kern) {
        return nullptr;
    }

    return reinterpret_cast<eka2l1::window_server *>(kern->get_by_name<eka2l1::service::server>(
        eka2l1::get_winserv_name_by_epocver(state->symsys->get_symbian_version_use())));
}

static std::optional<std::string> mmc_id_from_path(const fs::path &path) {
    const std::string folder_name = path.filename().string();
    std::regex mmc_id_regex("[0-9a-fA-F]+-[0-9a-fA-F]+-[0-9a-fA-F]+-[0-9a-fA-F]+", std::regex_constants::icase);
    std::smatch matches;

    if (std::regex_search(folder_name, matches, mmc_id_regex)) {
        return matches[0];
    }

    return std::nullopt;
}

static content_kind classify_content(const fs::path &path) {
    const std::string ext = lower(path.extension().string());

    if (ext == ".zip" || ext == ".7z" || ext == ".app") {
        return content_kind::ngage1_card;
    }

    if (ext == ".sis" || ext == ".sisx") {
        return content_kind::sis_package;
    }

    if (ext == ".n-gage") {
        return content_kind::ngage2_file;
    }

    if (ext == ".eka2l1") {
        return content_kind::launcher_file;
    }

    return content_kind::unknown;
}

static launch_file_info parse_launch_file(const fs::path &path) {
    launch_file_info info;
    std::ifstream file(path);
    std::string line;

    while (std::getline(file, line)) {
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }

        std::string key = lower(line.substr(0, eq));
        std::string value = line.substr(eq + 1);

        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
            value.pop_back();
        }

        key.erase(std::remove_if(key.begin(), key.end(), [](unsigned char c) { return std::isspace(c); }), key.end());

        if (key == "uid") {
            try {
                info.uid = static_cast<std::uint32_t>(std::stoul(value, nullptr, 0));
            } catch (...) {
            }
        } else if (key == "app") {
            info.app_name = value;
        } else if (key == "device") {
            info.device = value;
        }
    }

    return info;
}

// ---------------------------------------------------------------------------------------------
// Firmware installation from system/eka2l1/firmware
// ---------------------------------------------------------------------------------------------

static void install_firmware_folder() {
    const fs::path firmware_dir = state->base_dir / "firmware";
    std::error_code ec;

    fs::create_directories(firmware_dir, ec);

    if (!fs::is_directory(firmware_dir, ec)) {
        return;
    }

    eka2l1::device_manager *dvcmngr = state->symsys->get_device_manager();

    const eka2l1::host_path storage = state->conf.storage;
    const eka2l1::host_path rom_resident_path(eka2l1::add_path(storage, "roms/"));
    const eka2l1::host_path root_z_path(eka2l1::add_path(storage, "drives/z/"));

    eka2l1::common::create_directories(rom_resident_path);
    eka2l1::common::create_directories(root_z_path);

    std::vector<fs::path> rpkgs;
    std::vector<fs::path> roms;
    std::vector<fs::path> vpls;

    for (const auto &entry : fs::directory_iterator(firmware_dir, ec)) {
        if (!entry.is_regular_file()) {
            continue;
        }

        const std::string ext = lower(entry.path().extension().string());

        if (ext == ".rpkg") {
            rpkgs.push_back(entry.path());
        } else if (ext == ".rom" || ext == ".bin" || ext == ".img") {
            roms.push_back(entry.path());
        } else if (ext == ".vpl") {
            vpls.push_back(entry.path());
        }
    }

    bool installed_any = false;

    auto marker_for = [](const fs::path &p) {
        fs::path marker = p;
        marker += ".installed";
        return marker;
    };

    auto finish = [&](const fs::path &source, const eka2l1::device_installation_error err) {
        if ((err == eka2l1::device_installation_none) || (err == eka2l1::device_installation_already_exist)) {
            std::ofstream(marker_for(source)) << "installed\n";
            installed_any |= (err == eka2l1::device_installation_none);
            core_log(RETRO_LOG_INFO, "Firmware %s installed", source.filename().string().c_str());
        } else {
            show_message("EKA2L1: could not install firmware " + source.filename().string() + " (error " + std::to_string(static_cast<int>(err)) + ")");
        }
    };

    for (const fs::path &rom : roms) {
        if (fs::exists(marker_for(rom), ec)) {
            continue;
        }

        // Prefer the RPKG with the same name, else the only RPKG in the folder.
        std::string rpkg_path;
        fs::path same_name = rom;
        same_name.replace_extension(".rpkg");

        if (fs::exists(same_name, ec)) {
            rpkg_path = same_name.string();
        } else if (rpkgs.size() == 1) {
            rpkg_path = rpkgs[0].string();
        }

        show_message("EKA2L1: installing firmware " + rom.filename().string() + "...", 180);

        const eka2l1::device_installation_error err = eka2l1::loader::install_rom_with_optional_rpkg(dvcmngr,
            eka2l1::host_path(rom.string()), eka2l1::host_path(rpkg_path), rom_resident_path, root_z_path, true, nullptr, nullptr);

        finish(rom, err);
    }

    for (const fs::path &vpl : vpls) {
        if (fs::exists(marker_for(vpl), ec)) {
            continue;
        }

        show_message("EKA2L1: installing firmware " + vpl.filename().string() + "...", 180);

        const eka2l1::device_installation_error err = eka2l1::install_firmware(dvcmngr, eka2l1::host_path(vpl.string()),
            storage, rom_resident_path, true, [](const std::vector<std::string> &) -> int { return 0; }, nullptr, nullptr);

        finish(vpl, err);
    }

    if (installed_any) {
        dvcmngr->save_devices();
    }
}

// Picks the device to boot for the content, or -1 when nothing suitable is installed.
static int pick_device(const content_kind kind, const std::string &wanted_firmware) {
    eka2l1::device_manager *dvcmngr = state->symsys->get_device_manager();
    auto &devices = dvcmngr->get_devices();

    if (devices.empty()) {
        return -1;
    }

    if (!wanted_firmware.empty()) {
        for (std::size_t i = 0; i < devices.size(); i++) {
            if (lower(devices[i].firmware_code) == lower(wanted_firmware)) {
                return static_cast<int>(i);
            }
        }
    }

    if (opt_device != "auto") {
        const int index = std::atoi(opt_device.c_str()) - 1;
        if ((index >= 0) && (index < static_cast<int>(devices.size()))) {
            return index;
        }
    }

    int best = -1;
    int best_score = -1;

    for (std::size_t i = 0; i < devices.size(); i++) {
        const eka2l1::device &dvc = devices[i];
        const std::string code = lower(dvc.firmware_code);
        int score = 0;

        if (kind == content_kind::ngage1_card) {
            // Classic N-Gage (NEM-4) and N-Gage QD (RH-29) first, then other S60v1/v2 phones.
            if (code.find("rh-29") != std::string::npos || code.find("nem-4") != std::string::npos) {
                score = 100;
            } else if (dvc.ver >= ::epocver::epoc6 && dvc.ver <= ::epocver::epoc81a) {
                score = 50;
            } else {
                score = 1;
            }
        } else if (kind == content_kind::launcher_file) {
            score = (static_cast<int>(i) == state->conf.device) ? 100 : 1;
        } else {
            // N-Gage 2.0 targets S60v3 FP1/FP2 phones with a keypad.
            switch (dvc.ver) {
            case ::epocver::epoc93fp1:
            case ::epocver::epoc93fp2:
                score = 100;
                break;
            case ::epocver::epoc91:
                score = 70;
                break;
            case ::epocver::epoc94:
            case ::epocver::epoc95:
            case ::epocver::epoc10:
                score = 40;
                break;
            default:
                score = 1;
                break;
            }
        }

        if (score > best_score) {
            best_score = score;
            best = static_cast<int>(i);
        }
    }

    return best;
}

// ---------------------------------------------------------------------------------------------
// Boot
// ---------------------------------------------------------------------------------------------

static void on_system_reset(eka2l1::system *sys) {
    state->winserv = get_window_server();

    // The patch libraries are reloaded by every reset after the first boot
    if (state->audio_driver) {
        sys->initialize_user_parties();
    }
}

static bool boot_device(const int index) {
    eka2l1::system *sys = state->symsys.get();

    if (!sys->set_device(static_cast<std::uint8_t>(index))) {
        return false;
    }

    state->conf.device = index;

    eka2l1::device_manager *dvcmngr = sys->get_device_manager();
    eka2l1::device *dvc = dvcmngr->get_current();

    if (!dvc) {
        return false;
    }

    // Keep the configured language if the device has it.
    if (std::find(dvc->languages.begin(), dvc->languages.end(), state->conf.language) == dvc->languages.end()) {
        state->conf.language = dvc->default_language_code;
    }

    core_log(RETRO_LOG_INFO, "Device being used: %s (%s)", dvc->model.c_str(), dvc->firmware_code.c_str());

    sys->mount_device_drives();
    state->winserv = get_window_server();

    sys->add_system_reset_callback([](eka2l1::system *the_sys) {
        on_system_reset(the_sys);
    });

    // Drive Z goes in after the ROM is loaded, so its file system exists.
    sys->mount(drive_z, drive_media::rom, eka2l1::add_path(state->conf.storage, "/drives/z/"),
        io_attrib_internal | io_attrib_write_protected);

    eka2l1::drivers::player_type player_be = eka2l1::drivers::player_type_tsf;
    if (state->conf.midi_backend == eka2l1::config::MIDI_BACKEND_MINIBAE) {
        player_be = eka2l1::drivers::player_type_minibae;
    }

    state->audio_driver = std::make_unique<eka2l1::libretro::audio_driver_libretro>(state->conf.audio_master_volume, player_be);
    state->audio_driver->set_bank_path(eka2l1::drivers::MIDI_BANK_TYPE_HSB, eka2l1::host_path{ state->conf.hsb_bank_path });
    state->audio_driver->set_bank_path(eka2l1::drivers::MIDI_BANK_TYPE_SF2, eka2l1::host_path{ state->conf.sf2_bank_path });
    sys->set_audio_driver(state->audio_driver.get());

    state->sensor_driver = eka2l1::drivers::sensor_driver::instantiate();
    sys->set_sensor_driver(state->sensor_driver.get());

    sys->initialize_user_parties();

    // Same patched DLLs the other frontends drop in.
    eka2l1::io_system *io = sys->get_io_system();

    std::vector<std::tuple<eka2l1::guest_path, eka2l1::host_path, ::epocver>> dlls_need_to_copy = {
        { eka2l1::guest_path(u"Z:\\sys\\bin\\goommonitor.dll"), eka2l1::host_path("patch/goommonitor_general.dll"), ::epocver::epoc94 },
        { eka2l1::guest_path(u"Z:\\sys\\bin\\avkonfep.dll"), eka2l1::host_path("patch/avkonfep_general.dll"), ::epocver::epoc93fp1 }
    };

    for (auto &[guest, source, ver_required] : dlls_need_to_copy) {
        if (sys->get_symbian_version_use() < ver_required) {
            continue;
        }

        auto where_to_copy = io->get_raw_path(guest);

        if (where_to_copy.has_value() && eka2l1::common::exists(source)) {
            eka2l1::host_path destination_path = where_to_copy.value();
            eka2l1::host_path backup_path = destination_path + ".bak";

            if (eka2l1::common::exists(destination_path) && !eka2l1::common::exists(backup_path)) {
                eka2l1::common::move_file(destination_path, backup_path);
            }

            eka2l1::common::copy_file(source, destination_path, true);
        }
    }

    eka2l1::manager::packages *pkgmngr = sys->get_packages();
    pkgmngr->load_registries();
    pkgmngr->migrate_legacy_registries();

    // No dialogs in libretro: accept installer notes, pick English or the first language offered.
    pkgmngr->show_text = [](const char *text, const bool one_button) -> bool {
        if (text) {
            core_log(RETRO_LOG_INFO, "Installer: %s", text);
        }
        return true;
    };

    pkgmngr->choose_lang = [](const int *languages, const int count) -> int {
        for (int i = 0; i < count; i++) {
            if (languages[i] == 1) {
                return languages[i];
            }
        }

        return (count > 0) ? languages[0] : 1;
    };

    return true;
}

// N-Gage 2.0 licence files (the .ng2l YAML the other frontends import) dropped in system/eka2l1/licenses.
static void import_licenses() {
    const fs::path licenses_dir = state->base_dir / "licenses";
    std::error_code ec;

    fs::create_directories(licenses_dir, ec);

    eka2l1::kernel_system *kern = state->symsys->get_kernel_system();
    auto *rights = kern ? reinterpret_cast<eka2l1::rights_server *>(kern->get_by_name<eka2l1::service::server>(eka2l1::RIGHTS_SERVER_NAME)) : nullptr;

    if (!rights) {
        return;
    }

    for (const auto &entry : fs::directory_iterator(licenses_dir, ec)) {
        if (!entry.is_regular_file()) {
            continue;
        }

        fs::path marker = entry.path();
        marker += ".imported";

        const std::string ext = lower(entry.path().extension().string());
        if (ext == ".imported" || fs::exists(marker, ec)) {
            continue;
        }

        std::ifstream file(entry.path(), std::ios::binary);
        std::stringstream content;
        content << file.rdbuf();

        std::vector<std::string> success;
        std::vector<std::string> failed;

        if (rights->import_ng2l(content.str(), success, failed)) {
            std::ofstream(marker) << "imported\n";
            show_message("EKA2L1: imported licences for " + std::to_string(success.size()) + " game(s)", 240);
        }
    }
}

// Mounts an N-Gage 1.0 card on E: and returns its registration.
static std::optional<eka2l1::apa_app_registry> prepare_ngage1_card(const fs::path &content) {
    eka2l1::system *sys = state->symsys.get();
    eka2l1::io_system *io = sys->get_io_system();

    fs::path card_path = content;
    const std::string ext = lower(content.extension().string());
    bool is_folder = false;

    if (ext == ".app") {
        // <card>/System/Apps/<Game>/<Game>.app
        card_path = content.parent_path().parent_path().parent_path().parent_path();
        is_folder = true;
    }

    io->unmount(drive_e);

    if (is_folder) {
        if (!io->mount_physical_path(drive_e, drive_media::physical, io_attrib_removeable | io_attrib_write_protected,
                eka2l1::host_path(card_path.string()))) {
            show_message("EKA2L1: could not mount the game card folder");
            return std::nullopt;
        }
    } else {
        show_message("EKA2L1: mounting game card...", 120);

        const eka2l1::zip_mount_error err = sys->mount_game_zip(drive_e, drive_media::physical,
            eka2l1::host_path(card_path.string()), io_attrib_write_protected);

        if (err != eka2l1::zip_mount_error_none) {
            switch (err) {
            case eka2l1::zip_mount_error_not_zip:
                show_message("EKA2L1: this file is not an archive EKA2L1 can read");
                break;
            case eka2l1::zip_mount_error_no_system_folder:
                show_message("EKA2L1: the game dump has no System folder at its root");
                break;
            default:
                show_message("EKA2L1: the game archive is corrupted");
                break;
            }

            return std::nullopt;
        }
    }

    const std::optional<std::string> mmc_id = mmc_id_from_path(is_folder ? card_path : content.parent_path() / content.stem());
    state->conf.current_mmc_id = mmc_id.value_or(state->conf.mmc_id);

    eka2l1::apa_app_registry registry;
    if (!sys->get_ngage_game_info_mounted(registry)) {
        show_message("EKA2L1: no N-Gage game found on this card");
        return std::nullopt;
    }

    return registry;
}

static std::set<std::uint32_t> current_app_uids() {
    std::set<std::uint32_t> uids;
    eka2l1::applist_server *alserv = get_applist_server();

    if (alserv) {
        alserv->rescan_registries(state->symsys->get_io_system());
        for (auto &reg : alserv->get_registerations()) {
            uids.insert(reg.mandatory_info.uid);
        }
    }

    return uids;
}

static fs::path install_cache_path() {
    return state->base_dir / "libretro_installed.txt";
}

static std::map<std::string, std::uint32_t> read_install_cache() {
    std::map<std::string, std::uint32_t> result;
    std::ifstream file(install_cache_path());
    std::string line;

    while (std::getline(file, line)) {
        const std::size_t tab = line.rfind('\t');
        if (tab == std::string::npos) {
            continue;
        }

        try {
            result[line.substr(0, tab)] = static_cast<std::uint32_t>(std::stoul(line.substr(tab + 1), nullptr, 16));
        } catch (...) {
        }
    }

    return result;
}

static void write_install_cache(const std::map<std::string, std::uint32_t> &cache) {
    std::ofstream file(install_cache_path(), std::ios::trunc);
    for (const auto &[key, uid] : cache) {
        char hex[16];
        std::snprintf(hex, sizeof(hex), "%08X", uid);
        file << key << '\t' << hex << '\n';
    }
}

static std::string install_cache_key(const fs::path &content) {
    eka2l1::device *dvc = state->symsys->get_device_manager()->get_current();
    return (dvc ? dvc->firmware_code : std::string("?")) + "|" + content.filename().string();
}

// Installs a SIS on the first load, and returns the app it added.
static std::optional<std::uint32_t> prepare_sis(const fs::path &content) {
    eka2l1::applist_server *alserv = get_applist_server();
    if (!alserv) {
        return std::nullopt;
    }

    auto cache = read_install_cache();
    const std::string key = install_cache_key(content);

    if (auto it = cache.find(key); it != cache.end()) {
        alserv->rescan_registries(state->symsys->get_io_system());
        if (alserv->get_registration(it->second)) {
            return it->second;
        }
    }

    const std::set<std::uint32_t> before = current_app_uids();

    show_message("EKA2L1: installing " + content.filename().string() + "...", 240);

    const int result = state->symsys->install_package(eka2l1::host_path(content.string()), state->symsys->get_default_install_drive());

    if (result != eka2l1::package::installation_result_success) {
        show_message("EKA2L1: installing the package failed");
        return std::nullopt;
    }

    const std::set<std::uint32_t> after = current_app_uids();

    // Prefer a visible app among the ones this package added.
    std::optional<std::uint32_t> chosen;
    for (const std::uint32_t uid : after) {
        if (before.count(uid)) {
            continue;
        }

        eka2l1::apa_app_registry *reg = alserv->get_registration(uid);
        if (!reg) {
            continue;
        }

        if (!chosen || !reg->caps.is_hidden) {
            chosen = uid;
            if (!reg->caps.is_hidden) {
                break;
            }
        }
    }

    if (!chosen) {
        show_message("EKA2L1: the package installed, but added no app to launch. Use a .eka2l1 file with its UID.");
        return std::nullopt;
    }

    cache[key] = chosen.value();
    write_install_cache(cache);

    return chosen;
}

// Copies a .n-gage game where the N-Gage app looks for it, and returns the N-Gage app.
static std::optional<std::uint32_t> prepare_ngage2_file(const fs::path &content) {
    eka2l1::io_system *io = state->symsys->get_io_system();
    std::optional<eka2l1::host_path> ngage_dir = io->get_raw_path(eka2l1::guest_path(u"E:\\N-Gage\\"));

    if (!ngage_dir.has_value()) {
        show_message("EKA2L1: drive E: is not available on this device");
        return std::nullopt;
    }

    std::error_code ec;
    const fs::path target_dir(ngage_dir->utf8());
    fs::create_directories(target_dir, ec);
    fs::copy_file(content, target_dir / content.filename(), fs::copy_options::skip_existing, ec);

    eka2l1::applist_server *alserv = get_applist_server();
    if (!alserv) {
        return std::nullopt;
    }

    alserv->rescan_registries(io);

    for (auto &reg : alserv->get_registerations()) {
        const std::string caption = lower(eka2l1::common::ucs2_to_utf8(reg.mandatory_info.long_caption.to_std_string(nullptr)));
        if (caption.find("n-gage") != std::string::npos) {
            return reg.mandatory_info.uid;
        }
    }

    show_message("EKA2L1: install the N-Gage 2.0 app (its .sis) first to play .n-gage files");
    return std::nullopt;
}

static std::optional<std::uint32_t> resolve_launch_file(const launch_file_info &info) {
    eka2l1::applist_server *alserv = get_applist_server();
    if (!alserv) {
        return std::nullopt;
    }

    alserv->rescan_registries(state->symsys->get_io_system());

    if (info.uid.has_value()) {
        if (alserv->get_registration(info.uid.value())) {
            return info.uid;
        }
    }

    if (!info.app_name.empty()) {
        for (auto &reg : alserv->get_registerations()) {
            const std::string caption = eka2l1::common::ucs2_to_utf8(reg.mandatory_info.long_caption.to_std_string(nullptr));
            if (lower(caption) == lower(info.app_name)) {
                return reg.mandatory_info.uid;
            }
        }
    }

    show_message("EKA2L1: the app named in the .eka2l1 file is not installed on this device");
    return std::nullopt;
}

static bool launch_registry(eka2l1::apa_app_registry &registry) {
    eka2l1::applist_server *alserv = get_applist_server();
    eka2l1::kernel_system *kern = state->symsys->get_kernel_system();

    if (!alserv || !kern) {
        return false;
    }

    eka2l1::epoc::apa::command_line cmdline;

    kern->lock();
    const bool launched = alserv->launch_app(registry, cmdline, nullptr, [](eka2l1::kernel::process *) {
        if (state) {
            state->app_exited = true;
        }
    });
    kern->unlock();

    return launched;
}

// ---------------------------------------------------------------------------------------------
// Video
// ---------------------------------------------------------------------------------------------

static eka2l1::vec2 guest_screen_size() {
    if (state && state->winserv) {
        eka2l1::epoc::screen *scr = state->winserv->get_screens();
        if (scr) {
            const auto &mode = scr->current_mode();
            if ((mode.size.x > 0) && (mode.size.y > 0)) {
                return mode.size;
            }
        }
    }

    return eka2l1::vec2(176, 208);
}

static void draw_screen(eka2l1::drivers::graphics_command_builder &builder, eka2l1::epoc::screen *scr,
    const int window_width, const int window_height) {
    eka2l1::rect viewport;
    eka2l1::vec2 swapchain_size(window_width, window_height);
    viewport.size = swapchain_size;

    builder.set_swapchain_size(swapchain_size);
    builder.backup_state();
    builder.bind_bitmap(0);

    builder.set_feature(eka2l1::drivers::graphics_feature::cull, false);
    builder.set_feature(eka2l1::drivers::graphics_feature::depth_test, false);
    builder.set_feature(eka2l1::drivers::graphics_feature::blend, false);
    builder.set_feature(eka2l1::drivers::graphics_feature::clipping, false);
    builder.set_feature(eka2l1::drivers::graphics_feature::stencil_test, false);
    builder.set_viewport(viewport);

    builder.clear({ 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f }, eka2l1::drivers::draw_buffer_bit_color_buffer);

    if (scr && scr->screen_texture) {
        const auto &crr_mode = scr->current_mode();
        eka2l1::vec2 size = crr_mode.size;

        eka2l1::rect src;
        eka2l1::rect dest;
        src.size = size;

        // Fit inside the framebuffer keeping the aspect ratio, centered.
        float width = static_cast<float>(swapchain_size.x);
        float height = static_cast<float>(size.y) * swapchain_size.x / static_cast<float>(size.x);

        if (height > swapchain_size.y) {
            height = static_cast<float>(swapchain_size.y);
            width = static_cast<float>(size.x) * swapchain_size.y / static_cast<float>(size.y);
        }

        const int x = static_cast<int>((swapchain_size.x - width) / 2);
        const int y = static_cast<int>((swapchain_size.y - height) / 2);

        scr->set_native_scale_factor(state->graphics_driver.get(), width / static_cast<float>(size.x),
            height / static_cast<float>(size.y));

        scr->absolute_pos.x = x;
        scr->absolute_pos.y = y;

        dest.top = eka2l1::vec2(x, y);
        dest.size = eka2l1::vec2(static_cast<int>(width), static_cast<int>(height));

        eka2l1::drivers::advance_draw_pos_around_origin(dest, scr->ui_rotation);

        if (scr->ui_rotation % 180 != 0) {
            std::swap(dest.size.x, dest.size.y);
            std::swap(src.size.x, src.size.y);
        }

        src.size *= scr->display_scale_factor;

        std::uint32_t flags = 0;
        if (scr->flags_ & eka2l1::epoc::screen::FLAG_SCREEN_UPSCALE_FACTOR_LOCK) {
            flags |= eka2l1::drivers::bitmap_draw_flag_use_upscale_shader;
        }

        const eka2l1::drivers::filter_option filter = opt_nearest ? eka2l1::drivers::filter_option::nearest
                                                                  : eka2l1::drivers::filter_option::linear;

        builder.set_texture_filter(scr->screen_texture, true, filter);
        builder.set_texture_filter(scr->screen_texture, false, filter);
        builder.draw_bitmap(scr->screen_texture, 0, dest, src, eka2l1::vec2(0, 0),
            static_cast<float>(scr->ui_rotation), flags);
    }

    builder.load_backup_state();
}

static void register_draw_callbacks() {
    if (!state->winserv) {
        return;
    }

    for (eka2l1::epoc::screen *scr = state->winserv->get_screens(); scr; scr = scr->next) {
        const std::size_t handle = scr->add_screen_redraw_callback(state.get(), [](void *userdata, eka2l1::epoc::screen *scr, const bool is_dsa) {
            core_state *st = reinterpret_cast<core_state *>(userdata);
            if (!st->graphics_driver || st->should_quit) {
                return;
            }

            // One frame in flight: wait until retro_run presented the previous one.
            st->graphics_driver->wait_for(&st->present_status);

            if (st->should_quit) {
                return;
            }

            const int width = st->fb_width.load();
            const int height = st->fb_height.load();

            eka2l1::drivers::graphics_command_builder builder;
            draw_screen(builder, scr, width, height);

            st->drawn_width = width;
            st->drawn_height = height;
            st->present_status = -100;
            builder.present(&st->present_status);

            eka2l1::drivers::command_list retrieved = builder.retrieve_command_list();
            st->graphics_driver->submit_command_list(retrieved);
        });

        state->redraw_handles.emplace_back(scr, handle);
    }
}

static void update_geometry(const bool force) {
    const eka2l1::vec2 size = guest_screen_size();
    const int width = size.x * opt_scale;
    const int height = size.y * opt_scale;

    state->fb_width = width;
    state->fb_height = height;

    if (!force && (width == state->geometry_width) && (height == state->geometry_height)) {
        return;
    }

    state->geometry_width = width;
    state->geometry_height = height;

    if (environ_cb) {
        retro_game_geometry geometry = {};
        geometry.base_width = width;
        geometry.base_height = height;
        geometry.max_width = 2048;
        geometry.max_height = 2048;
        geometry.aspect_ratio = static_cast<float>(width) / static_cast<float>(height);
        environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
    }
}

// ---------------------------------------------------------------------------------------------
// Emulation thread
// ---------------------------------------------------------------------------------------------

static void os_thread_func() {
    eka2l1::common::set_thread_name("Symbian OS thread");
    eka2l1::common::set_thread_priority(eka2l1::common::thread_priority_high);

    while (!state->should_quit) {
        state->symsys->loop();
    }
}

static void stop_emulation() {
    if (!state || !state->os_thread.joinable()) {
        return;
    }

    state->should_quit = true;

    if (eka2l1::kernel_system *kern = state->symsys->get_kernel_system()) {
        kern->stop_cores_idling();
    }

    if (state->graphics_driver) {
        // Frees the guest from any wait on the graphics driver.
        state->graphics_driver->abort();
    }

    state->os_thread.join();
}

// ---------------------------------------------------------------------------------------------
// GL context
// ---------------------------------------------------------------------------------------------

static void *gl_proc_loader(const char *name) {
    return reinterpret_cast<void *>(hw_render.get_proc_address(name));
}

static std::unique_ptr<eka2l1::drivers::graphics::gl_context> make_libretro_context(const eka2l1::drivers::window_system_info &) {
    return std::make_unique<eka2l1::libretro::gl_context_libretro>(state && state->is_gles, []() -> std::uintptr_t {
        return hw_render.get_current_framebuffer ? hw_render.get_current_framebuffer() : 0;
    });
}

static void context_reset() {
    if (!state || !state->symsys) {
        return;
    }

    if (state->graphics_driver) {
        // A new context after the old one was lost: the guest's GPU objects are gone with it.
        state->context_lost = true;
        return;
    }

    eka2l1::drivers::graphics::external_gl_context_factory = make_libretro_context;
    eka2l1::drivers::graphics::external_gl_proc_loader = gl_proc_loader;

    state->graphics_driver = eka2l1::drivers::create_graphics_driver(eka2l1::drivers::graphic_api::opengl,
        eka2l1::drivers::window_system_info{});

    if (!state->graphics_driver) {
        show_message("EKA2L1: could not create the OpenGL renderer");
        state->context_lost = true;
        return;
    }

    state->symsys->set_graphics_driver(state->graphics_driver.get());
    register_draw_callbacks();

    if (!state->os_thread.joinable()) {
        state->os_thread = std::thread(os_thread_func);
    }
}

// Stops the guest and frees the emulated system. The graphics driver is left alone: it can only
// be freed while the GL context is current (context_destroy).
static void teardown_system() {
    if (!state || !state->symsys) {
        return;
    }

    stop_emulation();

    for (auto &[scr, handle] : state->redraw_handles) {
        scr->remove_screen_redraw_callback(handle);
    }

    state->redraw_handles.clear();
    state->winserv = nullptr;

    state->conf.serialize(false);
    state->symsys.reset();

    state->audio_driver.reset();
    state->sensor_driver.reset();

    std::error_code ec;
    if (!state->previous_cwd.empty()) {
        fs::current_path(state->previous_cwd, ec);
    }
}

static void context_destroy() {
    if (!state) {
        return;
    }

    // The guest cannot keep running without its textures, and the system still points at the
    // driver, so the whole system goes before the driver does.
    const bool was_running = (state->symsys != nullptr);
    teardown_system();

    state->graphics_driver.reset();
    state->context_lost = true;

    if (!was_running) {
        // The game was already unloaded and only waited for this to free the driver.
        state.reset();
    }
}

static bool setup_hw_render() {
    std::memset(&hw_render, 0, sizeof(hw_render));

    hw_render.context_reset = context_reset;
    hw_render.context_destroy = context_destroy;
    hw_render.depth = true;
    hw_render.stencil = true;
    hw_render.bottom_left_origin = true;
    hw_render.cache_context = true;

#if EKA2L1_PLATFORM(ANDROID) || EKA2L1_PLATFORM(IOS)
    hw_render.context_type = RETRO_HW_CONTEXT_OPENGLES3;
    hw_render.version_major = 3;
    hw_render.version_minor = 0;
    state->is_gles = true;

    return environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render);
#else
    hw_render.context_type = RETRO_HW_CONTEXT_OPENGL_CORE;
    hw_render.version_major = 3;
    hw_render.version_minor = 3;
    state->is_gles = false;

    if (environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render)) {
        return true;
    }

    // The desktop shaders are GLSL 1.40, so a GLES3 context needs the GLES shader set instead.
    hw_render.context_type = RETRO_HW_CONTEXT_OPENGLES3;
    hw_render.version_major = 3;
    hw_render.version_minor = 0;
    state->is_gles = true;

    return environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render);
#endif
}

// ---------------------------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------------------------

static void send_key(const int code, const bool pressed) {
    if ((code == SYM_KEY_NONE) || !state->winserv) {
        return;
    }

    eka2l1::drivers::input_event evt;
    evt.type_ = eka2l1::drivers::input_event_type::key_raw;
    evt.key_.state_ = pressed ? eka2l1::drivers::key_state::pressed : eka2l1::drivers::key_state::released;
    evt.key_.code_ = code;
    state->winserv->queue_input_from_driver(evt);
}

static void send_touch(const int x, const int y, const eka2l1::drivers::mouse_action action) {
    if (!state->winserv) {
        return;
    }

    eka2l1::drivers::input_event evt;
    evt.type_ = eka2l1::drivers::input_event_type::touch;
    evt.mouse_.pos_x_ = x;
    evt.mouse_.pos_y_ = y;
    evt.mouse_.pos_z_ = 0;
    evt.mouse_.mouse_id = 0;
    evt.mouse_.button_ = eka2l1::drivers::mouse_button::mouse_button_left;
    evt.mouse_.action_ = action;
    evt.mouse_.raw_screen_pos_ = false;
    state->winserv->queue_input_from_driver(evt);
}

static void poll_input() {
    input_poll_cb();

    std::lock_guard<std::mutex> guard(state->input_lock);

    for (std::size_t i = 0; i < PAD_BUTTON_COUNT; i++) {
        const bool now = input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, PAD_BUTTONS[i].id) != 0;
        if (now != state->pad_held[i]) {
            state->pad_held[i] = now;
            send_key(state->key_map[i], now);
        }
    }

    // D-pad, with the left stick folded in
    static const unsigned DPAD_IDS[4] = { RETRO_DEVICE_ID_JOYPAD_UP, RETRO_DEVICE_ID_JOYPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_RIGHT };
    static const int DPAD_KEYS[4] = { SYM_KEY_UP, SYM_KEY_DOWN, SYM_KEY_LEFT, SYM_KEY_RIGHT };

    bool dpad[4];
    for (int i = 0; i < 4; i++) {
        dpad[i] = input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, DPAD_IDS[i]) != 0;
    }

    if (opt_analog_dpad) {
        constexpr int THRESHOLD = 0x4000;
        const int ax = input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
        const int ay = input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);

        dpad[0] |= (ay < -THRESHOLD);
        dpad[1] |= (ay > THRESHOLD);
        dpad[2] |= (ax < -THRESHOLD);
        dpad[3] |= (ax > THRESHOLD);
    }

    for (int i = 0; i < 4; i++) {
        if (dpad[i] != state->dpad_held[i]) {
            state->dpad_held[i] = dpad[i];
            send_key(DPAD_KEYS[i], dpad[i]);
        }
    }

    // Touch screen (S60v5 and later)
    if (opt_touch) {
        const bool down = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED) != 0;

        if (down || state->pointer_down) {
            const int px = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
            const int py = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);

            const int width = state->drawn_width.load();
            const int height = state->drawn_height.load();

            const int x = static_cast<int>((static_cast<std::int64_t>(px) + 0x7FFF) * width / 0xFFFE);
            const int y = static_cast<int>((static_cast<std::int64_t>(py) + 0x7FFF) * height / 0xFFFE);

            if (down && !state->pointer_down) {
                send_touch(x, y, eka2l1::drivers::mouse_action_press);
            } else if (down) {
                send_touch(x, y, eka2l1::drivers::mouse_action_repeat);
            } else {
                send_touch(x, y, eka2l1::drivers::mouse_action_release);
            }

            state->pointer_down = down;
        }
    }
}

static void RETRO_CALLCONV keyboard_event(bool down, unsigned keycode, uint32_t character, uint16_t key_modifiers) {
    if (!state || !state->winserv) {
        return;
    }

    int code = SYM_KEY_NONE;

    if (keycode >= RETROK_0 && keycode <= RETROK_9) {
        code = '0' + static_cast<int>(keycode - RETROK_0);
    } else if (keycode >= RETROK_KP0 && keycode <= RETROK_KP9) {
        code = '0' + static_cast<int>(keycode - RETROK_KP0);
    } else if (keycode == RETROK_KP_MULTIPLY || keycode == RETROK_ASTERISK) {
        code = SYM_KEY_STAR;
    } else if (keycode == RETROK_HASH) {
        code = SYM_KEY_HASH;
    } else if (keycode == RETROK_BACKSPACE) {
        code = SYM_KEY_CLEAR;
    } else if (keycode == RETROK_F1) {
        code = SYM_KEY_SOFT_LEFT;
    } else if (keycode == RETROK_F2) {
        code = SYM_KEY_SOFT_RIGHT;
    }

    if (code != SYM_KEY_NONE) {
        send_key(code, down);
    }
}

// ---------------------------------------------------------------------------------------------
// Core options
// ---------------------------------------------------------------------------------------------

static void set_core_options() {
    static std::vector<retro_core_option_definition> definitions;
    definitions.clear();

    auto make = [](const char *key, const char *desc, const char *info, std::initializer_list<std::pair<const char *, const char *>> values,
                    const char *default_value) {
        retro_core_option_definition def = {};
        def.key = key;
        def.desc = desc;
        def.info = info;

        std::size_t i = 0;
        for (const auto &[value, label] : values) {
            if (i >= RETRO_NUM_CORE_OPTION_VALUES_MAX - 1) {
                break;
            }

            def.values[i].value = value;
            def.values[i].label = label;
            i++;
        }

        def.values[i].value = nullptr;
        def.values[i].label = nullptr;
        def.default_value = default_value;
        return def;
    };

    definitions.push_back(make("eka2l1_device", "Device",
        "Phone firmware to boot. Auto picks an N-Gage (or S60v1/v2 phone) for N-Gage 1.0 cards, and an S60v3 phone for SIS and N-Gage 2.0 games. Numbers follow the install order.",
        { { "auto", "Auto" }, { "1", nullptr }, { "2", nullptr }, { "3", nullptr }, { "4", nullptr }, { "5", nullptr }, { "6", nullptr }, { "7", nullptr }, { "8", nullptr } },
        "auto"));

    definitions.push_back(make("eka2l1_resolution", "Internal Resolution",
        "Renders the phone screen at a multiple of its size. Applies on the next screen change.",
        { { "1x", "1x (native)" }, { "2x", nullptr }, { "3x", nullptr }, { "4x", nullptr } },
        "2x"));

    definitions.push_back(make("eka2l1_filter", "Screen Filtering",
        "Filter used when drawing the phone screen.",
        { { "nearest", "Nearest" }, { "linear", "Linear" } },
        "nearest"));

    definitions.push_back(make("eka2l1_frame_wait", "Frame Wait (ms)",
        "How long each frame waits for the game to finish drawing before showing the previous frame again.",
        { { "0", nullptr }, { "4", nullptr }, { "8", nullptr }, { "10", nullptr }, { "12", nullptr }, { "16", nullptr }, { "20", nullptr } },
        "10"));

    definitions.push_back(make("eka2l1_analog_dpad", "Left Stick as D-Pad",
        "Also move with the left analog stick.",
        { { "enabled", "Enabled" }, { "disabled", "Disabled" } },
        "enabled"));

    definitions.push_back(make("eka2l1_touch", "Touch Screen",
        "Send the pointer (touch or mouse) to touch screen phones.",
        { { "enabled", "Enabled" }, { "disabled", "Disabled" } },
        "enabled"));

    static std::vector<retro_core_option_value> key_values;

    for (const pad_button &button : PAD_BUTTONS) {
        retro_core_option_definition def = {};
        def.key = button.option_key;
        def.desc = button.description;
        def.info = "Phone key sent by this button.";

        std::size_t i = 0;
        for (const key_choice &choice : KEY_CHOICES) {
            if (i >= RETRO_NUM_CORE_OPTION_VALUES_MAX - 1) {
                break;
            }

            def.values[i].value = choice.value;
            def.values[i].label = nullptr;
            i++;
        }

        def.values[i].value = nullptr;
        def.default_value = button.default_value;
        definitions.push_back(def);
    }

    retro_core_option_definition terminator = {};
    definitions.push_back(terminator);

    unsigned version = 0;
    if (environ_cb(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION, &version) && (version >= 1)) {
        environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS, definitions.data());
        return;
    }

    // Old frontends: plain variables.
    static std::vector<std::string> legacy_strings;
    static std::vector<retro_variable> legacy;

    legacy_strings.clear();
    legacy.clear();
    legacy_strings.reserve(definitions.size());

    for (const auto &def : definitions) {
        if (!def.key) {
            break;
        }

        std::string text = std::string(def.desc) + "; " + def.default_value;
        for (std::size_t i = 0; def.values[i].value; i++) {
            if (std::strcmp(def.values[i].value, def.default_value) != 0) {
                text += "|";
                text += def.values[i].value;
            }
        }

        legacy_strings.push_back(text);
    }

    for (std::size_t i = 0; i < legacy_strings.size(); i++) {
        legacy.push_back({ definitions[i].key, legacy_strings[i].c_str() });
    }

    legacy.push_back({ nullptr, nullptr });
    environ_cb(RETRO_ENVIRONMENT_SET_VARIABLES, legacy.data());
}

// ---------------------------------------------------------------------------------------------
// libretro API
// ---------------------------------------------------------------------------------------------

RETRO_API void retro_set_environment(retro_environment_t cb) {
    environ_cb = cb;

    retro_log_callback logging;
    if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging)) {
        log_cb = logging.log;
    }

    set_core_options();

    static const retro_controller_description pads[] = {
        { "RetroPad", RETRO_DEVICE_JOYPAD },
    };

    static const retro_controller_info ports[] = {
        { pads, 1 },
        { nullptr, 0 },
    };

    environ_cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void *)ports);

    static const retro_input_descriptor descriptors[] = {
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "Up" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "Down" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Left" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "Key (A)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Key (B)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Key (X)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Key (Y)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "Key (L)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Key (R)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "Key (L2)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2, "Key (R2)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "Key (L3)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3, "Key (R3)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Key (Select)" },
        { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Key (Start)" },
        { 0, 0, 0, 0, nullptr },
    };

    environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, (void *)descriptors);
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) {
    video_cb = cb;
}

RETRO_API void retro_set_audio_sample(retro_audio_sample_t cb) {
    audio_cb = cb;
}

RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
    audio_batch_cb = cb;
}

RETRO_API void retro_set_input_poll(retro_input_poll_t cb) {
    input_poll_cb = cb;
}

RETRO_API void retro_set_input_state(retro_input_state_t cb) {
    input_state_cb = cb;
}

RETRO_API void retro_init(void) {
}

RETRO_API void retro_deinit(void) {
    if (state && state->graphics_driver) {
        // No context to free it in anymore.
        state->graphics_driver.release();
    }

    state.reset();
}

RETRO_API unsigned retro_api_version(void) {
    return RETRO_API_VERSION;
}

RETRO_API void retro_get_system_info(struct retro_system_info *info) {
    std::memset(info, 0, sizeof(*info));
    info->library_name = "EKA2L1";
#ifdef GIT_COMMIT_HASH
    info->library_version = GIT_COMMIT_HASH;
#else
    info->library_version = "git";
#endif
    info->valid_extensions = "zip|7z|app|sis|sisx|n-gage|eka2l1";
    info->need_fullpath = true;
    info->block_extract = true;
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info *info) {
    std::memset(info, 0, sizeof(*info));

    const int width = state ? state->fb_width.load() : 352;
    const int height = state ? state->fb_height.load() : 416;

    info->geometry.base_width = width;
    info->geometry.base_height = height;
    info->geometry.max_width = 2048;
    info->geometry.max_height = 2048;
    info->geometry.aspect_ratio = static_cast<float>(width) / static_cast<float>(height);

    info->timing.fps = 60.0;
    info->timing.sample_rate = static_cast<double>(eka2l1::libretro::audio_driver_libretro::OUTPUT_SAMPLE_RATE);
}

RETRO_API void retro_set_controller_port_device(unsigned port, unsigned device) {
}

RETRO_API void retro_reset(void) {
    // Rebooting the phone under a running game is not supported; the game keeps running.
    show_message("EKA2L1: reset is not supported, close the content to restart the game", 180);
}

static bool fail_load(const std::string &message) {
    show_message(message, 900);

    if (state) {
        if (state->symsys) {
            state->symsys.reset();
        }

        std::error_code ec;
        if (!state->previous_cwd.empty()) {
            fs::current_path(state->previous_cwd, ec);
        }
    }

    state.reset();
    return false;
}

RETRO_API bool retro_load_game(const struct retro_game_info *game) {
    if (!game || !game->path) {
        show_message("EKA2L1: load a game (.zip/.7z N-Gage card, .sis/.sisx, .n-gage or .eka2l1)");
        return false;
    }

    enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
    environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt);

    const char *system_dir = nullptr;
    if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_dir) || !system_dir) {
        show_message("EKA2L1: RetroArch did not give a system directory");
        return false;
    }

    state = std::make_unique<core_state>();
    std::memset(state->pad_held, 0, sizeof(state->pad_held));
    std::memset(state->dpad_held, 0, sizeof(state->dpad_held));

    read_options();

    std::error_code ec;
    const fs::path content_path = fs::absolute(fs::path(game->path), ec);

    state->base_dir = fs::path(system_dir) / "eka2l1";
    fs::create_directories(state->base_dir, ec);

    if (!fs::exists(state->base_dir / "resources", ec)) {
        return fail_load("EKA2L1: system/eka2l1/resources is missing. Copy the core's system files into RetroArch's system folder.");
    }

    // EKA2L1 resolves its data (resources/, patch/, compat/, data/) from the working directory.
    state->previous_cwd = fs::current_path(ec);
    fs::current_path(state->base_dir, ec);

    if (ec) {
        return fail_load("EKA2L1: cannot enter " + state->base_dir.string());
    }

    eka2l1::log::setup_log(nullptr);

    state->conf.deserialize();
    if (eka2l1::log::filterings) {
        eka2l1::log::filterings->parse_filter_string(state->conf.log_filter);
    }

    read_options();

    state->app_settings = std::make_unique<eka2l1::config::app_settings>(&state->conf);

    eka2l1::system_create_components comp;
    comp.audio_ = nullptr;
    comp.graphics_ = nullptr;
    comp.conf_ = &state->conf;
    comp.settings_ = state->app_settings.get();

    state->symsys = std::make_unique<eka2l1::system>(comp);
    state->symsys->startup();

    install_firmware_folder();

    const content_kind kind = classify_content(content_path);
    if (kind == content_kind::unknown) {
        return fail_load("EKA2L1: unsupported file type");
    }

    launch_file_info launch_info;
    if (kind == content_kind::launcher_file) {
        launch_info = parse_launch_file(content_path);
    }

    const int device_index = pick_device(kind, launch_info.device);
    if (device_index < 0) {
        return fail_load("EKA2L1: no phone firmware installed. Put an N-Gage ROM (and RPKG for S60v3 phones) in system/eka2l1/firmware.");
    }

    if (!boot_device(device_index)) {
        return fail_load("EKA2L1: could not boot the selected device");
    }

    import_licenses();

    std::optional<eka2l1::apa_app_registry> registry;

    switch (kind) {
    case content_kind::ngage1_card:
        registry = prepare_ngage1_card(content_path);
        break;

    case content_kind::sis_package:
    case content_kind::ngage2_file:
    case content_kind::launcher_file: {
        std::optional<std::uint32_t> uid;

        if (kind == content_kind::sis_package) {
            uid = prepare_sis(content_path);
        } else if (kind == content_kind::ngage2_file) {
            uid = prepare_ngage2_file(content_path);
        } else {
            uid = resolve_launch_file(launch_info);
        }

        if (uid.has_value()) {
            eka2l1::applist_server *alserv = get_applist_server();
            eka2l1::apa_app_registry *reg = alserv ? alserv->get_registration(uid.value()) : nullptr;

            if (reg) {
                registry = *reg;
            }
        }

        break;
    }

    default:
        break;
    }

    if (!registry.has_value()) {
        return fail_load("EKA2L1: nothing to launch from this content");
    }

    if (!launch_registry(registry.value())) {
        return fail_load("EKA2L1: launching the game failed");
    }

    core_log(RETRO_LOG_INFO, "Launched %s", eka2l1::common::ucs2_to_utf8(registry->mandatory_info.long_caption.to_std_string(nullptr)).c_str());

    state->conf.serialize(false);

    update_geometry(false);

    if (!setup_hw_render()) {
        return fail_load("EKA2L1: this RetroArch video driver has no OpenGL/GLES3 support. Set the video driver to \"gl\" or \"glcore\".");
    }

    // The core runs its GL commands only inside retro_run, on its own context.
    environ_cb(RETRO_ENVIRONMENT_SET_HW_SHARED_CONTEXT, nullptr);

    retro_keyboard_callback keyboard = { keyboard_event };
    environ_cb(RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK, &keyboard);

    return true;
}

RETRO_API bool retro_load_game_special(unsigned game_type, const struct retro_game_info *info, size_t num_info) {
    return false;
}

RETRO_API void retro_unload_game(void) {
    if (!state) {
        return;
    }

    teardown_system();

    // The graphics driver stays until context_destroy (its GL objects need the context).
    if (!state->graphics_driver) {
        state.reset();
    }
}

RETRO_API void retro_run(void) {
    if (!state) {
        return;
    }

    bool updated = false;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated) {
        read_options();
    }

    if ((state->app_exited || state->context_lost) && !state->shutdown_requested) {
        if (state->context_lost) {
            show_message("EKA2L1: the video context was lost, closing the game");
        }

        state->shutdown_requested = true;
        environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
    }

    poll_input();
    update_geometry(false);

    bool presented = false;

    if (state->graphics_driver && !state->context_lost) {
        auto *ogl = static_cast<eka2l1::drivers::ogl_graphics_driver *>(state->graphics_driver.get());
        presented = ogl->run_pending(static_cast<std::uint64_t>(opt_frame_wait_ms) * 1000);
    }

    if (presented) {
        video_cb(RETRO_HW_FRAME_BUFFER_VALID, state->drawn_width.load(), state->drawn_height.load(), 0);
    } else {
        video_cb(nullptr, state->drawn_width.load(), state->drawn_height.load(), 0);
    }

    // One frame of audio at 60 Hz.
    static std::vector<std::int16_t> audio_buffer;
    constexpr std::size_t FRAMES = eka2l1::libretro::audio_driver_libretro::OUTPUT_SAMPLE_RATE / 60;
    audio_buffer.resize(FRAMES * 2);

    if (state->audio_driver) {
        state->audio_driver->render(audio_buffer.data(), FRAMES);
    } else {
        std::fill(audio_buffer.begin(), audio_buffer.end(), 0);
    }

    audio_batch_cb(audio_buffer.data(), FRAMES);
}

RETRO_API size_t retro_serialize_size(void) {
    return 0;
}

RETRO_API bool retro_serialize(void *data, size_t size) {
    return false;
}

RETRO_API bool retro_unserialize(const void *data, size_t size) {
    return false;
}

RETRO_API void retro_cheat_reset(void) {
}

RETRO_API void retro_cheat_set(unsigned index, bool enabled, const char *code) {
}

RETRO_API unsigned retro_get_region(void) {
    return RETRO_REGION_NTSC;
}

RETRO_API void *retro_get_memory_data(unsigned id) {
    return nullptr;
}

RETRO_API size_t retro_get_memory_size(unsigned id) {
    return 0;
}
