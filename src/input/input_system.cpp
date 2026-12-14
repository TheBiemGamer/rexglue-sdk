/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

#include <rex/dbg.h>
#include <rex/input/device_assignment.h>
#include <rex/input/flags.h>
#include <rex/input/input_driver.h>
#include <rex/input/input_system.h>
#include <rex/input/mnk/mnk_input_driver.h>
#include <rex/input/nop/nop_input_driver.h>
#include <rex/input/sdl/sdl_input_driver.h>
#include <rex/input/state_merge.h>
#include <rex/input/xinput/xinput_input_driver.h>
#include <rex/logging.h>

REXCVAR_DEFINE_STRING(input_backend, "sdl", "Input", "Input backend: sdl, xinput")
    .allowed({"sdl", "xinput"});

REXCVAR_DEFINE_BOOL(guide_button, false, "Input", "Enable guide button pass-through");

REXCVAR_DEFINE_DOUBLE(stick_deadzone, 0.10, "Input",
                      "Stick deadzone: how far a stick must move from the centre before the game "
                      "sees it, as a share of full travel")
    .range(0.0, 0.5);

REXCVAR_DEFINE_INT32(rumble_strength, 100, "Input",
                     "Rumble strength in percent. 0 turns controller rumble off")
    .range(0, 100);

#define PAD_BIND(button, label)                                                            \
  REXCVAR_DEFINE_STRING(pad_bind_##button, #button, "Input/Controller buttons",            \
                        "Button the game sees when you press " label " on a controller")   \
      .allowed({"a", "b", "x", "y", "lb", "rb", "back", "start", "ls", "rs", "up", "down", \
                "left", "right", "none"})
PAD_BIND(a, "A");
PAD_BIND(b, "B");
PAD_BIND(x, "X");
PAD_BIND(y, "Y");
PAD_BIND(lb, "the left bumper");
PAD_BIND(rb, "the right bumper");
PAD_BIND(back, "Back");
PAD_BIND(start, "Start");
PAD_BIND(ls, "the left stick");
PAD_BIND(rs, "the right stick");
PAD_BIND(up, "d-pad up");
PAD_BIND(down, "d-pad down");
PAD_BIND(left, "d-pad left");
PAD_BIND(right, "d-pad right");
#undef PAD_BIND

