#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>

#include <rex/input/input.h>
#include <rex/input/state_merge.h>

using rex::input::ApplyStickDeadzone;
using rex::input::RemapButtons;

TEST_CASE("Radial deadzone centres small deflection and rescales the rest", "[input]") {
  int16_t x = int16_t(0.08 * 32767), y = 0;
  ApplyStickDeadzone(x, y, 0.10);
  CHECK(x == 0);
  CHECK(y == 0);

  x = int16_t(0.55 * 32767), y = 0;
  ApplyStickDeadzone(x, y, 0.10);
  CHECK(std::abs(x - int16_t(0.5 * 32767)) <= 2);

  x = 32767, y = 0;
  ApplyStickDeadzone(x, y, 0.10);
  CHECK(x == 32767);

  // A diagonal keeps its direction: the deadzone is radial, not per axis.
  x = int16_t(0.1 * 32767), y = int16_t(0.1 * 32767);
  ApplyStickDeadzone(x, y, 0.10);
  CHECK(x > 0);
  CHECK(x == y);

  x = -1000, y = 500;
  ApplyStickDeadzone(x, y, 0.0);
  CHECK(x == -1000);
  CHECK(y == 500);

  // Corners of a square gate clamp to full travel instead of overflowing.
  x = -32768, y = 32767;
  ApplyStickDeadzone(x, y, 0.10);
  CHECK(std::abs(std::hypot(double(x), double(y)) - 32767.0) < 3.0);
}

TEST_CASE("Button remap moves pressed buttons to their targets", "[input]") {
  std::array<uint16_t, 16> map;
  for (int i = 0; i < 16; ++i) map[i] = uint16_t(1u << i);
  CHECK(RemapButtons(rex::input::X_INPUT_GAMEPAD_A | rex::input::X_INPUT_GAMEPAD_START, map) ==
        (rex::input::X_INPUT_GAMEPAD_A | rex::input::X_INPUT_GAMEPAD_START));

  map[12] = rex::input::X_INPUT_GAMEPAD_X;  // A -> X
  map[14] = rex::input::X_INPUT_GAMEPAD_A;  // X -> A
  map[4] = 0;                               // Start off
  CHECK(RemapButtons(rex::input::X_INPUT_GAMEPAD_A, map) == rex::input::X_INPUT_GAMEPAD_X);
  CHECK(RemapButtons(rex::input::X_INPUT_GAMEPAD_X, map) == rex::input::X_INPUT_GAMEPAD_A);
  CHECK(RemapButtons(rex::input::X_INPUT_GAMEPAD_START, map) == 0);
}
