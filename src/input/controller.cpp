// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <utility>

#include <SDL3/SDL.h>

#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/system/userservice.h"
#include "core/user_settings.h"
#include "input/controller.h"
#include "input/glyph_manager.h"

namespace {
std::mutex s_sdl_pads_mutex;
std::array<SDL_Gamepad*, 4> s_sdl_pads{nullptr, nullptr, nullptr, nullptr};
} // namespace

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xinput.h>

typedef DWORD(WINAPI* PFN_XInputGetState)(DWORD dwUserIndex, XINPUT_STATE* pState);
static PFN_XInputGetState s_pfnXInputGetState = nullptr;
static std::once_flag s_xinput_once;
// Track XInput slot presence so empty slots are never polled on every frame (polling
// disconnected XInput slots on Windows stalls the HID stack and drops frames on keyboard play).
static std::array<std::atomic<bool>, 4> s_xinput_slot_maybe_present{true, true, true, true};

static void InitXInput() {
    std::call_once(s_xinput_once, []() {
        const char* loaded_dll = nullptr;
        HMODULE h = LoadLibraryA("xinput1_4.dll");
        if (h) {
            loaded_dll = "xinput1_4.dll";
        } else if ((h = LoadLibraryA("xinput1_3.dll")) != nullptr) {
            loaded_dll = "xinput1_3.dll";
        } else if ((h = LoadLibraryA("xinput9_1_0.dll")) != nullptr) {
            loaded_dll = "xinput9_1_0.dll";
        }
        if (h) {
            s_pfnXInputGetState =
                reinterpret_cast<PFN_XInputGetState>(GetProcAddress(h, "XInputGetState"));
            LOG_INFO(Input, "[ControllerDirect] Loaded {} (XInputGetState={})", loaded_dll,
                     s_pfnXInputGetState != nullptr);
        } else {
            LOG_WARNING(Input, "[ControllerDirect] Failed to load any XInput DLL");
        }
    });
}
#endif

