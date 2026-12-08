// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <bit>
#include <SDL.h>
#include "sdl_joystick.h"

namespace InputCommon::SDL {

SDLJoystick::SDLJoystick(std::string guid_, int port_, SDL_Joystick* joystick,
                         SDL_GameController* game_controller)
    : guid{std::move(guid_)}, port{port_}, sdl_joystick{joystick, &SDL_JoystickClose},
      sdl_controller{game_controller, &SDL_GameControllerClose} {
    CreateControllerButtonMap();
    CalibrateJoystickAxes();
    EnableMotion();
}

void SDLJoystick::CalibrateJoystickAxes() {
    if (!sdl_joystick)
        return;
    const int num_axes = SDL_JoystickNumAxes(sdl_joystick.get());
    for (int axis = 0; axis < num_axes; ++axis) {
        // assume the joystick is approximately centered at start.
        // maybe not a great assumption but the best we've got.
        const auto raw = SDL_JoystickGetAxis(sdl_joystick.get(), axis);
        joystick_axis_centers[axis] = raw > 28000 ? 32767 : (raw < -28000 ? -32768 : 0);
    }
}

bool SDLJoystick::IsButtonMappedToController(int button) const {
    return mapped_joystick_buttons.count(button) > 0;
}

void SDLJoystick::EnableMotion() {
    if (!sdl_controller) {
        return;
    }
#if SDL_VERSION_ATLEAST(2, 0, 14)
    SDL_GameController* controller = sdl_controller.get();

    if (HasMotion()) {
        SDL_GameControllerSetSensorEnabled(controller, SDL_SENSOR_ACCEL, SDL_FALSE);
        SDL_GameControllerSetSensorEnabled(controller, SDL_SENSOR_GYRO, SDL_FALSE);
    }
    has_accel = SDL_GameControllerHasSensor(controller, SDL_SENSOR_ACCEL) == SDL_TRUE;
    has_gyro = SDL_GameControllerHasSensor(controller, SDL_SENSOR_GYRO) == SDL_TRUE;
    if (has_accel) {
        SDL_GameControllerSetSensorEnabled(controller, SDL_SENSOR_ACCEL, SDL_TRUE);
    }
    if (has_gyro) {
        SDL_GameControllerSetSensorEnabled(controller, SDL_SENSOR_GYRO, SDL_TRUE);
    }
#endif
}

bool SDLJoystick::HasMotion() const {
    return has_gyro || has_accel;
}

bool SDLJoystick::GetButton(int button, bool isController) const {
    if (!sdl_joystick)
        return false;
    if (isController)
        return SDL_GameControllerGetButton(sdl_controller.get(),
                                           static_cast<SDL_GameControllerButton>(button));
    return SDL_JoystickGetButton(sdl_joystick.get(), button) != 0;
}

float SDLJoystick::GetAxis(int axis, bool isController) const {
    if (!sdl_joystick)
        return 0.0;
    if (isController)
        return SDL_GameControllerGetAxis(sdl_controller.get(),
                                         static_cast<SDL_GameControllerAxis>(axis)) /
               32767.0f;
    const int16_t center = joystick_axis_centers.count(axis) ? joystick_axis_centers.at(axis) : 0;
    const auto delta = SDL_JoystickGetAxis(sdl_joystick.get(), axis) - center;
    const float range = delta >= 0 ? (32767.0f - center) : (center - (-32768.0f));
    return range > 0.0f ? delta / range : 0.0f;
}

std::tuple<float, float> SDLJoystick::GetAnalog(int axis_x, int axis_y, bool isController) const {
    float x = GetAxis(axis_x, isController);
    float y = GetAxis(axis_y, isController);
    y = -y; // 3DS uses an y-axis inverse from SDL

    // Make sure the coordinates are in the unit circle,
    // otherwise normalize it.
    float r = x * x + y * y;
    if (r > 1.0f) {
        r = std::sqrt(r);
        x /= r;
        y /= r;
    }

    return std::make_tuple(x, y);
}

bool SDLJoystick::GetHatDirection(int hat, Uint8 direction) const {
    // no need to worry about gamecontroller here - that api treats hats as buttons
    if (!sdl_joystick)
        return false;
    const auto current_dir = SDL_JoystickGetHat(sdl_joystick.get(), hat);

    if (direction == SDL_HAT_CENTERED)
        return current_dir == SDL_HAT_CENTERED;

    // bitmask means that if direction is RIGHT and current_dir = UPRIGHT, this works
    return (direction & current_dir) == direction;
}

void SDLJoystick::RecordButtonPress(int button, bool isController) {
    std::lock_guard lock{mutex};
    ++(isController ? press_counts.controller_buttons : press_counts.joystick_buttons)[button];
}

void SDLJoystick::RecordHatMotion(int hat, uint8_t value) {
    std::lock_guard lock{mutex};
    uint8_t& previous = press_counts.hat_values[hat];
    const uint8_t pressed = value & ~previous;
    auto& counts = press_counts.hat_directions[hat];
    for (std::size_t i = 0; i < counts.size(); ++i) {
        if (pressed & (1u << i)) {
            ++counts[i];
        }
    }
    previous = value;
}

u64 SDLJoystick::GetButtonPressCount(int button, bool isController) const {
    std::lock_guard lock{mutex};
    const auto& counts =
        isController ? press_counts.controller_buttons : press_counts.joystick_buttons;
    const auto it = counts.find(button);
    return it != counts.end() ? it->second : 0;
}

u64 SDLJoystick::GetHatPressCount(int hat, uint8_t direction) const {
    if (!std::has_single_bit(direction) || direction > SDL_HAT_LEFT) {
        return 0;
    }
    std::lock_guard lock{mutex};
    const auto it = press_counts.hat_directions.find(hat);
    return it != press_counts.hat_directions.end() ? it->second[std::countr_zero(direction)] : 0;
}

void SDLJoystick::SetTouchpad(float x, float y, int touchpad, bool down) {
    std::lock_guard lock{mutex};
    state.touchpad[touchpad] = std::make_tuple(x, y, down);
}

void SDLJoystick::SetAccel(const float x, const float y, const float z) {
    std::lock_guard lock{mutex};
    state.accel.x = x;
    state.accel.y = y;
    state.accel.z = z;
}
void SDLJoystick::SetGyro(const float pitch, const float yaw, const float roll) {
    std::lock_guard lock{mutex};
    state.gyro.x = pitch;
    state.gyro.y = yaw;
    state.gyro.z = roll;
}
std::tuple<Common::Vec3<float>, Common::Vec3<float>> SDLJoystick::GetMotion() const {
    std::lock_guard lock{mutex};
    return std::make_tuple(state.accel, state.gyro);
}

/**
 * The guid of the joystick
 */
const std::string& SDLJoystick::GetGUID() const {
    return guid;
}

/**
 * The number of joystick from the same type that were connected before this joystick
 */
int SDLJoystick::GetPort() const {
    return port;
}

std::tuple<float, float, float> SDLJoystick::GetTouch(int pad) const {
    std::lock_guard lock{mutex};
    if (state.touchpad.contains(pad))
        return state.touchpad.at(pad);
    else
        return std::tuple<float, float, float>(0.0f, 0.0f, 0.0f);
}

SDL_Joystick* SDLJoystick::GetSDLJoystick() const {
    return sdl_joystick.get();
}

SDL_GameController* SDLJoystick::GetSDLGameController() const {
    return sdl_controller.get();
}

void SDLJoystick::SetSDLJoystick(SDL_Joystick* joystick, SDL_GameController* controller) {
    sdl_joystick.reset(joystick);
    sdl_controller.reset(controller);
    {
        std::lock_guard lock{mutex};
        press_counts.hat_values.clear(); // A new device starts centred
    }
    has_accel = false;
    has_gyro = false;
    // A reconnected device needs the same setup as the constructor does.
    CreateControllerButtonMap();
    CalibrateJoystickAxes();
    EnableMotion();
}

void SDLJoystick::CreateControllerButtonMap() {
    mapped_joystick_buttons.clear();

    if (!sdl_controller) {
        return; // Not a controller, no mapped buttons
    }

    // Check all controller buttons
    for (int i = 0; i < SDL_CONTROLLER_BUTTON_MAX; i++) {
        auto bind = SDL_GameControllerGetBindForButton(sdl_controller.get(),
                                                       static_cast<SDL_GameControllerButton>(i));
        if (bind.bindType == SDL_CONTROLLER_BINDTYPE_BUTTON) {
            mapped_joystick_buttons.insert(bind.value.button);
        }
    }

    // Also check trigger axes that might be buttons
    auto lt_bind =
        SDL_GameControllerGetBindForAxis(sdl_controller.get(), SDL_CONTROLLER_AXIS_TRIGGERLEFT);
    if (lt_bind.bindType == SDL_CONTROLLER_BINDTYPE_BUTTON) {
        mapped_joystick_buttons.insert(lt_bind.value.button);
    }

    auto rt_bind =
        SDL_GameControllerGetBindForAxis(sdl_controller.get(), SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
    if (rt_bind.bindType == SDL_CONTROLLER_BINDTYPE_BUTTON) {
        mapped_joystick_buttons.insert(rt_bind.value.button);
    }
}

} // namespace InputCommon::SDL