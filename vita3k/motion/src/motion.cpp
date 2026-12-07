// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <motion/event_handler.h>
#include <motion/functions.h>
#include <motion/state.h>

#include <config/state.h>
#include <ctrl/functions.h>
#include <ctrl/state.h>

#include <util/log.h>

#include <SDL3/SDL_gamepad.h>
#include <algorithm>
#include <cmath>
#include <numbers>

void set_display_rotation(MotionState &state, int rotation) {
    state.device_native_rotation = static_cast<DeviceRotation>(rotation);
}

static void detect_device_motion_support(MotionState &state) {
    state.device_accel_id = 0;
    state.device_gyro_id = 0;

    int num_sensors;
    auto sensors_id = SDL_GetSensors(&num_sensors);
    if (!sensors_id || (num_sensors <= 0)) {
        state.has_device_motion_support = false;
        return;
    }

    for (int idx = 0; idx < num_sensors; idx++) {
        switch (SDL_GetSensorTypeForID(sensors_id[idx])) {
        case SDL_SENSOR_ACCEL:
            state.device_accel_id = sensors_id[idx];
            break;
        case SDL_SENSOR_GYRO:
            state.device_gyro_id = sensors_id[idx];
            break;
        default:
            break;
        }

        if ((state.device_accel_id != 0) && (state.device_gyro_id != 0))
            break;
    }

    SDL_free(sensors_id);

    state.has_device_motion_support = ((state.device_accel_id != 0) && (state.device_gyro_id != 0));
}

static std::string device_rotation_to_string(DeviceRotation rotation) {
    switch (rotation) {
    case ROTATION_0:
        return "ROTATION_0";
    case ROTATION_90:
        return "ROTATION_90";
    case ROTATION_180:
        return "ROTATION_180";
    case ROTATION_270:
        return "ROTATION_270";
    default:
        return "UNKNOWN_ROTATION";
    }
}

void MotionState::init() {
    reset_runtime();
    has_device_motion_support = false;
    device_accel_id = 0;
    device_gyro_id = 0;
}

void MotionState::clear_device_motion_support() {
    stop_sensor_sampling();
    has_device_motion_support = false;
    device_accel_id = 0;
    device_gyro_id = 0;
}

void MotionState::refresh_device_motion_support() {
    clear_device_motion_support();
    detect_device_motion_support(*this);

    if (has_device_motion_support)
        LOG_INFO("Device has a built-in accelerometer and gyroscope (native display rotation: {}).", device_rotation_to_string(device_native_rotation));
}

void MotionState::stop_sensor_sampling() {
    is_sampling = false;
    device_accel.reset();
    device_gyro.reset();
}

void MotionState::start_sensor_sampling() {
    is_sampling = true;
    if (!has_device_motion_support)
        return;

    const auto open_sensor = [](SDL_SensorPtr &sensor, uint32_t sensor_id, const char *name) {
        if (sensor_id == 0) {
            LOG_ERROR("No {} sensor ID available to open.", name);
            return false;
        }

        SDL_Sensor *raw_sensor = SDL_OpenSensor(sensor_id);
        if (!raw_sensor) {
            LOG_ERROR("Failed to open {} sensor with ID {}: {}", name, sensor_id, SDL_GetError());
            return false;
        }

        sensor.reset(raw_sensor);
        return true;
    };

    if (!open_sensor(device_accel, device_accel_id, "accelerometer") || !open_sensor(device_gyro, device_gyro_id, "gyroscope"))
        clear_device_motion_support();
}

void MotionState::reset_runtime() {
    stop_sensor_sampling();
    motion_data.ResetQuaternion();
    motion_data.ResetRotations();
    last_counter = 0;
    last_gyro_timestamp = 0;
    last_accel_timestamp = 0;
    last_updated_gyro_timestamp = 0;
    last_updated_accel_timestamp = 0;
    emulation = {};
}

SceFVector3 get_acceleration(const MotionState &state) {
    Util::Vec3f accelerometer = state.motion_data.GetAcceleration();
    return {
        accelerometer.x,
        accelerometer.y,
        accelerometer.z,
    };
}

SceFVector3 get_gyroscope(const MotionState &state) {
    Util::Vec3f gyroscope = state.motion_data.GetGyroscope() * 2.f * std::numbers::pi_v<float>;
    return {
        gyroscope.x,
        gyroscope.y,
        gyroscope.z,
    };
}