namespace Input {

using Libraries::Pad::OrbisPadButtonDataOffset;

namespace {

void CalculateOrientation(const Libraries::Pad::OrbisFVector3& angular_velocity, float delta_time,
                          const Libraries::Pad::OrbisFQuaternion& last_orientation,
                          Libraries::Pad::OrbisFQuaternion& orientation) {
    if (delta_time > 1.0f) {
        orientation = last_orientation;
        return;
    }
    Libraries::Pad::OrbisFQuaternion q = last_orientation;
    const Libraries::Pad::OrbisFQuaternion omega = {angular_velocity.x, angular_velocity.y,
                                                    angular_velocity.z, 0.0f};

    const Libraries::Pad::OrbisFQuaternion q_omega = {
        q.w * omega.x + q.x * omega.w + q.y * omega.z - q.z * omega.y,
        q.w * omega.y + q.y * omega.w + q.z * omega.x - q.x * omega.z,
        q.w * omega.z + q.z * omega.w + q.x * omega.y - q.y * omega.x,
        q.w * omega.w - q.x * omega.x - q.y * omega.y - q.z * omega.z};

    const Libraries::Pad::OrbisFQuaternion q_dot = {0.5f * q_omega.x, 0.5f * q_omega.y,
                                                    0.5f * q_omega.z, 0.5f * q_omega.w};

    q.x += q_dot.x * delta_time;
    q.y += q_dot.y * delta_time;
    q.z += q_dot.z * delta_time;
    q.w += q_dot.w * delta_time;

    const float norm = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    q.x /= norm;
    q.y /= norm;
    q.z /= norm;
    q.w /= norm;
    orientation = q;
}

} // namespace

GameController::GameController() : m_states_queue(64) {}

State GameController::ReadState() {
    std::lock_guard lock{m_state_mutex};
    return m_state;
}

int GameController::ReadStates(State* states, int states_num) {
    std::lock_guard lock{m_state_mutex};
    if (states_num <= 0) {
        return 0;
    }

    if (!m_state.connected) {
        states[0] = m_state;
        return 1;
    }

    if (states_num == 1) {
        // Retained history can make a later multi-sample read return up to 64 stale reports, so
        // mixed single- and multi-sample reads require dedicated tests.
        states[0] = m_state;
        return 1;
    }

    int read_count = 0;
    while (read_count < states_num) {
        auto state = m_states_queue.Pop();
        if (!state) {
            break;
        }
        states[read_count++] = std::move(*state);
    }
    if (read_count == 0) {
        states[0] = m_state;
        return 1;
    }
    return read_count;
}

void GameController::Button(OrbisPadButtonDataOffset button, bool is_pressed) {
    std::lock_guard lock{m_state_mutex};
    m_state.OnButton(button, is_pressed);
    PushStateLocked();
}

void GameController::Axis(Input::Axis axis, int value, bool smooth) {
    std::lock_guard lock{m_state_mutex};
    const u64 timestamp = Libraries::Kernel::sceKernelGetProcessTime();
    m_state.OnAxis(axis, value, timestamp, smooth);
    PushStateLocked(timestamp);
}

void GameController::UpdateGyro(const float gyro[3]) {
    std::lock_guard lock{m_state_mutex};
    std::memcpy(gyro_buf, gyro, sizeof(gyro_buf));
}

void GameController::UpdateAcceleration(const float acceleration[3]) {
    std::lock_guard lock{m_state_mutex};
    std::memcpy(accel_buf, acceleration, sizeof(accel_buf));
}

void GameController::PollDirectHardware() {
#ifdef _WIN32
    InitXInput();
#endif

    const int xslot = (user_id >= 1000 && user_id < 1004) ? (user_id - 1000) : 0;
    const bool is_primary_player = (xslot == 0);

    bool have_input = false;
    u32 buttons = 0;
    s32 lx = 128, ly = 128, rx = 128, ry = 128;
    s32 l2_val = 0, r2_val = 0;
    bool is_touchpad = false;
    bool strong_input = false;

    constexpr int kStickDeadzone = 5500;
    constexpr int kStrongStickThreshold = 16000;
    int best_l_mag2 = 0;
    int best_r_mag2 = 0;

    auto map_stick_x = [](int val) -> s32 {
        int v = static_cast<int>(std::round(((float)val + 32768.0f) * 255.0f / 65535.0f));
        return std::clamp(v, 0, 255);
    };
    auto map_stick_y_xinput = [](int val) -> s32 {
        int v = static_cast<int>(std::round((32767.0f - (float)val) * 255.0f / 65535.0f));
        return std::clamp(v, 0, 255);
    };
    auto map_stick_y_sdl = [](int val) -> s32 {
        int v = static_cast<int>(std::round(((float)val + 32768.0f) * 255.0f / 65535.0f));
        return std::clamp(v, 0, 255);
    };

#ifdef _WIN32
    if (s_pfnXInputGetState) {
        // For Player 1, scan all 4 XInput slots (0..3) and merge active input.
        // Steam Input / Steam Virtual Gamepad frequently places the live Xbox controller
        // on XInput slot 1..3 while slot 0 is empty or muted.
        const int slot_begin = is_primary_player ? 0 : xslot;
        const int slot_end = is_primary_player ? 4 : (xslot + 1);
        for (int s = slot_begin; s < slot_end; ++s) {
            if (!s_xinput_slot_maybe_present[s].load(std::memory_order_acquire)) {
                continue;
            }
            XINPUT_STATE xstate{};
            const DWORD xres = s_pfnXInputGetState(static_cast<DWORD>(s), &xstate);
            if (xres != ERROR_SUCCESS) {
                if (xres == ERROR_DEVICE_NOT_CONNECTED) {
                    s_xinput_slot_maybe_present[s].store(false, std::memory_order_release);
                }
                continue;
            }
            have_input = true;
            const WORD w = xstate.Gamepad.wButtons;
            if (w & XINPUT_GAMEPAD_DPAD_UP) buttons |= std::to_underlying(OrbisPadButtonDataOffset::Up);
            if (w & XINPUT_GAMEPAD_DPAD_DOWN) buttons |= std::to_underlying(OrbisPadButtonDataOffset::Down);
            if (w & XINPUT_GAMEPAD_DPAD_LEFT) buttons |= std::to_underlying(OrbisPadButtonDataOffset::Left);
            if (w & XINPUT_GAMEPAD_DPAD_RIGHT) buttons |= std::to_underlying(OrbisPadButtonDataOffset::Right);

            if (w & XINPUT_GAMEPAD_A) buttons |= std::to_underlying(OrbisPadButtonDataOffset::Cross);
            if (w & XINPUT_GAMEPAD_B) buttons |= std::to_underlying(OrbisPadButtonDataOffset::Circle);
            if (w & XINPUT_GAMEPAD_X) buttons |= std::to_underlying(OrbisPadButtonDataOffset::Square);
            if (w & XINPUT_GAMEPAD_Y) buttons |= std::to_underlying(OrbisPadButtonDataOffset::Triangle);

            if (w & XINPUT_GAMEPAD_LEFT_SHOULDER) buttons |= std::to_underlying(OrbisPadButtonDataOffset::L1);
            if (w & XINPUT_GAMEPAD_RIGHT_SHOULDER) buttons |= std::to_underlying(OrbisPadButtonDataOffset::R1);
            if (w & XINPUT_GAMEPAD_LEFT_THUMB) buttons |= std::to_underlying(OrbisPadButtonDataOffset::L3);
            if (w & XINPUT_GAMEPAD_RIGHT_THUMB) buttons |= std::to_underlying(OrbisPadButtonDataOffset::R3);
            if (w & XINPUT_GAMEPAD_START) buttons |= std::to_underlying(OrbisPadButtonDataOffset::Options);

            // Map Xbox Back / View / Select to PS4 TouchPad click
            if (w & XINPUT_GAMEPAD_BACK) {
                buttons |= std::to_underlying(OrbisPadButtonDataOffset::TouchPad);
                is_touchpad = true;
            }

            const s32 slot_l2 = xstate.Gamepad.bLeftTrigger;
            const s32 slot_r2 = xstate.Gamepad.bRightTrigger;
            if (slot_l2 > 30) buttons |= std::to_underlying(OrbisPadButtonDataOffset::L2);
            if (slot_r2 > 30) buttons |= std::to_underlying(OrbisPadButtonDataOffset::R2);
            l2_val = std::max(l2_val, slot_l2);
            r2_val = std::max(r2_val, slot_r2);

            const int slx = xstate.Gamepad.sThumbLX;
            const int sly = xstate.Gamepad.sThumbLY;
            if (std::abs(slx) > kStickDeadzone || std::abs(sly) > kStickDeadzone) {
                const int mag2 = (slx / 64) * (slx / 64) + (sly / 64) * (sly / 64);
                if (mag2 > best_l_mag2) {
                    best_l_mag2 = mag2;
                    lx = map_stick_x(slx);
                    ly = map_stick_y_xinput(sly);
                }
                if (std::abs(slx) > kStrongStickThreshold || std::abs(sly) > kStrongStickThreshold) {
                    strong_input = true;
                }
            }

            const int srx = xstate.Gamepad.sThumbRX;
            const int sry = xstate.Gamepad.sThumbRY;
            if (std::abs(srx) > kStickDeadzone || std::abs(sry) > kStickDeadzone) {
                const int mag2 = (srx / 64) * (srx / 64) + (sry / 64) * (sry / 64);
                if (mag2 > best_r_mag2) {
                    best_r_mag2 = mag2;
                    rx = map_stick_x(srx);
                    ry = map_stick_y_xinput(sry);
                }
                if (std::abs(srx) > kStrongStickThreshold || std::abs(sry) > kStrongStickThreshold) {
                    strong_input = true;
                }
            }
        }
    }
#endif

    // Read cached SDL3 gamepad state safely WITHOUT calling SDL_UpdateGamepads() on the
    // guest thread (WindowSDL::WaitEvent pumps SDL events/gamepads on the main thread).
    // For Player 1, poll all connected SDL slots (0..3) so a Steam Virtual Gamepad opened
    // in slot 1..3 alongside a muted physical controller in slot 0 still drives Player 1.
    {
        std::lock_guard sdl_lock{s_sdl_pads_mutex};
        const int sdl_begin = is_primary_player ? 0 : xslot;
        const int sdl_end = is_primary_player ? 4 : (xslot + 1);
        for (int s = sdl_begin; s < sdl_end; ++s) {
            SDL_Gamepad* pad = s_sdl_pads[s];
            if (!pad || !SDL_GamepadConnected(pad)) {
                continue;
            }
            have_input = true;
            u32 sdl_buttons = 0;
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_UP)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::Up);
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::Down);
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::Left);
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::Right);

            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_SOUTH)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::Cross);
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_EAST)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::Circle);
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_WEST)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::Square);
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_NORTH)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::Triangle);

            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::L1);
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::R1);
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_STICK)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::L3);
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::R3);
            if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START)) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::Options);

            const bool sdl_touchpad = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_TOUCHPAD);
            const bool sdl_back = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK);
            const bool sdl_misc1 = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_MISC1);
            if (sdl_touchpad || sdl_back || sdl_misc1) {
                sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::TouchPad);
                is_touchpad = true;
            }

            const Sint16 sdl_l2_raw = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
            const Sint16 sdl_r2_raw = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
            if (sdl_l2_raw > 8000) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::L2);
            if (sdl_r2_raw > 8000) sdl_buttons |= std::to_underlying(OrbisPadButtonDataOffset::R2);

            buttons |= sdl_buttons;

            auto map_trigger = [](Sint16 val) -> s32 {
                int v = static_cast<int>(std::round((float)val * 255.0f / 32767.0f));
                return std::clamp(v, 0, 255);
            };
            l2_val = std::max(l2_val, map_trigger(sdl_l2_raw));
            r2_val = std::max(r2_val, map_trigger(sdl_r2_raw));

            const int sdl_lx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
            const int sdl_ly = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
            const int sdl_rx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
            const int sdl_ry = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY);

            if (std::abs(sdl_lx) > kStickDeadzone || std::abs(sdl_ly) > kStickDeadzone) {
                const int mag2 = (sdl_lx / 64) * (sdl_lx / 64) + (sdl_ly / 64) * (sdl_ly / 64);
                if (mag2 > best_l_mag2) {
                    best_l_mag2 = mag2;
                    lx = map_stick_x(sdl_lx);
                    ly = map_stick_y_sdl(sdl_ly);
                }
                if (std::abs(sdl_lx) > kStrongStickThreshold || std::abs(sdl_ly) > kStrongStickThreshold) {
                    strong_input = true;
                }
            }
            if (std::abs(sdl_rx) > kStickDeadzone || std::abs(sdl_ry) > kStickDeadzone) {
                const int mag2 = (sdl_rx / 64) * (sdl_rx / 64) + (sdl_ry / 64) * (sdl_ry / 64);
                if (mag2 > best_r_mag2) {
                    best_r_mag2 = mag2;
                    rx = map_stick_x(sdl_rx);
                    ry = map_stick_y_sdl(sdl_ry);
                }
                if (std::abs(sdl_rx) > kStrongStickThreshold || std::abs(sdl_ry) > kStrongStickThreshold) {
                    strong_input = true;
                }
            }
        }
    }

    if (!have_input) {
        return;
    }

    const bool hw_has_activity = (buttons != 0) || (l2_val > 30) || (r2_val > 30) ||
                                 (lx != 128) || (ly != 128) || (rx != 128) || (ry != 128) ||
                                 is_touchpad;

    if (buttons != 0 || l2_val > 30 || r2_val > 30 || is_touchpad || strong_input) {
        Input::GlyphManager::Instance().NotifyControllerInput(true);
    }

    std::lock_guard lock{m_state_mutex};
    m_state.connected = true;
    if (m_state.connected_count == 0) {
        m_state.connected_count = 1;
    }

    // Only write hardware state when the controller has active input, OR once when
    // transitioning from active -> neutral. Leaving m_state untouched while hardware
    // is idle prevents wiping out Keyboard & Mouse or SDL event-driven input!
    if (!hw_has_activity) {
        if (!m_hw_driving) {
            return;
        }
        m_hw_driving = false;
    } else {
        m_hw_driving = true;
    }

    m_state.buttonsState = static_cast<OrbisPadButtonDataOffset>(buttons);
    m_state.axes[std::to_underlying(Axis::LeftX)] = lx;
    m_state.axes[std::to_underlying(Axis::LeftY)] = ly;
    m_state.axes[std::to_underlying(Axis::RightX)] = rx;
    m_state.axes[std::to_underlying(Axis::RightY)] = ry;
    m_state.axes[std::to_underlying(Axis::TriggerLeft)] = l2_val;
    m_state.axes[std::to_underlying(Axis::TriggerRight)] = r2_val;

    m_state.touchpad[0].state = is_touchpad;
    if (is_touchpad) {
        m_state.touchpad[0].ID = 1;
        m_state.touchpad[0].x = 960;
        m_state.touchpad[0].y = 471;
    }

    const u64 timestamp = Libraries::Kernel::sceKernelGetProcessTime();
    m_state.time = timestamp;
    PushStateLocked(timestamp);

    static u32 s_last_buttons = 0;
    if (buttons != s_last_buttons) {
        if (buttons != 0) {
            LOG_INFO(Input, "[ControllerDirect] Buttons pressed: 0x{:08X}", buttons);
        }
        s_last_buttons = buttons;
    }
}

