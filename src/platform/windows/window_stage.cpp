/**
 * @file src/platform/windows/window_stage.cpp
 * @brief SpaceOS Stage display discovery and on-demand activation.
 *
 * The stage is an on-demand independent virtual display whose EDID friendly name is
 * "SpaceOS Stage" (5400x3600@90Hz). It is separate from the Sunshine upstream VDD Zako HDR
 * virtual display used by Sunshine's own VDD streaming features. Lifecycle is fully
 * integrated in Sunshine: the independent display is created through
 * IOCTL_VDD_DISPLAY_CONTROL and extended with SetDisplayConfig only when the first
 * window is pulled out of the main stream, and removed when the last window-stream
 * session ends (or at startup to clean up leftovers from an unclean shutdown).
 */
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#include <windows.h>

#include "window_stage.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "src/display_device/display_device.h"
#include "src/display_device/vdd_ioctl.h"
#include "src/display_device/vdd_utils.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/windows/display_device/windows_utils.h"

using namespace std::literals;

namespace window_stage {
  namespace {

    using set_thread_dpi_awareness_context_t = HANDLE(WINAPI *)(HANDLE);
    const HANDLE per_monitor_aware_v2 = reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4));

    void
    ensure_per_monitor_dpi_awareness() {
      thread_local bool applied = false;
      if (applied) {
        return;
      }
      if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        auto set_context = reinterpret_cast<set_thread_dpi_awareness_context_t>(
          GetProcAddress(user32, "SetThreadDpiAwarenessContext"));
        if (set_context) {
          set_context(per_monitor_aware_v2);
        }
      }
      applied = true;
    }

    std::wstring
    from_utf8(const std::string &value) {
      if (value.empty()) {
        return {};
      }
      const int size = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
      if (size <= 0) {
        return {};
      }
      std::wstring out(static_cast<std::size_t>(size), L'\0');
      MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), size);
      return out;
    }

    std::string
    wide_to_utf8(const std::wstring &value) {
      if (value.empty()) {
        return {};
      }
      const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
      if (size <= 0) {
        return {};
      }
      std::string out(static_cast<std::size_t>(size), '\0');
      WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), size, nullptr, nullptr);
      return out;
    }

    bool
    equals_ignore_case_ascii(std::string_view a, std::string_view b) {
      if (a.size() != b.size()) {
        return false;
      }
      for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') {
          ca = static_cast<char>(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
          cb = static_cast<char>(cb - 'A' + 'a');
        }
        if (ca != cb) {
          return false;
        }
      }
      return true;
    }

    std::optional<RECT>
    query_gdi_monitor_rect(const std::string &device_name) {
      if (device_name.empty()) {
        return std::nullopt;
      }
      struct enum_ctx_t {
        std::wstring target;
        bool found { false };
        RECT rect {};
      };
      enum_ctx_t ctx;
      ctx.target = from_utf8(device_name);
      if (ctx.target.empty()) {
        return std::nullopt;
      }
      EnumDisplayMonitors(nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM lparam) -> BOOL {
          auto &context = *reinterpret_cast<enum_ctx_t *>(lparam);
          MONITORINFOEXW info {};
          info.cbSize = sizeof(info);
          if (GetMonitorInfoW(monitor, &info) && _wcsicmp(info.szDevice, context.target.c_str()) == 0) {
            context.found = true;
            context.rect = info.rcMonitor;
            return FALSE;
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
      if (!ctx.found) {
        return std::nullopt;
      }
      return ctx.rect;
    }

    std::string
    adapter_device_id_for_display(const std::string &device_name) {
      if (device_name.empty()) {
        return {};
      }
      const std::wstring target = from_utf8(device_name);
      if (target.empty()) {
        return {};
      }
      DISPLAY_DEVICEW adapter {};
      adapter.cb = sizeof(adapter);
      for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &adapter, 0); ++index) {
        if (_wcsicmp(adapter.DeviceName, target.c_str()) == 0) {
          return wide_to_utf8(adapter.DeviceID);
        }
        adapter = {};
        adapter.cb = sizeof(adapter);
      }
      return {};
    }

    bool
    is_zako_vdd_display(const std::string &device_name) {
      return equals_ignore_case_ascii(adapter_device_id_for_display(device_name), "Root\\ZakoVDD");
    }

    bool
    is_main_vdd_friendly_name(std::string_view name) {
      while (!name.empty() && (name.back() == ' ' || name.back() == '\0' || name.back() == '\r' || name.back() == '\n')) {
        name.remove_suffix(1);
      }
      return equals_ignore_case_ascii(name, ZAKO_NAME);
    }

    bool
    looks_like_gdi_display_name(std::string_view name) {
      return name.size() >= 4 && name[0] == '\\' && name[1] == '\\' && name[2] == '.' && name[3] == '\\';
    }

    bool
    display_mode_is_stage(const std::string &device_name) {
      if (device_name.empty()) {
        return false;
      }
      const std::wstring device = from_utf8(device_name);
      if (device.empty()) {
        return false;
      }
      DEVMODEW mode {};
      mode.dmSize = sizeof(mode);
      if (!EnumDisplaySettingsW(device.c_str(), ENUM_CURRENT_SETTINGS, &mode)) {
        return false;
      }
      const int refresh_hz = static_cast<int>(mode.dmDisplayFrequency);
      return mode.dmPelsWidth == kStageWidth &&
             mode.dmPelsHeight == kStageHeight &&
             refresh_hz >= kStageRefreshHz - 1 &&
             refresh_hz <= kStageRefreshHz + 1;
    }

    /**
     * Fallback for a stage whose CCD friendly name is unavailable.
     * It must never match the Sunshine upstream VDD "Zako HDR" display: a missing/fallback name is
     * rejected so an upstream VDD running a large mode is not mistaken for the stage.
     */
    bool
    is_fallback_stage_candidate(const std::string &display_name, std::string_view friendly_name) {
      if (display_name.empty() || friendly_name.empty()) {
        return false;
      }
      if (is_main_vdd_friendly_name(friendly_name) || looks_like_gdi_display_name(friendly_name)) {
        return false;
      }
      return is_zako_vdd_display(display_name) && display_mode_is_stage(display_name);
    }

    bool
    path_is_stage_display(const DISPLAYCONFIG_PATH_INFO &path) {
      const auto friendly_name = display_device::w_utils::get_friendly_name(path);
      if (is_stage_friendly_name(friendly_name)) {
        return true;
      }
      if (!display_device::w_utils::is_active(path)) {
        return false;
      }
      const auto display_name = display_device::w_utils::get_display_name(path);
      return is_fallback_stage_candidate(display_name, friendly_name);
    }

    std::optional<stage_info_t>
    find_active_stage_impl() {
      const auto display_data = display_device::w_utils::query_display_config(display_device::w_utils::ACTIVE_ONLY_DEVICES);
      if (!display_data) {
        return std::nullopt;
      }

      for (const auto &path : display_data->paths) {
        if (!display_device::w_utils::is_active(path)) {
          continue;
        }
        const auto friendly_name = display_device::w_utils::get_friendly_name(path);
        const auto display_name = display_device::w_utils::get_display_name(path);

        RECT rect {};
        const auto source_index = display_device::w_utils::get_source_index(path, display_data->modes);
        if (const auto *source_mode = display_device::w_utils::get_source_mode(source_index, display_data->modes)) {
          rect.left = source_mode->position.x;
          rect.top = source_mode->position.y;
          rect.right = source_mode->position.x + static_cast<LONG>(source_mode->width);
          rect.bottom = source_mode->position.y + static_cast<LONG>(source_mode->height);
        }

        bool matched = is_stage_friendly_name(friendly_name);
        if (!matched) {
          // Fallback: ZakoVDD adapter running the 5400x3600@90 stage mode, excluding the
          // Sunshine upstream VDD "Zako HDR" virtual display used by regular streaming.
          const int width = rect.right - rect.left;
          const int height = rect.bottom - rect.top;
          if (width == kStageWidth && height == kStageHeight &&
              is_fallback_stage_candidate(display_name, friendly_name)) {
            matched = true;
            BOOST_LOG(info) << "Window stage: identified stage display by ZakoVDD adapter and mode on " << display_name;
          }
        }
        if (!matched) {
          continue;
        }

        if (const auto gdi_rect = query_gdi_monitor_rect(display_name); gdi_rect && gdi_rect->right > gdi_rect->left && gdi_rect->bottom > gdi_rect->top) {
          rect = *gdi_rect;
        }
        if (rect.right <= rect.left || rect.bottom <= rect.top) {
          continue;
        }

        stage_info_t info;
        info.rect = rect;
        info.device_name = display_name;
        info.friendly_name = friendly_name;
        return info;
      }

      return std::nullopt;
    }

    GUID
    stage_display_id() {
      return GUID {
        0x7b5f2d2e,
        0x1c3a,
        0x4f5e,
        { 0x9a, 0x8b, 0x0c, 0x1d, 0x2e, 0x3f, 0x4a, 0x5b }
      };
    }

    bool
    stage_path_exists() {
      const auto display_data = display_device::w_utils::query_display_config(display_device::w_utils::ALL_DEVICES);
      if (!display_data) {
        return false;
      }
      for (const auto &path : display_data->paths) {
        if (is_stage_friendly_name(display_device::w_utils::get_friendly_name(path))) {
          return true;
        }
      }
      return false;
    }

    bool
    wait_for_stage_path(std::chrono::steady_clock::duration timeout) {
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      while (std::chrono::steady_clock::now() < deadline) {
        if (stage_path_exists()) {
          return true;
        }
        std::this_thread::sleep_for(100ms);
      }
      return stage_path_exists();
    }

    bool
    activate_stage_display() {
      const auto stage_device_id = find_stage_device_id();
      if (stage_device_id.empty()) {
        BOOST_LOG(warning) << "Window stage: independent SpaceOS Stage display device is not available";
        return false;
      }

      // Reuse Sunshine's display topology logic. ensure_vdd_extended_mode detects clone
      // groups and "only enabled" topology and splits the stage into its own extended group
      // while preserving the currently active displays.
      if (!display_device::vdd_utils::ensure_vdd_extended_mode(stage_device_id, {})) {
        BOOST_LOG(warning) << "Window stage: failed to put independent SpaceOS Stage display into extended mode";
        return false;
      }
      return true;
    }

    bool
    ensure_stage_display_created_or_activated() {
      VDD_DISPLAY_REQUEST query {};
      query.Operation = VDD_DISPLAY_QUERY;
      query.DisplayId = stage_display_id();
      VDD_DISPLAY_RESPONSE response {};
      const auto query_result = display_device::vdd_ioctl::send_display_control(query, {}, response);
      if (query_result == display_device::vdd_ioctl::result::interface_missing) {
        BOOST_LOG(error) << "Window stage: VDD display control interface unavailable; cannot create SpaceOS Stage";
        return false;
      }
      if (query_result != display_device::vdd_ioctl::result::success) {
        BOOST_LOG(warning) << "Window stage: failed to query independent display state";
        return false;
      }

      if (response.Index == UINT_MAX) {
        VDD_DISPLAY_REQUEST create {};
        create.Operation = VDD_DISPLAY_CREATE;
        create.DisplayId = stage_display_id();
        const auto name = from_utf8(std::string { kStageFriendlyName });
        std::copy_n(name.c_str(), std::min<std::size_t>(name.size(), VDD_DISPLAY_NAME_CHARS - 1), create.Name);
        create.Name[std::min<std::size_t>(name.size(), VDD_DISPLAY_NAME_CHARS - 1)] = L'\0';
        create.PhysicalWidthCm = 0.0f;
        create.PhysicalHeightCm = 0.0f;

        VDD_DISPLAY_MODE mode {};
        mode.Width = static_cast<UINT32>(kStageWidth);
        mode.Height = static_cast<UINT32>(kStageHeight);
        mode.RefreshRate = static_cast<UINT32>(kStageRefreshHz);
        const std::vector<VDD_DISPLAY_MODE> modes { mode };

        VDD_DISPLAY_RESPONSE created {};
        const auto create_result = display_device::vdd_ioctl::send_display_control(create, modes, created);
        if (create_result != display_device::vdd_ioctl::result::success || created.Index == UINT_MAX) {
          BOOST_LOG(error) << "Window stage: failed to create independent SpaceOS Stage display";
          return false;
        }
        BOOST_LOG(info) << "Window stage: created independent SpaceOS Stage display (index " << created.Index << ')';
        if (!wait_for_stage_path(5s)) {
          BOOST_LOG(warning) << "Window stage: independent SpaceOS Stage display has not appeared in display config yet";
        }
      }

      if (auto active = find_active_stage_impl()) {
        const int width = active->rect.right - active->rect.left;
        const int height = active->rect.bottom - active->rect.top;
        if (width == kStageWidth && height == kStageHeight) {
          return true;
        }
        BOOST_LOG(warning) << "Window stage: independent SpaceOS Stage display is active but not extended ("
                           << width << 'x' << height << "); forcing extended topology";
        if (!activate_stage_display()) {
          return false;
        }
        return find_active_stage_impl().has_value();
      }
      BOOST_LOG(info) << "Window stage: activating independent SpaceOS Stage display";
      if (!activate_stage_display()) {
        return false;
      }
      const auto deadline = std::chrono::steady_clock::now() + 8s;
      while (std::chrono::steady_clock::now() < deadline) {
        if (find_active_stage_impl()) {
          return true;
        }
        std::this_thread::sleep_for(200ms);
      }
      return find_active_stage_impl().has_value();
    }

    std::optional<RECT>
    right_placement_for_stage(const std::string &stage_device_name) {
      struct enum_ctx_t {
        std::wstring exclude;
        bool any { false };
        LONG right { 0 };
        LONG top { 0 };
      };
      enum_ctx_t ctx;
      ctx.exclude = from_utf8(stage_device_name);
      EnumDisplayMonitors(nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM lparam) -> BOOL {
          auto &context = *reinterpret_cast<enum_ctx_t *>(lparam);
          MONITORINFOEXW info {};
          info.cbSize = sizeof(info);
          if (!GetMonitorInfoW(monitor, &info)) {
            return TRUE;
          }
          if (!context.exclude.empty() && _wcsicmp(info.szDevice, context.exclude.c_str()) == 0) {
            return TRUE;
          }
          if (!context.any) {
            context.top = info.rcMonitor.top;
            context.any = true;
          }
          context.right = std::max(context.right, info.rcMonitor.right);
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
      if (!ctx.any) {
        return std::nullopt;
      }
      return RECT { ctx.right, ctx.top, ctx.right + kStageWidth, ctx.top + kStageHeight };
    }

    bool
    apply_stage_mode(const stage_info_t &stage) {
      if (stage.device_name.empty()) {
        return false;
      }
      const std::wstring device = from_utf8(stage.device_name);
      if (device.empty()) {
        return false;
      }

      DEVMODEW mode {};
      mode.dmSize = sizeof(mode);
      bool have_mode = EnumDisplaySettingsW(device.c_str(), ENUM_CURRENT_SETTINGS, &mode) != FALSE;
      if (!have_mode) {
        for (DWORD index = 0;; ++index) {
          DEVMODEW candidate {};
          candidate.dmSize = sizeof(candidate);
          if (!EnumDisplaySettingsW(device.c_str(), index, &candidate)) {
            break;
          }
          if (candidate.dmPelsWidth == kStageWidth &&
              candidate.dmPelsHeight == kStageHeight &&
              candidate.dmDisplayFrequency == kStageRefreshHz) {
            mode = candidate;
            have_mode = true;
            break;
          }
        }
      }
      if (!have_mode) {
        mode = {};
        mode.dmSize = sizeof(mode);
      }

      mode.dmPelsWidth = kStageWidth;
      mode.dmPelsHeight = kStageHeight;
      mode.dmDisplayFrequency = kStageRefreshHz;
      mode.dmBitsPerPel = 32;
      mode.dmDisplayOrientation = DMDO_DEFAULT;
      mode.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL | DM_DISPLAYORIENTATION;

      if (const auto placement = right_placement_for_stage(stage.device_name)) {
        mode.dmPosition.x = placement->left;
        mode.dmPosition.y = placement->top;
      }

      LONG result = ChangeDisplaySettingsExW(device.c_str(), &mode, nullptr, CDS_NORESET, nullptr);
      if (result == DISP_CHANGE_SUCCESSFUL) {
        result = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
      }
      if (result != DISP_CHANGE_SUCCESSFUL) {
        result = ChangeDisplaySettingsExW(device.c_str(), &mode, nullptr, CDS_UPDATEREGISTRY, nullptr);
      }
      if (result != DISP_CHANGE_SUCCESSFUL) {
        BOOST_LOG(warning) << "Window stage: ChangeDisplaySettingsExW failed for " << stage.device_name
                           << " (result=" << result << ')';
        return false;
      }

      BOOST_LOG(info) << "Window stage: applied " << kStageWidth << 'x' << kStageHeight << '@' << kStageRefreshHz
                      << " to " << stage.device_name << " at (" << mode.dmPosition.x << ',' << mode.dmPosition.y << ')';
      return true;
    }
    struct preserved_display_mode_t {
      std::wstring device_name;
      std::string display_label;
      DEVMODEW mode {};
    };

    bool
    same_display_mode(const DEVMODEW &a, const DEVMODEW &b) {
      return a.dmPelsWidth == b.dmPelsWidth &&
             a.dmPelsHeight == b.dmPelsHeight &&
             a.dmDisplayFrequency == b.dmDisplayFrequency &&
             a.dmBitsPerPel == b.dmBitsPerPel &&
             a.dmDisplayOrientation == b.dmDisplayOrientation &&
             a.dmPosition.x == b.dmPosition.x &&
             a.dmPosition.y == b.dmPosition.y;
    }

    std::vector<preserved_display_mode_t>
    snapshot_other_display_modes() {
      std::vector<preserved_display_mode_t> saved;
      DISPLAY_DEVICEW device {};
      device.cb = sizeof(device);
      for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &device, 0); ++index) {
        const DWORD flags = device.StateFlags;
        if ((flags & DISPLAY_DEVICE_ACTIVE) && (flags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
          const std::string label = wide_to_utf8(device.DeviceName);
          if (!label.empty() && !is_stage_display_name(label)) {
            DEVMODEW current {};
            current.dmSize = sizeof(current);
            if (EnumDisplaySettingsExW(device.DeviceName, ENUM_CURRENT_SETTINGS, &current, 0)) {
              preserved_display_mode_t entry;
              entry.device_name = device.DeviceName;
              entry.display_label = label;
              entry.mode = current;
              saved.push_back(std::move(entry));
            }
          }
        }
        device = {};
        device.cb = sizeof(device);
      }
      return saved;
    }

    bool
    restore_other_display_modes(const std::vector<preserved_display_mode_t> &saved) {
      bool ok = true;
      for (const auto &entry : saved) {
        DEVMODEW current {};
        current.dmSize = sizeof(current);
        if (!EnumDisplaySettingsExW(entry.device_name.c_str(), ENUM_CURRENT_SETTINGS, &current, 0)) {
          continue;
        }
        if (same_display_mode(current, entry.mode)) {
          continue;
        }

        DEVMODEW target = entry.mode;
        target.dmSize = sizeof(target);
        target.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL | DM_DISPLAYORIENTATION;
        const LONG result = ChangeDisplaySettingsExW(entry.device_name.c_str(), &target, nullptr, CDS_UPDATEREGISTRY, nullptr);
        if (result != DISP_CHANGE_SUCCESSFUL) {
          BOOST_LOG(warning) << "Window stage: failed to restore preserved display " << entry.display_label
                             << " (" << current.dmPelsWidth << 'x' << current.dmPelsHeight << '@' << current.dmDisplayFrequency
                             << " -> " << target.dmPelsWidth << 'x' << target.dmPelsHeight << '@' << target.dmDisplayFrequency
                             << "), result=" << result;
          ok = false;
        }
        else {
          BOOST_LOG(info) << "Window stage: restored preserved display " << entry.display_label << " to "
                          << target.dmPelsWidth << 'x' << target.dmPelsHeight << '@' << target.dmDisplayFrequency
                          << " at (" << target.dmPosition.x << ',' << target.dmPosition.y << ')';
        }
      }
      return ok;
    }

    void
    inherit_primary_display_scale(const std::string &stage_device_id) {
      if (stage_device_id.empty()) {
        return;
      }
      const auto infos = display_device::w_utils::list_display_scale_info();
      boost::optional<int> target_scale;
      boost::optional<int> current_stage_scale;
      for (const auto &info : infos) {
        if (info.device_id == stage_device_id) {
          current_stage_scale = info.current_scale_percent;
        }
        if (info.is_primary && info.device_id != stage_device_id && info.current_scale_percent) {
          target_scale = info.current_scale_percent;
        }
      }
      if (!target_scale) {
        // Fallback when primary could not be identified: any active non-stage display.
        for (const auto &info : infos) {
          if (info.device_id != stage_device_id && info.current_scale_percent) {
            target_scale = info.current_scale_percent;
            break;
          }
        }
      }
      if (!target_scale) {
        BOOST_LOG(warning) << "Window stage: unable to determine primary display scale; leaving stage scale unchanged";
        return;
      }
      if (current_stage_scale && *current_stage_scale == *target_scale) {
        return;
      }

      BOOST_LOG(info) << "Window stage: setting SpaceOS Stage display scale to primary scale " << *target_scale << '%';
      const auto result = display_device::w_utils::set_display_scale({}, stage_device_id, *target_scale);
      if (!result.success) {
        BOOST_LOG(warning) << "Window stage: failed to set SpaceOS Stage display scale: " << result.message;
        return;
      }
      if (result.restart_required) {
        BOOST_LOG(warning) << "Window stage: stage scale change requires restart: " << result.message;
      }

      const auto deadline = std::chrono::steady_clock::now() + 3s;
      while (std::chrono::steady_clock::now() < deadline) {
        if (const auto updated = display_device::w_utils::get_display_scale_info({}, stage_device_id);
            updated && updated->current_scale_percent && *updated->current_scale_percent == *target_scale) {
          BOOST_LOG(info) << "Window stage: SpaceOS Stage display scale is now " << *target_scale << '%';
          return;
        }
        std::this_thread::sleep_for(100ms);
      }
      BOOST_LOG(warning) << "Window stage: SpaceOS Stage display scale did not confirm " << *target_scale << '%';
    }
  }  // namespace

  bool
  is_stage_friendly_name(std::string_view name) {
    while (!name.empty() && (name.back() == ' ' || name.back() == '\0' || name.back() == '\r' || name.back() == '\n')) {
      name.remove_suffix(1);
    }
    while (!name.empty() && (name.front() == ' ' || name.front() == '\0')) {
      name.remove_prefix(1);
    }
    return equals_ignore_case_ascii(name, kStageFriendlyName);
  }

  bool
  is_stage_display_name(std::string_view device_name) {
    if (device_name.empty()) {
      return false;
    }
    ensure_per_monitor_dpi_awareness();
    const auto display_data = display_device::w_utils::query_display_config(display_device::w_utils::ACTIVE_ONLY_DEVICES);
    if (!display_data) {
      return false;
    }
    for (const auto &path : display_data->paths) {
      if (!display_device::w_utils::is_active(path)) {
        continue;
      }
      if (display_device::w_utils::get_display_name(path) != device_name) {
        continue;
      }
      const auto friendly_name = display_device::w_utils::get_friendly_name(path);
      if (is_stage_friendly_name(friendly_name)) {
        return true;
      }
      if (is_fallback_stage_candidate(std::string { device_name }, friendly_name)) {
        return true;
      }
    }
    return false;
  }

  bool
  is_stage_device_id(const std::string &device_id) {
    if (device_id.empty()) {
      return false;
    }
    ensure_per_monitor_dpi_awareness();
    const auto display_data = display_device::w_utils::query_display_config(display_device::w_utils::ALL_DEVICES);
    if (!display_data) {
      return false;
    }
    for (const auto &path : display_data->paths) {
      if (!path_is_stage_display(path)) {
        continue;
      }
      if (display_device::w_utils::get_device_id(path) == device_id) {
        return true;
      }
    }
    return false;
  }

  std::string
  find_stage_device_id() {
    ensure_per_monitor_dpi_awareness();
    const auto display_data = display_device::w_utils::query_display_config(display_device::w_utils::ALL_DEVICES);
    if (!display_data) {
      return {};
    }
    for (const auto &path : display_data->paths) {
      if (!path_is_stage_display(path)) {
        continue;
      }
      const auto device_id = display_device::w_utils::get_device_id(path);
      if (!device_id.empty()) {
        return device_id;
      }
    }
    return {};
  }

  std::optional<stage_info_t>
  find_active_stage() {
    ensure_per_monitor_dpi_awareness();
    return find_active_stage_impl();
  }

  std::optional<stage_info_t>
  ensure_stage() {
    ensure_per_monitor_dpi_awareness();

    static std::mutex mutex;
    std::lock_guard lock { mutex };

    const auto preserved_modes = snapshot_other_display_modes();
    const auto finalize = [&](std::optional<stage_info_t> result) -> std::optional<stage_info_t> {
      restore_other_display_modes(preserved_modes);
      if (result) {
        const auto stage_device_id = find_stage_device_id();
        if (!stage_device_id.empty()) {
          inherit_primary_display_scale(stage_device_id);
        }
        if (auto refreshed = find_active_stage_impl()) {
          result = refreshed;
        }
      }
      return result;
    };

    if (auto active = find_active_stage_impl()) {
      const int width = active->rect.right - active->rect.left;
      const int height = active->rect.bottom - active->rect.top;
      if (width == kStageWidth && height == kStageHeight) {
        BOOST_LOG(debug) << "Window stage: active display " << active->device_name << " rect=("
                         << active->rect.left << ',' << active->rect.top << ")-("
                         << active->rect.right << ',' << active->rect.bottom << ')';
        return finalize(active);
      }

      BOOST_LOG(warning) << "Window stage: active display " << active->device_name << " has unexpected size "
                         << width << 'x' << height << " (expected " << kStageWidth << 'x' << kStageHeight << ')';
      // Windows may default a newly added monitor to clone/duplicate mode; force the
      // stage into its own extended group first before adjusting its mode.
      if (activate_stage_display()) {
        if (auto extended = find_active_stage_impl()) {
          const int new_width = extended->rect.right - extended->rect.left;
          const int new_height = extended->rect.bottom - extended->rect.top;
          if (new_width == kStageWidth && new_height == kStageHeight) {
            return finalize(extended);
          }
          active = extended;
        }
      }
      if (apply_stage_mode(*active)) {
        if (auto fixed = find_active_stage_impl()) {
          const int fixed_width = fixed->rect.right - fixed->rect.left;
          const int fixed_height = fixed->rect.bottom - fixed->rect.top;
          if (fixed_width == kStageWidth && fixed_height == kStageHeight) {
            return finalize(fixed);
          }
        }
      }
    }

    if (!ensure_stage_display_created_or_activated()) {
      restore_other_display_modes(preserved_modes);
      BOOST_LOG(error) << "Window stage: SpaceOS Stage display is unavailable; window streaming will keep the window on its current monitor";
      return std::nullopt;
    }

    auto active = find_active_stage_impl();
    if (!active) {
      restore_other_display_modes(preserved_modes);
      BOOST_LOG(error) << "Window stage: SpaceOS Stage display did not become active";
      return std::nullopt;
    }
    const int width = active->rect.right - active->rect.left;
    const int height = active->rect.bottom - active->rect.top;
    if (width != kStageWidth || height != kStageHeight) {
      if (apply_stage_mode(*active)) {
        if (auto fixed = find_active_stage_impl()) {
          active = fixed;
        }
      }
    }
    auto finalized = finalize(active);
    if (finalized) {
      BOOST_LOG(info) << "Window stage: display available " << finalized->device_name << ' '
                      << (finalized->rect.right - finalized->rect.left) << 'x'
                      << (finalized->rect.bottom - finalized->rect.top)
                      << " at (" << finalized->rect.left << ',' << finalized->rect.top << ')';
    }
    return finalized;
  }

  bool
  deactivate_stage() {
    ensure_per_monitor_dpi_awareness();

    const GUID display_id = stage_display_id();

    VDD_DISPLAY_REQUEST query {};
    query.Operation = VDD_DISPLAY_QUERY;
    query.DisplayId = display_id;
    VDD_DISPLAY_RESPONSE response {};
    const auto query_result = display_device::vdd_ioctl::send_display_control(query, {}, response);
    if (query_result == display_device::vdd_ioctl::result::interface_missing) {
      BOOST_LOG(debug) << "Window stage: VDD display control interface unavailable; nothing to deactivate";
      return false;
    }
    if (query_result != display_device::vdd_ioctl::result::success) {
      BOOST_LOG(warning) << "Window stage: failed to query independent display state";
      return false;
    }
    if (response.Index == UINT_MAX) {
      BOOST_LOG(debug) << "Window stage: independent SpaceOS Stage display is already absent";
      return true;
    }

    const auto preserved_modes = snapshot_other_display_modes();

    VDD_DISPLAY_REQUEST remove {};
    remove.Operation = VDD_DISPLAY_DELETE;
    remove.DisplayId = display_id;
    VDD_DISPLAY_RESPONSE removed {};
    const auto remove_result = display_device::vdd_ioctl::send_display_control(remove, {}, removed);
    if (remove_result != display_device::vdd_ioctl::result::success) {
      BOOST_LOG(warning) << "Window stage: failed to deactivate independent SpaceOS Stage display";
      return false;
    }

    BOOST_LOG(info) << "Window stage: deactivated independent SpaceOS Stage display (was index " << response.Index << ')';
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline && find_active_stage_impl()) {
      std::this_thread::sleep_for(100ms);
    }
    restore_other_display_modes(preserved_modes);
    return true;
  }
}  // namespace window_stage
