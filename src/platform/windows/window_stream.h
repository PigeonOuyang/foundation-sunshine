/**
 * @file src/platform/windows/window_stream.h
 * @brief Window streaming helpers: enumerate target windows, place a captured window on the
 *        SpaceOS Stage virtual display and restore its original placement on session end.
 */
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace window_stream {
  /** Display selector prefix used by /launch and /resume: `winid:<decimal HWND>`. */
  inline constexpr std::string_view target_prefix = "winid:";

  /** Maximum window frame dimensions allowed inside the SpaceOS Stage display. */
  inline constexpr int max_frame_width = 5400;
  inline constexpr int max_frame_height = 3600;

  bool
  is_window_target(std::string_view display_name);

  /** Parse `winid:<decimal HWND>`. Returns std::nullopt for malformed or zero handles. */
  std::optional<std::uintptr_t>
  parse_target(std::string_view display_name);

  std::string
  make_target(std::uintptr_t hwnd);

  bool
  is_alive(std::uintptr_t hwnd);

  struct window_info_t {
    std::uintptr_t hwnd { 0 };
    std::string title;
    std::string process_name;
    std::string class_name;
    int x { 0 };
    int y { 0 };
    int width { 0 };
    int height { 0 };
    int client_x { 0 };
    int client_y { 0 };
    int client_width { 0 };
    int client_height { 0 };
    bool visible { false };
    bool minimized { false };
    int corner_radius { 8 };
    bool on_stage { false };
  };

  /** Visible top-level windows in z-order (topmost first). */
  std::vector<window_info_t>
  list_windows();

  /** PNG bytes for the window icon, or std::nullopt when the window has no icon. */
  std::optional<std::vector<std::uint8_t>>
  icon_png(std::uintptr_t hwnd);

  /** PNG preview of the window's current visible frame (last composed screen content). */
  std::optional<std::vector<std::uint8_t>>
  frame_png(std::uintptr_t hwnd, int max_dimension = 768);

  /**
   * Actions:
   *  - "minimize": minimize the window (SW_MINIMIZE).
   *  - "restore": restore the window, return it to its stage slot and focus it.
   *  - "return" / "restore_to_main": restore the window to its pre-stream placement on the
   *    main display (no WM_CLOSE). Idempotent with the lease release restore.
   */
  bool
  perform_action(std::uintptr_t hwnd, std::string_view action);

  /**
   * Resize the target window so its composited WGC frame (DWM extended frame bounds)
   * matches width x height while keeping the outer window inside the stage display.
   */
  bool
  resize_window(std::uintptr_t hwnd, int width, int height);

  /** Reference-counted session lease that places the window on the stage and restores its placement on release. */
  struct lease_t {
    virtual ~lease_t() = default;
  };

  std::shared_ptr<lease_t>
  acquire(std::uintptr_t hwnd);

  /** True while at least one window-stream lease is alive (pending launch ticket or active session). */
  bool
  has_active_leases();

  /** Re-apply the stage slot placement and foreground focus when a leased window is restored from minimized. */
  void
  on_window_restored(std::uintptr_t hwnd);

  /** Move a leased window to its stage slot and make it foreground. */
  void
  place_on_stage_and_focus(std::uintptr_t hwnd);

  struct client_rect_t {
    bool ok { false };
    int x { 0 };
    int y { 0 };
    int width { 0 };
    int height { 0 };
  };

  /**
   * Visible/composited window frame (DWM extended frame bounds, same bounds WGC captures)
   * in physical desktop screen coordinates.
   */
  client_rect_t
  capture_frame_rect(std::uintptr_t hwnd);
}  // namespace window_stream