void GameController::PollState() {
    std::lock_guard lock{m_state_mutex};
    PushStateLocked();
}

void GameController::ResetOrientation() {
    std::lock_guard lock{m_state_mutex};
    m_state.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    m_last_orientation_update = 0;
    PushStateLocked();
}

void GameController::SetTouchpadState(int touch_index, bool touch_down, float x, float y) {
    if (touch_index < 0 || touch_index >= 2) {
        return;
    }

    std::lock_guard lock{m_state_mutex};
    const u64 timestamp = Libraries::Kernel::sceKernelGetProcessTime();
    const bool was_pressed = m_state.touchpad[0].state || m_state.touchpad[1].state;
    auto& touch = m_state.touchpad[touch_index];
    if (touch_down && !touch.state) {
        touch.ID = m_next_touch_id;
        m_next_touch_id = m_next_touch_id == 127 ? 1 : m_next_touch_id + 1;
    }
    m_state.OnTouchpad(touch_index, touch_down, x, y);
    const bool is_pressed = m_state.touchpad[0].state || m_state.touchpad[1].state;
    if (!was_pressed && is_pressed) {
        m_touch_down_timestamp = timestamp;
    } else if (was_pressed && !is_pressed) {
        m_touch_down_timestamp = 0;
    }
    PushStateLocked(timestamp);
}