namespace rex::input {

namespace {

// Synthetic devices are parked past every physical ordinal so they cannot push
// a real pad off guest user 0. SlotAssignment routes them by their synthetic
// flag and never reads this value.
constexpr uint32_t kSyntheticOrdinal = UINT32_MAX;

struct PadButton {
  const char* name;
  uint16_t bit;
  std::string (*bind)();
};

#define PAD(name, bit) {#name, bit, [] { return REXCVAR_GET(pad_bind_##name); }}
const PadButton kPadButtons[] = {
    PAD(a, X_INPUT_GAMEPAD_A),
    PAD(b, X_INPUT_GAMEPAD_B),
    PAD(x, X_INPUT_GAMEPAD_X),
    PAD(y, X_INPUT_GAMEPAD_Y),
    PAD(lb, X_INPUT_GAMEPAD_LEFT_SHOULDER),
    PAD(rb, X_INPUT_GAMEPAD_RIGHT_SHOULDER),
    PAD(back, X_INPUT_GAMEPAD_BACK),
    PAD(start, X_INPUT_GAMEPAD_START),
    PAD(ls, X_INPUT_GAMEPAD_LEFT_THUMB),
    PAD(rs, X_INPUT_GAMEPAD_RIGHT_THUMB),
    PAD(up, X_INPUT_GAMEPAD_DPAD_UP),
    PAD(down, X_INPUT_GAMEPAD_DPAD_DOWN),
    PAD(left, X_INPUT_GAMEPAD_DPAD_LEFT),
    PAD(right, X_INPUT_GAMEPAD_DPAD_RIGHT),
};
#undef PAD

// Bits without a setting (guide, unused) keep their own bit.
std::array<uint16_t, 16> PadButtonMap() {
  std::array<uint16_t, 16> map;
  for (int i = 0; i < 16; ++i) {
    map[i] = static_cast<uint16_t>(1u << i);
  }
  for (const PadButton& from : kPadButtons) {
    uint16_t target = 0;
    for (const PadButton& to : kPadButtons) {
      if (from.bind() == to.name) {
        target = to.bit;
      }
    }
    map[std::countr_zero(from.bit)] = target;
  }
  return map;
}

}  // namespace

InputSystem::InputSystem(rex::ui::Window* window) : window_(window) {}

InputSystem::~InputSystem() = default;

X_STATUS InputSystem::Setup() {
  return X_STATUS_SUCCESS;
}

void InputSystem::Shutdown() {
  // device_owners_ holds raw driver pointers.
  devices_.clear();
  device_owners_.clear();
  drivers_.clear();
}

void InputSystem::AddDriver(std::unique_ptr<InputDriver> driver) {
  drivers_.push_back(std::move(driver));
}

void InputSystem::AttachWindow(rex::ui::Window* window) {
  window_ = window;
  for (auto& driver : drivers_) {
    driver->OnWindowAvailable(window);
  }
}

void InputSystem::SetActiveCallback(std::function<bool()> callback) {
  for (auto& driver : drivers_) {
    driver->set_is_active_callback(callback);
  }
}

void InputSystem::SetDeviceAssignment(std::unique_ptr<DeviceAssignment> assignment) {
  assignment_ = std::move(assignment);
  if (assignment_) {
    assignment_->OnDevicesChanged(devices_);
  }
}

void InputSystem::RefreshDevices() {
  std::vector<DeviceInfo> seen;
  std::vector<InputDriver*> owners;
  std::vector<DeviceInfo> enumerated;
  for (auto& driver : drivers_) {
    enumerated.clear();
    driver->EnumerateDevices(enumerated);
    for (auto& info : enumerated) {
      seen.push_back(info);
      owners.push_back(driver.get());
    }
  }

  // Carry forward ordinals already handed out, so a device keeps its guest user
  // when another pad is unplugged.
  bool changed = seen.size() != devices_.size();
  std::vector<bool> fresh(seen.size(), false);
  for (size_t i = 0; i < seen.size(); i++) {
    auto existing = std::find_if(devices_.begin(), devices_.end(),
                                 [&](const DeviceInfo& d) { return d.id == seen[i].id; });
    if (existing != devices_.end()) {
      seen[i].ordinal = existing->ordinal;
      continue;
    }
    fresh[i] = true;
    changed = true;
  }

  // Runs after the carry-forward pass so a new device cannot take an ordinal a
  // live one is still holding. Lowest free rather than a growing counter,
  // because a reconnected pad arrives as a new device and would otherwise walk
  // off the end of the guest users.
  for (size_t i = 0; i < seen.size(); i++) {
    if (!fresh[i]) {
      continue;
    }
    // Only physical devices consume an ordinal, so the first pad to connect is
    // guest user 0 however many synthetic devices enumerated ahead of it.
    if (seen[i].synthetic) {
      seen[i].ordinal = kSyntheticOrdinal;
      fresh[i] = false;
      continue;
    }
    auto taken = [&](uint32_t candidate) {
      for (size_t j = 0; j < seen.size(); j++) {
        if (!fresh[j] && !seen[j].synthetic && seen[j].ordinal == candidate) {
          return true;
        }
      }
      return false;
    };
    uint32_t ordinal = 0;
    while (taken(ordinal)) {
      ordinal++;
    }
    seen[i].ordinal = ordinal;
    fresh[i] = false;
  }

  for (const auto& old : devices_) {
    if (std::none_of(seen.begin(), seen.end(),
                     [&](const DeviceInfo& d) { return d.id == old.id; })) {
      active_devices_.Forget(old.id);
      changed = true;
    }
  }

  std::vector<size_t> order(seen.size());
  for (size_t i = 0; i < order.size(); i++) {
    order[i] = i;
  }
  // Stable: synthetic devices share one ordinal, and their relative order
  // decides which answers GetCapabilities when no pad is attached.
  std::stable_sort(order.begin(), order.end(),
                   [&](size_t a, size_t b) { return seen[a].ordinal < seen[b].ordinal; });

  devices_.clear();
  device_owners_.clear();
  for (size_t i : order) {
    devices_.push_back(seen[i]);
    device_owners_.push_back(owners[i]);
  }

  if (changed) {
    devices_generation_.fetch_add(1, std::memory_order_relaxed);
  }
  if (changed && assignment_) {
    assignment_->OnDevicesChanged(devices_);
  }
}

InputDriver* InputSystem::DriverForDevice(DeviceId id) {
  for (size_t i = 0; i < devices_.size(); i++) {
    if (devices_[i].id == id) {
      return device_owners_[i];
    }
  }
  return nullptr;
}

const DeviceInfo* InputSystem::DeviceInfoFor(DeviceId id) const {
  for (const auto& device : devices_) {
    if (device.id == id) {
      return &device;
    }
  }
  return nullptr;
}

X_RESULT InputSystem::GetCapabilities(uint32_t user_index, uint32_t flags,
                                      X_INPUT_CAPABILITIES* out_caps) {
  SCOPE_profile_cpu_f("hid");
  if (!out_caps || !assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);
  if (ids.empty()) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // Prefer the pad in hand, so button glyphs follow it rather than whichever
  // device enumerated first.
  DeviceId chosen = active_devices_.Active(user_index);
  if (std::find(ids.begin(), ids.end(), chosen) == ids.end()) {
    chosen = ids.front();
  }

  auto* driver = DriverForDevice(chosen);
  if (!driver) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  return driver->GetDeviceCapabilities(chosen, flags, out_caps);
}

X_RESULT InputSystem::GetState(uint32_t user_index, X_INPUT_STATE* out_state) {
  SCOPE_profile_cpu_f("hid");
  if (!assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);

  X_INPUT_STATE merged = {};
  bool any = false;
  const std::array<uint16_t, 16> pad_map = PadButtonMap();
  for (DeviceId id : ids) {
    auto* driver = DriverForDevice(id);
    if (!driver) {
      continue;
    }
    X_INPUT_STATE state = {};
    if (driver->GetDeviceState(id, &state) != X_ERROR_SUCCESS) {
      continue;
    }
    active_devices_.Observe(user_index, id, state.gamepad);
    const DeviceInfo* info = DeviceInfoFor(id);
    if (!info || !info->keyboard) {
      state.gamepad.buttons = RemapButtons(state.gamepad.buttons, pad_map);
    }
    if (!any) {
      merged = state;
      any = true;
    } else {
      MergeInto(merged, state);
    }
  }

  if (!any) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  // After the merge, so a keyboard's full deflection and a pad share one curve.
  const double deadzone = REXCVAR_GET(stick_deadzone);
  int16_t lx = merged.gamepad.thumb_lx, ly = merged.gamepad.thumb_ly;
  int16_t rx = merged.gamepad.thumb_rx, ry = merged.gamepad.thumb_ry;
  ApplyStickDeadzone(lx, ly, deadzone);
  ApplyStickDeadzone(rx, ry, deadzone);
  merged.gamepad.thumb_lx = lx;
  merged.gamepad.thumb_ly = ly;
  merged.gamepad.thumb_rx = rx;
  merged.gamepad.thumb_ry = ry;
  if (out_state) {
    *out_state = merged;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT InputSystem::SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration) {
  SCOPE_profile_cpu_f("hid");
  if (!assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);

  X_INPUT_VIBRATION scaled = {};
  if (vibration) {
    const uint32_t strength = static_cast<uint32_t>(std::clamp(REXCVAR_GET(rumble_strength), 0, 100));
    const uint16_t left = vibration->left_motor_speed, right = vibration->right_motor_speed;
    scaled.left_motor_speed = static_cast<uint16_t>(left * strength / 100);
    scaled.right_motor_speed = static_cast<uint16_t>(right * strength / 100);
    REXLOG_DEBUG("Rumble user {}: game {}/{}, sent {}/{} ({}%)", user_index, left, right,
                 static_cast<uint16_t>(scaled.left_motor_speed),
                 static_cast<uint16_t>(scaled.right_motor_speed), strength);
    vibration = &scaled;
  }

  // Every pad on this user belongs to the same player, so all of them buzz.
  // Only pads decide the result: synthetic devices accept any vibration and
  // would otherwise report success for a pad that never rumbled.
  bool any_pad = false;
  bool any_synthetic = false;
  bool pad_rumbled = false;
  X_RESULT pad_error = X_ERROR_DEVICE_NOT_CONNECTED;
  for (DeviceId id : ids) {
    auto* driver = DriverForDevice(id);
    const DeviceInfo* info = DeviceInfoFor(id);
    if (!driver || !info) {
      continue;
    }
    X_RESULT result = driver->SetDeviceVibration(id, vibration);
    if (info->synthetic) {
      any_synthetic = true;
      continue;
    }
    any_pad = true;
    if (result == X_ERROR_SUCCESS) {
      pad_rumbled = true;
    } else {
      pad_error = result;
    }
  }
  if (any_pad) {
    return pad_rumbled ? X_ERROR_SUCCESS : pad_error;
  }
  return any_synthetic ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::GetKeystroke(uint32_t user_index, uint32_t flags,
                                   X_INPUT_KEYSTROKE* out_keystroke) {
  SCOPE_profile_cpu_f("hid");
  if (!assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  RefreshDevices();
  std::vector<DeviceId> ids;
  assignment_->DevicesForUser(user_index, ids);

  bool any_connected = false;
  for (DeviceId id : ids) {
    auto* driver = DriverForDevice(id);
    if (!driver) {
      continue;
    }
    X_RESULT result = driver->GetDeviceKeystroke(id, flags, out_keystroke);
    if (result == X_ERROR_SUCCESS) {
      out_keystroke->user_index = static_cast<uint8_t>(user_index);
      return result;
    }
    if (result != X_ERROR_DEVICE_NOT_CONNECTED) {
      any_connected = true;
    }
  }
  return any_connected ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::GetKeystrokeAnyUser(uint32_t flags, X_INPUT_KEYSTROKE* out_keystroke) {
  SCOPE_profile_cpu_f("hid");
  if (!assignment_) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  RefreshDevices();
  // From the player after the one that gave the last keystroke, so a busy pad doesn't hide another.
  const uint32_t first = any_user_next_;
  bool any_connected = false;
  std::vector<DeviceId> ids;
  for (uint32_t i = 0; i < kMaxGuestUsers; ++i) {
    const uint32_t user = (first + i) % kMaxGuestUsers;
    assignment_->DevicesForUser(user, ids);
    for (DeviceId id : ids) {
      auto* driver = DriverForDevice(id);
      if (!driver) {
        continue;
      }
      const X_RESULT result = driver->GetDeviceKeystroke(id, flags, out_keystroke);
      if (result == X_ERROR_SUCCESS) {
        out_keystroke->user_index = static_cast<uint8_t>(user);
        any_user_next_ = (user + 1) % kMaxGuestUsers;
        return result;
      }
      if (result != X_ERROR_DEVICE_NOT_CONNECTED) {
        any_connected = true;
      }
    }
  }
  return any_connected ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

std::unique_ptr<InputSystem> CreateDefaultInputSystem(bool tool_mode) {
  auto input = std::make_unique<InputSystem>(nullptr);

  if (!tool_mode) {
#if REX_PLATFORM_WIN32
    if (REXCVAR_GET(input_backend) == "xinput") {
      auto xinput_driver = std::make_unique<xinput::XinputInputDriver>(nullptr, 0);
      if (xinput_driver->Setup() == X_STATUS_SUCCESS) {
        input->AddDriver(std::move(xinput_driver));
      }
    }
#endif

    if (REXCVAR_GET(input_backend) == "sdl") {
      auto sdl_driver = std::make_unique<sdl::SDLInputDriver>(nullptr, 0);
      if (sdl_driver->Setup() == X_STATUS_SUCCESS) {
        input->AddDriver(std::move(sdl_driver));
      }
    }

    // MnK driver (keyboard/mouse -> controller emulation)
    auto mnk_driver = std::make_unique<mnk::MnkInputDriver>(nullptr, 0);
    if (mnk_driver->Setup() == X_STATUS_SUCCESS) {
      input->AddDriver(std::move(mnk_driver));
    }
  }

  // NOP driver (primary in tool mode, fallback otherwise)
  uint8_t nop_index = tool_mode ? 0 : 1;
  input->AddDriver(std::make_unique<nop::NopInputDriver>(nullptr, nop_index));
  input->SetDeviceAssignment(std::make_unique<SlotAssignment>());
  return input;
}

}  // namespace rex::input