Util::Quaternion<SceFloat> get_orientation(const MotionState &state) {
    auto quat = state.motion_data.GetOrientation();
    return {
        { -quat.xyz[1], -quat.w, quat.xyz[0] },
        -quat.xyz[2],
    };
}

SceBool get_gyro_bias_correction(const MotionState &state) {
    return state.motion_data.IsGyroBiasEnabled();
}

void set_gyro_bias_correction(MotionState &state, SceBool setValue) {
    state.motion_data.EnableGyroBias(setValue);
}

SceBool get_tilt_correction(MotionState &state) {
    return state.motion_data.IsTiltCorrectionEnabled();
}

void set_tilt_correction(MotionState &state, SceBool setValue) {
    state.motion_data.EnableTiltCorrection(setValue);
}

SceBool get_deadband(MotionState &state) {
    return state.motion_data.IsDeadbandEnabled();
}

void set_deadband(MotionState &state, SceBool setValue) {
    state.motion_data.EnableDeadband(setValue);
}

SceFloat get_angle_threshold(const MotionState &state) {
    return state.motion_data.GetAngleThreshold();
}

void set_angle_threshold(MotionState &state, SceFloat setValue) {
    state.motion_data.SetAngleThreshold(setValue);
}

SceFVector3 get_basic_orientation(const MotionState &state) {
    return state.motion_data.GetBasicOrientation();
}

constexpr uint64_t to_microseconds(uint64_t ns) {
    return ns / 1000;
}

template <typename SensorEvent>
static void handle_motion_event(EmuEnvState &emuenv, int32_t sensor_type, const SensorEvent &sensor) {
    if (!emuenv.motion.is_sampling)
        return;

    // the motion emulation owns the sensor values while it tilts
    if (emuenv.motion.emulation.feeding)
        return;

    if (!emuenv.ctrl.has_motion_support && !emuenv.motion.has_device_motion_support)
        return;

    const auto get_processed_sensor_data = [&]() {
        Util::Vec3f data = { sensor.data[0], sensor.data[1], sensor.data[2] };
        const auto from_gamepad = sensor.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
        if (!from_gamepad) {
            switch (emuenv.motion.device_native_rotation) {
            case ROTATION_90: // portrait -> landscape left
                std::tie(data.x, data.y, data.z) = std::make_tuple(-data.y, data.x, data.z);
                break;
            case ROTATION_180: // upside-down
                data.x *= -1.f;
                data.y *= -1.f;
                break;
            case ROTATION_270: // portrait -> landscape right
                std::tie(data.x, data.y, data.z) = std::make_tuple(data.y, -data.x, data.z);
                break;
            default: // ROTATION_0 or unknown: no transform
                break;
            }
        } else
            std::tie(data.x, data.y, data.z) = std::make_tuple(data.x, -data.z, data.y);

        return data;
    };

    const uint64_t sensor_timestamp = (sensor.sensor_timestamp > 0)
        ? to_microseconds(sensor.sensor_timestamp) // convert ns -> us
        : std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();

    auto sensor_data = get_processed_sensor_data();

    if (sensor_type == SDL_SENSOR_ACCEL) {
        sensor_data /= -SDL_STANDARD_GRAVITY;
        emuenv.motion.motion_data.SetAcceleration(sensor_data);
        emuenv.motion.last_updated_accel_timestamp = sensor_timestamp;
    } else if (sensor_type == SDL_SENSOR_GYRO) {
        sensor_data /= 2.f * std::numbers::pi_v<float>;
        emuenv.motion.motion_data.SetGyroscope(sensor_data);
        emuenv.motion.last_updated_gyro_timestamp = sensor_timestamp;
    }
}

void handle_motion_event(EmuEnvState &emuenv, int32_t sensor_type, const SDL_SensorEvent &sensor) {
    handle_motion_event<SDL_SensorEvent>(emuenv, sensor_type, sensor);
}

void handle_motion_event(EmuEnvState &emuenv, int32_t sensor_type, const SDL_GamepadSensorEvent &sensor) {
    handle_motion_event<SDL_GamepadSensorEvent>(emuenv, sensor_type, sensor);
}