void GameController::ConnectController(SDL_Gamepad* pad) {
    std::lock_guard lock{m_state_mutex};
    m_sdl_gamepad = pad;
    if (override_colour) {
        SetLightBarRGB({});
    }
    m_states_queue.Clear();
    if (!m_state.connected) {
        ++m_state.connected_count;
        if (m_state.connected_count == 0) {
            m_state.connected_count = 1;
        }
    }
    m_state.connected = true;
    m_last_orientation_update = 0;
    PushStateLocked();
}

void GameController::DisconnectController() {
    std::lock_guard lock{m_state_mutex};
    m_states_queue.Clear();
    m_sdl_gamepad = nullptr;
    m_hw_driving = false;

    const u8 connected_count = m_state.connected_count;
    m_state = {};
    m_state.connected_count = connected_count;
    std::fill(gyro_buf, gyro_buf + 3, 0.0f);
    std::fill(accel_buf, accel_buf + 3, 0.0f);
    accel_buf[1] = 9.81f;
    m_next_touch_id = 1;
    m_touch_down_timestamp = 0;
    m_state.connected = false;
    m_last_orientation_update = 0;
    PushStateLocked();
}

void GameController::UpdateOrientationLocked(u64 timestamp) {
    if (m_last_orientation_update == 0 || timestamp <= m_last_orientation_update) {
        m_last_orientation_update = timestamp;
        return;
    }
    const float delta_time =
        static_cast<float>(timestamp - m_last_orientation_update) / 1'000'000.f;
    Libraries::Pad::OrbisFQuaternion orientation{};
    CalculateOrientation(m_state.angularVelocity, delta_time, m_state.orientation, orientation);
    m_state.orientation = orientation;
    m_last_orientation_update = timestamp;
}

