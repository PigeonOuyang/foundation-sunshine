/**
 * @file src/platform/windows/window_stage.h
 * @brief SpaceOS Stage: persistent independent virtual display used as the window-streaming stage.
 */
#pragma once

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#include <windows.h>

#include <optional>
#include <string>
#include <string_view>

namespace window_stage {
  inline constexpr int kStageWidth = 5400;
  inline constexpr int kStageHeight = 3600;
  inline constexpr int kStageRefreshHz = 90;
  inline constexpr std::string_view kStageFriendlyName = "SpaceOS Stage";

  struct stage_info_t {
    RECT rect {};  ///< Desktop rect in physical pixels.
    std::string device_name;  ///< GDI device name, e.g. `\\.\DISPLAY57`.
    std::string friendly_name;
  };

  /** True when the monitor friendly name (EDID) is the SpaceOS Stage name. */
  bool
  is_stage_friendly_name(std::string_view name);

  /** True when the GDI display device name (e.g. `\\.\DISPLAY57`) is the active SpaceOS Stage display. */
  bool
  is_stage_display_name(std::string_view device_name);

  /** True when the CCD device id belongs to the SpaceOS Stage display (active or inactive). */
  bool
  is_stage_device_id(const std::string &device_id);

  /** Find the CCD device id of the SpaceOS Stage display (active or inactive), or an empty string. */
  std::string
  find_stage_device_id();

  /** Find the currently active SpaceOS Stage display without creating or changing anything. */
  std::optional<stage_info_t>
  find_active_stage();

  /**
   * Ensure the SpaceOS Stage independent display exists, is active and returns its desktop rect.
   * Creation (IOCTL_VDD_DISPLAY_CONTROL) and activation (SetDisplayConfig) are handled directly
   * inside Sunshine on demand when the first window is pulled out of the main stream.
   * Returns std::nullopt when the stage display cannot be made available.
   */
  std::optional<stage_info_t>
  ensure_stage();

  /**
   * Deactivate the SpaceOS Stage independent display (removes it from the driver and desktop).
   * Called when the last window-stream session ends (pause/end/close) and on host startup
   * to clean up any leftover stage from an unclean previous run.
   * Returns true when the stage is absent/removed, false on transport failure.
   */
  bool
  deactivate_stage();
}  // namespace window_stage