void refresh_motion(MotionState &state, CtrlState &ctrl_state) {
    if (!state.is_sampling)
        return;

    if (!ctrl_state.has_motion_support && !state.has_device_motion_support && !state.emulation.feeding)
        return;

    state.motion_data.UpdateOrientation(state.last_updated_accel_timestamp - state.last_accel_timestamp);
    state.motion_data.UpdateBasicOrientation();
    state.motion_data.UpdateRotation(state.last_updated_gyro_timestamp - state.last_gyro_timestamp);

    state.last_accel_timestamp = state.last_updated_accel_timestamp;
    state.last_gyro_timestamp = state.last_updated_gyro_timestamp;

    state.last_counter++;
}

bool motion_has_input(EmuEnvState &emuenv) {
    if (emuenv.cfg.disable_motion)
        return false;
    return emuenv.ctrl.has_motion_support || emuenv.motion.has_device_motion_support || (emuenv.cfg.motion_emulation != 0);
}

void update_motion_emulation(EmuEnvState &emuenv) {
    MotionState &state = emuenv.motion;
    auto &emu = state.emulation;
    const auto &cfg = emuenv.cfg;

    if (!state.is_sampling || cfg.disable_motion || (cfg.motion_emulation == 0)) {
        emuenv.ctrl.motion_tilt_active.store(false, std::memory_order_relaxed);
        emu = {};
        return;
    }

    const MotionEmulationInput input = ctrl_get_motion_emulation_input(emuenv);

    // 1 = tilt while the key/button is held, 2 = the key/button toggles the tilt
    if (cfg.motion_emulation == 2) {
        if (input.tilt_held && !emu.prev_held)
            emu.toggled = !emu.toggled;
        emu.tilting = emu.toggled;
    } else {
        emu.tilting = input.tilt_held;
    }
    emu.prev_held = input.tilt_held;
    emuenv.ctrl.motion_tilt_active.store(emu.tilting, std::memory_order_relaxed);

    const uint64_t now_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const float dt = emu.last_us ? std::clamp((now_us - emu.last_us) / 1e6f, 1e-4f, 0.1f) : (1.f / 60.f);
    emu.last_us = now_us;

    // target pose: the stick position scaled to the max angle, back to flat when not tilting
    const float max_angle = std::clamp(cfg.motion_emulation_max_angle, 5.f, 89.f) * std::numbers::pi_v<float> / 180.f;
    const float target_roll = emu.tilting ? input.stick_x * max_angle : 0.f;
    const float target_pitch = emu.tilting ? input.stick_y * max_angle : 0.f;

    // smooth the movement (about 50 ms time constant) so the gyroscope does not spike
    const float k = 1.f - std::exp(-dt / 0.05f);
    const float new_roll = emu.roll + (target_roll - emu.roll) * k;
    const float new_pitch = emu.pitch + (target_pitch - emu.pitch) * k;
    const float roll_rate = (new_roll - emu.roll) / dt;
    const float pitch_rate = (new_pitch - emu.pitch) / dt;
    emu.roll = new_roll;
    emu.pitch = new_pitch;

    // With a real sensor, only take over while tilting (and while coming back to flat);
    // without one, the emulation always feeds the sensor (flat at rest).
    const bool has_real_sensor = emuenv.ctrl.has_motion_support || state.has_device_motion_support;
    const bool settled = std::abs(emu.roll) < 1e-3f && std::abs(emu.pitch) < 1e-3f;
    emu.feeding = !has_real_sensor || emu.tilting || !settled;
    if (!emu.feeding)
        return;

    // Gravity in the console frame (x right, y top, z out of the screen; flat = (0, 0, -1) G)
    // for the console rotated by R = Rx(pitch) * Ry(roll).
    const Util::Vec3f accel = {
        std::sin(emu.roll) * std::cos(emu.pitch),
        -std::sin(emu.pitch),
        -std::cos(emu.roll) * std::cos(emu.pitch),
    };
    // body angular velocity of R = Rx(pitch) * Ry(roll): Ry^T * (pitch', 0, 0) + (0, roll', 0),
    // in revolutions per second, as MotionInput stores it
    const Util::Vec3f gyro = Util::Vec3f{
        pitch_rate * std::cos(emu.roll),
        roll_rate,
        pitch_rate * std::sin(emu.roll),
    } / (2.f * std::numbers::pi_v<float>);

    std::lock_guard<std::mutex> guard(state.mutex);
    state.motion_data.SetAcceleration(accel);
    state.motion_data.SetGyroscope(gyro);
    state.last_updated_accel_timestamp = now_us;
    state.last_updated_gyro_timestamp = now_us;
}