void GameController::PushStateLocked(u64 timestamp) {
    if (timestamp == 0) {
        timestamp = Libraries::Kernel::sceKernelGetProcessTime();
    }
    m_state.UpdateAxisSmoothing(timestamp);
    m_state.OnGyro(gyro_buf);
    m_state.OnAccel(accel_buf);
    UpdateOrientationLocked(timestamp);
    m_state.time = timestamp;
    m_state.touch_time_since_held_down =
        m_touch_down_timestamp == 0 ? 0 : timestamp - m_touch_down_timestamp;
    m_states_queue.Push(m_state);
}

void GameController::SetLightBarRGB(u8 const r, u8 const g, u8 const b) {
    std::lock_guard sdl_lock{s_sdl_pads_mutex};
    if (override_colour.has_value()) {
        if (m_sdl_gamepad) {
            SDL_SetGamepadLED(m_sdl_gamepad, override_colour->r, override_colour->g,
                              override_colour->b);
        }
        return;
    }
    colour = {r, g, b};
    if (m_sdl_gamepad != nullptr) {
        SDL_SetGamepadLED(m_sdl_gamepad, r, g, b);
    }
}

void GameController::SetLightBarRGB(Colour const c) {
    SetLightBarRGB(c.r, c.g, c.b);
}

Colour GameController::GetLightBarRGB() {
    return colour;
}

void GameController::PollLightColour() {
    std::lock_guard sdl_lock{s_sdl_pads_mutex};
    if (m_sdl_gamepad != nullptr) {
        SDL_SetGamepadLED(m_sdl_gamepad, colour.r, colour.g, colour.b);
    }
}

void GameControllers::ResetLightbarColors() {
    for (auto& c : controllers) {
        auto const* u = UserManagement.GetUserByID(c->user_id);
        if (!u || !c->m_sdl_gamepad) {
            continue;
        }
        auto const i = u->user_color - 1;
        if (i < 0 || i > 3) {
            continue;
        }
        auto const& col = g_user_colours[i];
        c->override_colour = std::nullopt;
        c->SetLightBarRGB(col);
    }
}

bool GameController::SetVibration(u8 smallMotor, u8 largeMotor) {
    std::lock_guard sdl_lock{s_sdl_pads_mutex};
    if (m_sdl_gamepad != nullptr) {
        return SDL_RumbleGamepad(m_sdl_gamepad, (smallMotor / 255.0f) * 0xFFFF,
                                 (largeMotor / 255.0f) * 0xFFFF, -1);
    }
    return true;
}

static bool is_first_check = true;

void NotifyControllerHardwareChanged() noexcept {
    for (auto& present : s_xinput_slot_maybe_present) {
        present.store(true, std::memory_order_release);
    }
}

void GameControllers::TryOpenSDLControllers() {
    using namespace Libraries::UserService;
    if (!SDL_IsMainThread()) {
        if (!m_open_queued.exchange(true, std::memory_order_acq_rel)) {
            const bool queued = SDL_RunOnMainThread(
                [](void* userdata) {
                    auto* self = static_cast<GameControllers*>(userdata);
                    self->TryOpenSDLControllers();
                    self->m_open_queued.store(false, std::memory_order_release);
                },
                this, false);
            if (!queued) {
                m_open_queued.store(false, std::memory_order_release);
            }
        }
        return;
    }

    SDL_InitSubSystem(SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "1");

    int controller_count = 0;
    SDL_JoystickID* new_joysticks = SDL_GetGamepads(&controller_count);
    static int s_last_logged_count = -1;
    if (controller_count != s_last_logged_count) {
        LOG_INFO(Input, "{} controllers are currently connected", controller_count);
        s_last_logged_count = controller_count;
    }

    std::unordered_set<SDL_JoystickID> assigned_ids;
    std::array<bool, 4> slot_taken{false, false, false, false};

    for (int i = 0; i < 4; i++) {
        SDL_Gamepad* pad = controllers[i]->m_sdl_gamepad;
        if (pad) {
            SDL_JoystickID id = SDL_GetGamepadID(pad);
            bool still_connected = false;
            if (new_joysticks != nullptr) {
                for (int j = 0; j < controller_count; j++) {
                    if (new_joysticks[j] == id) {
                        still_connected = true;
                        assigned_ids.insert(id);
                        slot_taken[i] = true;
                        break;
                    }
                }
            }
            if (!still_connected) {
                if (!SDL_GamepadConnected(pad)) {
                    LOG_INFO(Input, "Gamepad in slot {} disconnected", i);
                    controllers[i]->DisconnectController();
                    controllers[i]->user_id = -1;
                    {
                        std::lock_guard sdl_lock{s_sdl_pads_mutex};
                        s_sdl_pads[i] = nullptr;
                    }
                    SDL_CloseGamepad(pad);
                    slot_taken[i] = false;
                } else {
                    assigned_ids.insert(id);
                    slot_taken[i] = true;
                }
            }
        }
    }

    if (new_joysticks != nullptr) {
        for (int j = 0; j < controller_count; j++) {
            SDL_JoystickID id = new_joysticks[j];
            if (assigned_ids.contains(id))
                continue;

            SDL_Gamepad* pad = SDL_OpenGamepad(id);
            if (!pad) {
                LOG_ERROR(Input, "Failed to open gamepad handle {}", id);
                continue;
            }

            bool assigned = false;
            for (int i = 0; i < 4; i++) {
                if (!slot_taken[i]) {
                    auto u = UserManagement.GetUserByPlayerIndex(i + 1);
                    s32 uid = u ? u->user_id : (1000 + i);
                    auto* c = controllers[i].get();
                    const char* pad_name = SDL_GetGamepadName(pad);
                    SDL_GamepadType pad_type = SDL_GetGamepadType(pad);
                    LOG_INFO(Input, "[Input] Gamepad registered for slot {} (Player {}): '{}', Type={}, Handle={}",
                             i, i + 1, pad_name ? pad_name : "Unknown", (int)pad_type, SDL_GetGamepadID(pad));
                    slot_taken[i] = true;
                    c->user_id = uid;
                    if (u) {
                        UserManagement.LoginUser(u, i + 1);
                    }
                    c->ConnectController(pad);
                    {
                        std::lock_guard sdl_lock{s_sdl_pads_mutex};
                        s_sdl_pads[i] = pad;
                    }
                    if (i == 0) {
                        Input::GlyphManager::Instance().NotifyGamepadConnected(pad);
                    }
                    assigned_ids.insert(id);
                    assigned = true;

                    if (EmulatorSettings.IsMotionControlsEnabled()) {
                        if (SDL_SetGamepadSensorEnabled(c->m_sdl_gamepad, SDL_SENSOR_GYRO, true)) {
                            const float poll_rate =
                                SDL_GetGamepadSensorDataRate(c->m_sdl_gamepad, SDL_SENSOR_GYRO);
                            LOG_INFO(Input, "Gyro initialized, poll rate: {}", poll_rate);
                        }
                        if (SDL_SetGamepadSensorEnabled(c->m_sdl_gamepad, SDL_SENSOR_ACCEL, true)) {
                            const float poll_rate =
                                SDL_GetGamepadSensorDataRate(c->m_sdl_gamepad, SDL_SENSOR_ACCEL);
                            LOG_INFO(Input, "Accel initialized, poll rate: {}", poll_rate);
                        }
                    }
                    break;
                }
            }
            if (!assigned) {
                SDL_CloseGamepad(pad);
            }
        }
    }

    if (controllers[0]->user_id == -1 ||
        controllers[0]->user_id == Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID) {
        auto u = UserManagement.GetUserByPlayerIndex(1);
        controllers[0]->user_id = u ? u->user_id : 1000;
        if (!controllers[0]->m_state.connected) {
            controllers[0]->ConnectController(controllers[0]->m_sdl_gamepad);
        }
        if (u) {
            UserManagement.LoginUser(u, 1);
        }
    }

    if (new_joysticks) {
        SDL_free(new_joysticks);
        new_joysticks = nullptr;
    }
}

u8 GameControllers::GetGamepadIndexFromJoystickId(SDL_JoystickID id) {
    auto g = SDL_GetGamepadFromID(id);
    if (!g) {
        return 0;
    }
    for (int i = 0; i < 5; i++) {
        if (controllers[i]->m_sdl_gamepad == g) {
            return i;
        }
    }
    return 0;
}

std::optional<u8> GameControllers::GetControllerIndexFromUserID(s32 user_id) {
    auto const u = UserManagement.GetUserByID(user_id);
    if (!u) {
        return std::nullopt;
    }
    return u->player_index - 1;
}

std::optional<u8> GameControllers::GetControllerIndexFromControllerID(s32 controller_id) {
    if (controller_id < 1 || controller_id > 5) {
        return std::nullopt;
    }
    return controller_id - 1;
}

} // namespace Input
