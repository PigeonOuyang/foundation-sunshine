/**
 * @file src/platform/windows/window_stream.cpp
 * @brief Win32 implementation of window streaming helpers.
 */
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#define WINVER 0x0A00
#include <windows.h>

#include <dwmapi.h>
#include <objbase.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "src/logging.h"
#include "window_stage.h"
#include "window_stream.h"

#ifndef ICON_SMALL2
  #define ICON_SMALL2 2
#endif

using namespace std::literals;

namespace window_stream {
  namespace {
    constexpr int min_window_dimension = 1;

    using set_thread_dpi_awareness_context_t = HANDLE(WINAPI *)(HANDLE);
    const HANDLE per_monitor_aware_v2 = reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4));

    void
    ensure_per_monitor_dpi_awareness() {
      thread_local bool applied = false;
      if (applied) {
        return;
      }
      // The capture path sets process-wide awareness too; HTTP/input threads may run before that.
      if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        auto set_context = reinterpret_cast<set_thread_dpi_awareness_context_t>(
          GetProcAddress(user32, "SetThreadDpiAwarenessContext"));
        if (set_context) {
          set_context(per_monitor_aware_v2);
        }
      }
      applied = true;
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

    std::wstring
    window_text(HWND hwnd) {
      const int length = GetWindowTextLengthW(hwnd);
      if (length <= 0) {
        return {};
      }
      std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
      const int copied = GetWindowTextW(hwnd, text.data(), length + 1);
      if (copied <= 0) {
        return {};
      }
      text.resize(static_cast<std::size_t>(copied));
      return text;
    }

    std::wstring
    class_name(HWND hwnd) {
      wchar_t buffer[256] = {};
      const int length = GetClassNameW(hwnd, buffer, static_cast<int>(std::size(buffer)));
      if (length <= 0) {
        return {};
      }
      return std::wstring(buffer, static_cast<std::size_t>(length));
    }

    bool
    is_system_desktop_class(const std::wstring &name) {
      static const std::unordered_set<std::wstring> classes {
        L"Progman",
        L"WorkerW",
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"Windows.UI.Core.CoreWindow",
        L"ApplicationManager_DesktopShellWindow",
        L"ForegroundStaging",
        L"MultitaskingViewFrame",
        L"TaskListThumbnailWnd",
        L"DV2ControlHost",
        L"EdgeUiInputTopWndClass",
        L"SysShadow",
        L"tooltips_class32",
      };
      return classes.contains(name);
    }

    std::string
    process_image_name(DWORD pid) {
      if (pid == 0) {
        return {};
      }
      HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
      if (!process) {
        return {};
      }
      wchar_t path[32768] = {};
      DWORD size = static_cast<DWORD>(std::size(path));
      std::string name;
      if (QueryFullProcessImageNameW(process, 0, path, &size)) {
        std::wstring full(path, size);
        const auto slash = full.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
          full.erase(0, slash + 1);
        }
        name = wide_to_utf8(full);
      }
      CloseHandle(process);
      return name;
    }

    bool
    is_cloaked(HWND hwnd) {
      DWORD cloaked = 0;
      if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
      }
      return false;
    }

    int
    window_corner_radius_px(HWND hwnd) {
      UINT dpi = 96;
      using get_dpi_for_window_t = UINT(WINAPI *)(HWND);
      if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        auto get_dpi_for_window = reinterpret_cast<get_dpi_for_window_t>(
          GetProcAddress(user32, "GetDpiForWindow"));
        if (get_dpi_for_window) {
          const UINT actual = get_dpi_for_window(hwnd);
          if (actual > 0) {
            dpi = actual;
          }
        }
      }
      return std::max(1, static_cast<int>(MulDiv(8, static_cast<int>(dpi), 96)));
    }

    bool
    query_client_rect(HWND hwnd, client_rect_t &out) {
      ensure_per_monitor_dpi_awareness();
      RECT client {};
      if (!GetClientRect(hwnd, &client)) {
        return false;
      }
      POINT origin { 0, 0 };
      if (!ClientToScreen(hwnd, &origin)) {
        return false;
      }
      out.ok = true;
      out.x = origin.x;
      out.y = origin.y;
      out.width = std::max<int>(0, client.right - client.left);
      out.height = std::max<int>(0, client.bottom - client.top);
      return true;
    }

    bool
    query_visible_frame_rect(HWND hwnd, RECT &out) {
      ensure_per_monitor_dpi_awareness();
      if (!IsWindow(hwnd)) {
        return false;
      }
      RECT outer {};
      if (!GetWindowRect(hwnd, &outer)) {
        return false;
      }
      RECT frame {};
      if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) ||
          frame.right <= frame.left || frame.bottom <= frame.top) {
        frame = outer;
      }
      if (frame.right <= frame.left || frame.bottom <= frame.top) {
        return false;
      }
      out = frame;
      return true;
    }

    bool
    window_frame_on_any_monitor(HWND hwnd) {
      RECT frame {};
      if (!query_visible_frame_rect(hwnd, frame)) {
        return false;
      }
      return MonitorFromRect(&frame, MONITOR_DEFAULTTONULL) != nullptr;
    }

    void
    attach_and_set_foreground(HWND hwnd) {
      if (!IsWindow(hwnd)) {
        return;
      }
      const DWORD current_tid = GetCurrentThreadId();
      const DWORD foreground_tid = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
      const DWORD target_tid = GetWindowThreadProcessId(hwnd, nullptr);
      bool attached_foreground = false;
      bool attached_target = false;
      if (foreground_tid && foreground_tid != current_tid) {
        attached_foreground = AttachThreadInput(current_tid, foreground_tid, TRUE) != FALSE;
      }
      if (target_tid && target_tid != current_tid && target_tid != foreground_tid) {
        attached_target = AttachThreadInput(current_tid, target_tid, TRUE) != FALSE;
      }
      AllowSetForegroundWindow(ASFW_ANY);
      BringWindowToTop(hwnd);
      const BOOL set_foreground_ok = SetForegroundWindow(hwnd);
      SetFocus(hwnd);
      const bool focused = GetForegroundWindow() == hwnd;
      if (!focused) {
        BOOST_LOG(warning) << "Window stream: focus request failed for window "
                           << reinterpret_cast<std::uintptr_t>(hwnd) << " set=" << set_foreground_ok;
      }
      else {
        BOOST_LOG(info) << "Window stream: focused window " << reinterpret_cast<std::uintptr_t>(hwnd);
      }
      if (attached_target) {
        AttachThreadInput(current_tid, target_tid, FALSE);
      }
      if (attached_foreground) {
        AttachThreadInput(current_tid, foreground_tid, FALSE);
      }
    }

    /** Slot rectangle inside the stage display: 2x2 grid for the first four windows, then cascade. */
    RECT
    stage_slot_rect(const RECT &stage, int slot_index) {
      const int stage_w = std::max<int>(1, stage.right - stage.left);
      const int stage_h = std::max<int>(1, stage.bottom - stage.top);
      constexpr int cols = 2;
      constexpr int rows = 2;
      if (slot_index >= 0 && slot_index < cols * rows) {
        const int cell_w = std::max<int>(1, stage_w / cols);
        const int cell_h = std::max<int>(1, stage_h / rows);
        const int col = slot_index % cols;
        const int row = slot_index / cols;
        const int left = stage.left + col * cell_w;
        const int top = stage.top + row * cell_h;
        const int right = (col == cols - 1) ? stage.right : left + cell_w;
        const int bottom = (row == rows - 1) ? stage.bottom : top + cell_h;
        return RECT { left, top, right, bottom };
      }
      // More than four windows: cascade inside the stage.
      const int extra = std::max(0, slot_index - cols * rows);
      constexpr int step = 96;
      const int max_offset_x = std::max(0, stage_w / 4);
      const int max_offset_y = std::max(0, stage_h / 4);
      const int offset_x = std::min(max_offset_x, (extra + 1) * step);
      const int offset_y = std::min(max_offset_y, (extra + 1) * step);
      return RECT { stage.left + offset_x, stage.top + offset_y, stage.right, stage.bottom };
    }

    /**
     * Move the window into the given stage slot, keeping it fully visible inside the stage
     * display. Oversized windows are clamped to the stage dimensions. SetWindowPos is used
     * without SW_MAXIMIZE/SW_HIDE/SW_MINIMIZE and the window stays WS_VISIBLE.
     */
    bool
    place_window_in_stage_slot(HWND hwnd, const window_stage::stage_info_t &stage, int slot_index, RECT &slot_out) {
      ensure_per_monitor_dpi_awareness();
      if (!IsWindow(hwnd)) {
        return false;
      }
      if (IsIconic(hwnd) || IsZoomed(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
      }
      RECT outer {};
      if (!GetWindowRect(hwnd, &outer)) {
        return false;
      }

      const RECT stage_rect = stage.rect;
      const int stage_w = std::max<int>(min_window_dimension, stage_rect.right - stage_rect.left);
      const int stage_h = std::max<int>(min_window_dimension, stage_rect.bottom - stage_rect.top);
      int outer_w = std::max<int>(min_window_dimension, outer.right - outer.left);
      int outer_h = std::max<int>(min_window_dimension, outer.bottom - outer.top);
      const bool size_clamped = outer_w > stage_w || outer_h > stage_h;
      outer_w = std::min(outer_w, stage_w);
      outer_h = std::min(outer_h, stage_h);

      const RECT slot = stage_slot_rect(stage_rect, slot_index);
      slot_out = slot;
      const int slot_w = std::max<int>(1, slot.right - slot.left);
      const int slot_h = std::max<int>(1, slot.bottom - slot.top);
      int target_x = slot.left;
      int target_y = slot.top;
      if (outer_w <= slot_w && outer_h <= slot_h) {
        target_x = slot.left + (slot_w - outer_w) / 2;
        target_y = slot.top + (slot_h - outer_h) / 2;
      }
      target_x = std::clamp(target_x, static_cast<int>(stage_rect.left), static_cast<int>(stage_rect.right) - outer_w);
      target_y = std::clamp(target_y, static_cast<int>(stage_rect.top), static_cast<int>(stage_rect.bottom) - outer_h);

      const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING;
      const BOOL moved = size_clamped ?
                           SetWindowPos(hwnd, nullptr, target_x, target_y, outer_w, outer_h, flags) :
                           SetWindowPos(hwnd, nullptr, target_x, target_y, 0, 0, flags | SWP_NOSIZE);
      if (!moved) {
        BOOST_LOG(warning) << "Window stream: failed to place window " << hwnd << " on SpaceOS Stage";
        return false;
      }

      RECT placed {};
      if (!GetWindowRect(hwnd, &placed)) {
        return false;
      }
      const bool inside =
        placed.left >= stage_rect.left && placed.top >= stage_rect.top &&
        placed.right <= stage_rect.right && placed.bottom <= stage_rect.bottom;
      if (!inside) {
        BOOST_LOG(warning) << "Window stream: window " << hwnd << " is not fully inside SpaceOS Stage after placement ("
                           << placed.left << ',' << placed.top << " - " << placed.right << ',' << placed.bottom
                           << ", stage " << stage_rect.left << ',' << stage_rect.top << " - "
                           << stage_rect.right << ',' << stage_rect.bottom << ')';
      }
      BOOST_LOG(info) << "Window stream: placed window " << hwnd << " on SpaceOS Stage slot " << slot_index
                      << " at (" << placed.left << ',' << placed.top << ") size "
                      << (placed.right - placed.left) << 'x' << (placed.bottom - placed.top);
      return inside;
    }

    bool
    window_intersects_stage(HWND hwnd) {
      RECT frame {};
      if (!query_visible_frame_rect(hwnd, frame)) {
        return false;
      }
      const auto stage = window_stage::find_active_stage();
      if (!stage) {
        return false;
      }
      return IntersectRect(&frame, &frame, &stage->rect) != FALSE;
    }

    void
    center_window_on_primary(HWND hwnd) {
      ensure_per_monitor_dpi_awareness();
      if (!IsWindow(hwnd)) {
        return;
      }
      if (IsIconic(hwnd) || IsZoomed(hwnd)) {
        ShowWindow(hwnd, SW_RESTORE);
      }
      RECT outer {};
      if (!GetWindowRect(hwnd, &outer)) {
        return;
      }
      RECT work { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
      MONITORINFO monitor_info {};
      monitor_info.cbSize = sizeof(monitor_info);
      if (HMONITOR primary = MonitorFromPoint(POINT { 0, 0 }, MONITOR_DEFAULTTOPRIMARY); primary && GetMonitorInfoW(primary, &monitor_info)) {
        work = monitor_info.rcWork;
      }
      int width = std::max<int>(min_window_dimension, outer.right - outer.left);
      int height = std::max<int>(min_window_dimension, outer.bottom - outer.top);
      width = std::min<int>(width, std::max<int>(min_window_dimension, work.right - work.left));
      height = std::min<int>(height, std::max<int>(min_window_dimension, work.bottom - work.top));
      const int x = work.left + ((work.right - work.left) - width) / 2;
      const int y = work.top + ((work.bottom - work.top) - height) / 2;
      SetWindowPos(hwnd, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
      BOOST_LOG(info) << "Window stream: centered window " << hwnd << " on primary monitor at (" << x << ',' << y << ')';
    }

    struct lease_entry_t {
      int refs { 0 };
      WINDOWPLACEMENT placement {};
      bool placement_valid { false };
      bool stage_origin { false };
      int slot_index { -1 };
      RECT slot_rect {};
      bool returned { false };
    };

    void
    restore_original_placement(HWND hwnd, const lease_entry_t &entry) {
      ensure_per_monitor_dpi_awareness();
      if (!IsWindow(hwnd)) {
        return;
      }
      if (entry.placement_valid && SetWindowPlacement(hwnd, &entry.placement)) {
        // Keep the original minimized state; otherwise make sure the restored position is still on a monitor.
        if (entry.placement.showCmd == SW_SHOWMINIMIZED || window_frame_on_any_monitor(hwnd)) {
          BOOST_LOG(info) << "Window stream: restored original placement of window " << hwnd;
          return;
        }
        BOOST_LOG(warning) << "Window stream: original placement of window " << hwnd
                           << " is no longer on any monitor; centering on the primary monitor";
      }
      center_window_on_primary(hwnd);
    }

    void
    return_window_to_main(HWND hwnd, const lease_entry_t *entry) {
      ensure_per_monitor_dpi_awareness();
      if (!IsWindow(hwnd)) {
        return;
      }
      // Windows that were already on the stage (or followed it there) have no main-display
      // placement to restore; bring them back into the visible primary stream instead.
      if (entry && entry->stage_origin) {
        center_window_on_primary(hwnd);
        return;
      }
      if (entry && entry->placement_valid) {
        restore_original_placement(hwnd, *entry);
        return;
      }
      if (window_intersects_stage(hwnd)) {
        center_window_on_primary(hwnd);
      }
    }

    struct lease_registry_t {
      std::mutex mutex;
      std::unordered_map<HWND, lease_entry_t> entries;
      std::atomic<int> active_leases { 0 };
    };

    lease_registry_t &
    lease_registry() {
      static auto *registry = new lease_registry_t();
      return *registry;
    }

    /** Serializes stage activation on the first lease with deactivation on the last lease release. */
    std::mutex &
    stage_lifecycle_mutex() {
      static auto *mutex = new std::mutex();
      return *mutex;
    }

    /** Allocate the lowest free stage slot for a window (must hold registry.mutex). */
    int
    allocate_slot_locked(HWND self) {
      auto &registry = lease_registry();
      bool used[4] = { false, false, false, false };
      int highest = -1;
      for (const auto &[other_hwnd, other] : registry.entries) {
        if (other_hwnd == self || other.refs <= 0 || other.returned || other.slot_index < 0) {
          continue;
        }
        if (other.slot_index < 4) {
          used[other.slot_index] = true;
        }
        highest = std::max(highest, other.slot_index);
      }
      for (int index = 0; index < 4; ++index) {
        if (!used[index]) {
          return index;
        }
      }
      return std::max(4, highest + 1);
    }

    struct lease_impl_t: lease_t {
      explicit lease_impl_t(HWND hwnd):
          hwnd { hwnd } {}

      ~lease_impl_t() override {
        auto &registry = lease_registry();
        bool release_stage = false;
        {
          std::lock_guard lock { registry.mutex };
          auto it = registry.entries.find(hwnd);
          if (it == registry.entries.end()) {
            return;
          }
          if (--it->second.refs > 0) {
            return;
          }
          if (IsWindow(hwnd) && !it->second.returned) {
            if (it->second.stage_origin) {
              center_window_on_primary(hwnd);
            }
            else if (it->second.placement_valid) {
              restore_original_placement(hwnd, it->second);
            }
            else if (window_intersects_stage(hwnd)) {
              center_window_on_primary(hwnd);
            }
          }
          registry.entries.erase(it);
          release_stage = registry.active_leases.fetch_sub(1, std::memory_order_acq_rel) == 1;
        }
        if (release_stage) {
          std::lock_guard stage_lock { stage_lifecycle_mutex() };
          if (!has_active_leases()) {
            BOOST_LOG(info) << "Window stream: last window session ended; deactivating SpaceOS Stage";
            window_stage::deactivate_stage();
          }
        }
      }

      HWND hwnd;
    };
  }  // namespace

  bool
  is_window_target(std::string_view display_name) {
    return display_name.size() >= target_prefix.size() &&
           display_name.substr(0, target_prefix.size()) == target_prefix;
  }

  std::optional<std::uintptr_t>
  parse_target(std::string_view display_name) {
    if (!is_window_target(display_name)) {
      return std::nullopt;
    }
    const std::string_view digits = display_name.substr(target_prefix.size());
    if (digits.empty()) {
      return std::nullopt;
    }
    std::uint64_t value = 0;
    const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), value, 10);
    if (result.ec != std::errc {} || result.ptr != digits.data() + digits.size() || value == 0) {
      return std::nullopt;
    }
    return static_cast<std::uintptr_t>(value);
  }

  std::string
  make_target(std::uintptr_t hwnd) {
    return std::string { target_prefix } + std::to_string(hwnd);
  }

  bool
  is_alive(std::uintptr_t hwnd) {
    return hwnd != 0 && IsWindow(reinterpret_cast<HWND>(hwnd)) != FALSE;
  }

  std::vector<window_info_t>
  list_windows() {
    ensure_per_monitor_dpi_awareness();
    const auto stage = window_stage::find_active_stage();
    std::unordered_set<HWND> leased_windows;
    {
      auto &registry = lease_registry();
      std::lock_guard lock { registry.mutex };
      for (const auto &[other_hwnd, entry] : registry.entries) {
        if (entry.refs > 0) {
          leased_windows.insert(other_hwnd);
        }
      }
    }
    std::vector<window_info_t> windows;

    struct enum_ctx_t {
      std::vector<window_info_t> *out;
      const std::optional<window_stage::stage_info_t> *stage;
      const std::unordered_set<HWND> *leased_windows;
    };
    enum_ctx_t ctx { &windows, &stage, &leased_windows };
    EnumWindows([](HWND hwnd, LPARAM lparam) -> BOOL {
      auto &context = *reinterpret_cast<enum_ctx_t *>(lparam);
      auto &out = *context.out;
      const DWORD own_pid = GetCurrentProcessId();
      if (!IsWindowVisible(hwnd)) {
        return TRUE;
      }
      const std::wstring title = window_text(hwnd);
      if (title.empty() || is_cloaked(hwnd)) {
        return TRUE;
      }
      const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
      if ((ex_style & WS_EX_TOOLWINDOW) != 0 && (ex_style & WS_EX_APPWINDOW) == 0) {
        return TRUE;
      }
      DWORD pid = 0;
      GetWindowThreadProcessId(hwnd, &pid);
      if (pid == own_pid) {
        return TRUE;
      }
      const std::wstring cls = class_name(hwnd);
      if (is_system_desktop_class(cls)) {
        return TRUE;
      }

      RECT visible_frame {};
      const bool has_visible_frame = query_visible_frame_rect(hwnd, visible_frame);
      RECT rect {};
      if (!has_visible_frame && !GetWindowRect(hwnd, &rect)) {
        return TRUE;
      }
      if (has_visible_frame) {
        rect = visible_frame;
      }

      window_info_t info;
      info.hwnd = reinterpret_cast<std::uintptr_t>(hwnd);
      info.title = wide_to_utf8(title);
      info.class_name = wide_to_utf8(cls);
      info.process_name = process_image_name(pid);
      info.x = rect.left;
      info.y = rect.top;
      info.width = rect.right - rect.left;
      info.height = rect.bottom - rect.top;
      client_rect_t client;
      if (query_client_rect(hwnd, client)) {
        info.client_x = client.x;
        info.client_y = client.y;
        info.client_width = client.width;
        info.client_height = client.height;
      }
      info.corner_radius = window_corner_radius_px(hwnd);
      info.visible = true;
      info.minimized = IsIconic(hwnd) != FALSE;
      if (*context.stage && !context.leased_windows->contains(hwnd) && info.width > 0 && info.height > 0) {
        const LONG center_x = rect.left + (rect.right - rect.left) / 2;
        const LONG center_y = rect.top + (rect.bottom - rect.top) / 2;
        const RECT &stage_rect = (*context.stage)->rect;
        info.on_stage = center_x >= stage_rect.left && center_x < stage_rect.right &&
                        center_y >= stage_rect.top && center_y < stage_rect.bottom;
      }
      out.push_back(std::move(info));
      return TRUE;
    },
      reinterpret_cast<LPARAM>(&ctx));
    return windows;
  }

  std::optional<std::vector<std::uint8_t>>
  icon_png(std::uintptr_t hwnd_value) {
    ensure_per_monitor_dpi_awareness();
    HWND hwnd = reinterpret_cast<HWND>(hwnd_value);
    if (!IsWindow(hwnd)) {
      return std::nullopt;
    }

    auto query_icon = [hwnd](WPARAM type) -> HICON {
      DWORD_PTR result = 0;
      if (SendMessageTimeoutW(hwnd, WM_GETICON, type, 0, SMTO_ABORTIFHUNG, 200, &result) && result) {
        return reinterpret_cast<HICON>(result);
      }
      return nullptr;
    };
    HICON icon = query_icon(ICON_BIG);
    if (!icon) {
      icon = query_icon(ICON_SMALL);
    }
    if (!icon) {
      icon = query_icon(ICON_SMALL2);
    }
    if (!icon) {
      icon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICON));
    }
    if (!icon) {
      icon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICONSM));
    }
    if (!icon) {
      return std::nullopt;
    }

    const bool uninit_com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    auto release_com = [uninit_com](IUnknown *object) {
      if (object) {
        object->Release();
      }
    };

    std::optional<std::vector<std::uint8_t>> result;
    IWICImagingFactory *factory = nullptr;
    IWICBitmap *bitmap = nullptr;
    IWICStream *wic_stream = nullptr;
    IStream *memory_stream = nullptr;
    IWICBitmapEncoder *encoder = nullptr;
    IWICBitmapFrameEncode *frame = nullptr;
    IPropertyBag2 *properties = nullptr;
    auto cleanup = [&]() {
      release_com(properties);
      release_com(frame);
      release_com(encoder);
      if (memory_stream) {
        memory_stream->Release();
      }
      release_com(wic_stream);
      release_com(bitmap);
      release_com(factory);
      if (uninit_com) {
        CoUninitialize();
      }
    };

    do {
      if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) || !factory) {
        break;
      }
      if (FAILED(factory->CreateBitmapFromHICON(icon, &bitmap)) || !bitmap) {
        break;
      }
      if (FAILED(factory->CreateStream(&wic_stream)) || !wic_stream) {
        break;
      }
      if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &memory_stream)) || !memory_stream) {
        break;
      }
      if (FAILED(wic_stream->InitializeFromIStream(memory_stream))) {
        break;
      }
      if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) || !encoder) {
        break;
      }
      if (FAILED(encoder->Initialize(wic_stream, WICBitmapEncoderNoCache))) {
        break;
      }
      if (FAILED(encoder->CreateNewFrame(&frame, &properties)) || !frame) {
        break;
      }
      if (FAILED(frame->Initialize(properties))) {
        break;
      }
      UINT width = 0;
      UINT height = 0;
      if (FAILED(bitmap->GetSize(&width, &height)) || width == 0 || height == 0) {
        break;
      }
      if (FAILED(frame->SetSize(width, height))) {
        break;
      }
      WICPixelFormatGUID pixel_format = GUID_WICPixelFormat32bppBGRA;
      if (FAILED(frame->SetPixelFormat(&pixel_format)) || pixel_format != GUID_WICPixelFormat32bppBGRA) {
        break;
      }
      if (FAILED(frame->WriteSource(bitmap, nullptr))) {
        break;
      }
      if (FAILED(frame->Commit()) || FAILED(encoder->Commit()) || FAILED(wic_stream->Commit(STGC_DEFAULT))) {
        break;
      }
      STATSTG stat {};
      if (FAILED(memory_stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart == 0) {
        break;
      }
      LARGE_INTEGER origin {};
      if (FAILED(memory_stream->Seek(origin, STREAM_SEEK_SET, nullptr))) {
        break;
      }
      const std::size_t size = static_cast<std::size_t>(stat.cbSize.QuadPart);
      std::vector<std::uint8_t> png(size);
      ULONG read = 0;
      if (FAILED(memory_stream->Read(png.data(), static_cast<ULONG>(png.size()), &read)) || read != png.size()) {
        break;
      }
      result = std::move(png);
    } while (false);

    cleanup();
    return result;
  }

  std::optional<std::vector<std::uint8_t>>
  frame_png(std::uintptr_t hwnd_value, int max_dimension) {
    ensure_per_monitor_dpi_awareness();
    HWND hwnd = reinterpret_cast<HWND>(hwnd_value);
    if (!IsWindow(hwnd) || IsIconic(hwnd) || !IsWindowVisible(hwnd)) {
      return std::nullopt;
    }

    RECT frame {};
    if (!query_visible_frame_rect(hwnd, frame)) {
      return std::nullopt;
    }
    const int virtual_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int virtual_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int virtual_w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int virtual_h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (virtual_w <= 0 || virtual_h <= 0) {
      return std::nullopt;
    }
    const RECT clipped {
      std::max<LONG>(frame.left, virtual_x),
      std::max<LONG>(frame.top, virtual_y),
      std::min<LONG>(frame.right, virtual_x + virtual_w),
      std::min<LONG>(frame.bottom, virtual_y + virtual_h),
    };
    const int width = clipped.right - clipped.left;
    const int height = clipped.bottom - clipped.top;
    if (width <= 0 || height <= 0) {
      return std::nullopt;
    }

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) {
      return std::nullopt;
    }
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    if (!mem_dc) {
      ReleaseDC(nullptr, screen_dc);
      return std::nullopt;
    }
    BITMAPINFO bitmap_info {};
    bitmap_info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmap_info.bmiHeader.biWidth = width;
    bitmap_info.bmiHeader.biHeight = -height;
    bitmap_info.bmiHeader.biPlanes = 1;
    bitmap_info.bmiHeader.biBitCount = 32;
    bitmap_info.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    HBITMAP dib = CreateDIBSection(screen_dc, &bitmap_info, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool captured = false;
    if (dib && bits) {
      HGDIOBJ old = SelectObject(mem_dc, dib);
      if (old && old != HGDI_ERROR) {
        captured = BitBlt(mem_dc, 0, 0, width, height, screen_dc, clipped.left, clipped.top,
          SRCCOPY | CAPTUREBLT) != FALSE;
        SelectObject(mem_dc, old);
      }
    }
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
    if (!captured) {
      if (dib) {
        DeleteObject(dib);
      }
      return std::nullopt;
    }

    // GDI leaves the alpha byte untouched; make the captured bitmap opaque for PNG/WIC.
    auto *pixels = static_cast<std::uint8_t *>(bits);
    const std::size_t pixel_count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    for (std::size_t i = 0; i < pixel_count; ++i) {
      pixels[i * 4 + 3] = 255;
    }

    const bool uninit_com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    auto release_com = [uninit_com](IUnknown *object) {
      if (object) {
        object->Release();
      }
    };
    auto cleanup = [&]() {
      if (dib) {
        DeleteObject(dib);
        dib = nullptr;
      }
      if (uninit_com) {
        CoUninitialize();
      }
    };

    IWICImagingFactory *factory = nullptr;
    IWICBitmap *source = nullptr;
    IWICBitmapScaler *scaler = nullptr;
    IWICStream *wic_stream = nullptr;
    IStream *memory_stream = nullptr;
    IWICBitmapEncoder *encoder = nullptr;
    IWICBitmapFrameEncode *frame_encode = nullptr;
    IPropertyBag2 *properties = nullptr;
    std::optional<std::vector<std::uint8_t>> result;
    do {
      if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) || !factory) {
        break;
      }
      if (FAILED(factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGRA,
            static_cast<UINT>(width * 4), static_cast<UINT>(width * height * 4), pixels, &source)) || !source) {
        break;
      }
      UINT output_width = static_cast<UINT>(width);
      UINT output_height = static_cast<UINT>(height);
      IWICBitmapSource *encode_source = source;
      const int longest = std::max(width, height);
      if (max_dimension > 0 && longest > max_dimension) {
        const double scale = static_cast<double>(max_dimension) / static_cast<double>(longest);
        output_width = static_cast<UINT>(std::max(1, static_cast<int>(width * scale + 0.5)));
        output_height = static_cast<UINT>(std::max(1, static_cast<int>(height * scale + 0.5)));
        if (FAILED(factory->CreateBitmapScaler(&scaler)) || !scaler ||
            FAILED(scaler->Initialize(source, output_width, output_height, WICBitmapInterpolationModeFant))) {
          break;
        }
        encode_source = scaler;
      }
      if (FAILED(factory->CreateStream(&wic_stream)) || !wic_stream) {
        break;
      }
      if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &memory_stream)) || !memory_stream) {
        break;
      }
      if (FAILED(wic_stream->InitializeFromIStream(memory_stream))) {
        break;
      }
      if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) || !encoder) {
        break;
      }
      if (FAILED(encoder->Initialize(wic_stream, WICBitmapEncoderNoCache))) {
        break;
      }
      if (FAILED(encoder->CreateNewFrame(&frame_encode, &properties)) || !frame_encode) {
        break;
      }
      if (FAILED(frame_encode->Initialize(properties))) {
        break;
      }
      if (FAILED(frame_encode->SetSize(output_width, output_height))) {
        break;
      }
      WICPixelFormatGUID pixel_format = GUID_WICPixelFormat32bppBGRA;
      if (FAILED(frame_encode->SetPixelFormat(&pixel_format))) {
        break;
      }
      if (FAILED(frame_encode->WriteSource(encode_source, nullptr))) {
        break;
      }
      if (FAILED(frame_encode->Commit()) || FAILED(encoder->Commit()) || FAILED(wic_stream->Commit(STGC_DEFAULT))) {
        break;
      }
      STATSTG stat {};
      if (FAILED(memory_stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart == 0) {
        break;
      }
      LARGE_INTEGER origin {};
      if (FAILED(memory_stream->Seek(origin, STREAM_SEEK_SET, nullptr))) {
        break;
      }
      const std::size_t size = static_cast<std::size_t>(stat.cbSize.QuadPart);
      std::vector<std::uint8_t> png(size);
      ULONG read = 0;
      if (FAILED(memory_stream->Read(png.data(), static_cast<ULONG>(png.size()), &read)) || read != png.size()) {
        break;
      }
      result = std::move(png);
    } while (false);

    release_com(properties);
    release_com(frame_encode);
    release_com(encoder);
    if (memory_stream) {
      memory_stream->Release();
    }
    release_com(wic_stream);
    release_com(scaler);
    release_com(source);
    release_com(factory);
    cleanup();
    return result;
  }

  bool
  perform_action(std::uintptr_t hwnd_value, std::string_view action) {
    ensure_per_monitor_dpi_awareness();
    HWND hwnd = reinterpret_cast<HWND>(hwnd_value);
    if (!IsWindow(hwnd)) {
      return false;
    }
    if (action == "minimize"sv) {
      ShowWindow(hwnd, SW_MINIMIZE);
      return true;
    }
    if (action == "restore"sv) {
      ShowWindow(hwnd, SW_RESTORE);
      const auto stage = window_stage::ensure_stage();
      bool leased = false;
      {
        auto &registry = lease_registry();
        std::lock_guard lock { registry.mutex };
        auto it = registry.entries.find(hwnd);
        if (it != registry.entries.end() && it->second.refs > 0) {
          leased = true;
          if (stage) {
            if (it->second.slot_index < 0) {
              it->second.slot_index = allocate_slot_locked(hwnd);
            }
            place_window_in_stage_slot(hwnd, *stage, it->second.slot_index, it->second.slot_rect);
            it->second.returned = false;
          }
          else {
            BOOST_LOG(warning) << "Window stream: SpaceOS Stage display unavailable; keeping restored window in place";
          }
        }
      }
      if (leased) {
        attach_and_set_foreground(hwnd);
      }
      return true;
    }
    if (action == "return"sv || action == "restore_to_main"sv) {
      bool handled = false;
      {
        auto &registry = lease_registry();
        std::lock_guard lock { registry.mutex };
        auto it = registry.entries.find(hwnd);
        if (it != registry.entries.end() && it->second.refs > 0) {
          return_window_to_main(hwnd, &it->second);
          it->second.returned = true;
          it->second.slot_index = -1;
          it->second.slot_rect = {};
          handled = true;
        }
      }
      if (!handled) {
        return_window_to_main(hwnd, nullptr);
      }
      return true;
    }
    return false;
  }

  bool
  resize_window(std::uintptr_t hwnd_value, int target_width, int target_height) {
    ensure_per_monitor_dpi_awareness();
    HWND hwnd = reinterpret_cast<HWND>(hwnd_value);
    if (!IsWindow(hwnd) || target_width <= 0 || target_height <= 0) {
      return false;
    }

    const auto stage = window_stage::find_active_stage();
    const int max_width = stage ? std::max<int>(160, stage->rect.right - stage->rect.left) : max_frame_width;
    const int max_height = stage ? std::max<int>(120, stage->rect.bottom - stage->rect.top) : max_frame_height;
    target_width = std::clamp(target_width, 160, max_width);
    target_height = std::clamp(target_height, 120, max_height);

    RECT outer {};
    if (!GetWindowRect(hwnd, &outer)) {
      return false;
    }
    RECT visible {};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &visible, sizeof(visible))) ||
        visible.right <= visible.left || visible.bottom <= visible.top) {
      visible = outer;
    }
    const int inset_w = std::max<int>(0, (outer.right - outer.left) - (visible.right - visible.left));
    const int inset_h = std::max<int>(0, (outer.bottom - outer.top) - (visible.bottom - visible.top));
    const int outer_w = std::min<int>(std::max<int>(160, target_width + inset_w), max_width);
    const int outer_h = std::min<int>(std::max<int>(120, target_height + inset_h), max_height);

    if (!SetWindowPos(hwnd, nullptr, outer.left, outer.top, outer_w, outer_h,
          SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER)) {
      BOOST_LOG(warning) << "Window stream: resize SetWindowPos failed for window " << hwnd_value;
      return false;
    }

    bool repositioned = false;
    {
      auto &registry = lease_registry();
      std::lock_guard lock { registry.mutex };
      auto it = registry.entries.find(hwnd);
      if (it != registry.entries.end() && it->second.refs > 0 && !it->second.returned && stage) {
        if (it->second.slot_index < 0) {
          it->second.slot_index = allocate_slot_locked(hwnd);
        }
        repositioned = place_window_in_stage_slot(hwnd, *stage, it->second.slot_index, it->second.slot_rect);
      }
    }
    BOOST_LOG(info) << "Window stream: resized window " << hwnd_value << " to frame target "
                    << target_width << 'x' << target_height << " (outer " << outer_w << 'x' << outer_h
                    << ", insets " << inset_w << ',' << inset_h << ", in_stage=" << repositioned << ')';
    return true;
  }

  std::shared_ptr<lease_t>
  acquire(std::uintptr_t hwnd_value) {
    ensure_per_monitor_dpi_awareness();
    HWND hwnd = reinterpret_cast<HWND>(hwnd_value);
    if (!IsWindow(hwnd)) {
      return nullptr;
    }

    std::lock_guard stage_lock { stage_lifecycle_mutex() };
    const auto stage = window_stage::ensure_stage();
    auto &registry = lease_registry();
    std::lock_guard lock { registry.mutex };
    auto &entry = registry.entries[hwnd];
    if (entry.refs == 0) {
      entry = lease_entry_t {};
      entry.placement = { sizeof(WINDOWPLACEMENT) };
      if (GetWindowPlacement(hwnd, &entry.placement)) {
        entry.placement_valid = true;
      }
      entry.slot_index = -1;
      if (stage) {
        RECT frame {};
        if (query_visible_frame_rect(hwnd, frame)) {
          const LONG center_x = frame.left + (frame.right - frame.left) / 2;
          const LONG center_y = frame.top + (frame.bottom - frame.top) / 2;
          entry.stage_origin = center_x >= stage->rect.left && center_x < stage->rect.right &&
                               center_y >= stage->rect.top && center_y < stage->rect.bottom;
        }
      }
      // Track one active window, not one lease per session: lease_impl_t releases the
      // counter when the last reference for this HWND is dropped.
      registry.active_leases.fetch_add(1, std::memory_order_release);
      BOOST_LOG(info) << "Window stream: session started for window " << hwnd
                      << (entry.stage_origin ? " (stage-origin)" : "");
    }
    ++entry.refs;
    if (stage) {
      if (entry.slot_index < 0) {
        entry.slot_index = allocate_slot_locked(hwnd);
      }
      place_window_in_stage_slot(hwnd, *stage, entry.slot_index, entry.slot_rect);
      entry.returned = false;
    }
    else {
      BOOST_LOG(warning) << "Window stream: SpaceOS Stage display unavailable; window " << hwnd
                         << " stays on its current monitor";
    }
    attach_and_set_foreground(hwnd);
    BOOST_LOG(info) << "Window stream: active sessions for window " << hwnd << ": " << entry.refs;
    return std::make_shared<lease_impl_t>(hwnd);
  }

  bool
  has_active_leases() {
    auto &registry = lease_registry();
    return registry.active_leases.load(std::memory_order_acquire) > 0;
  }

  void
  on_window_restored(std::uintptr_t hwnd_value) {
    ensure_per_monitor_dpi_awareness();
    HWND hwnd = reinterpret_cast<HWND>(hwnd_value);
    if (!IsWindow(hwnd)) {
      return;
    }
    const auto stage = window_stage::ensure_stage();
    bool should_focus = false;
    {
      auto &registry = lease_registry();
      std::lock_guard lock { registry.mutex };
      auto it = registry.entries.find(hwnd);
      if (it == registry.entries.end() || it->second.refs <= 0 || it->second.returned) {
        return;
      }
      if (stage) {
        if (it->second.slot_index < 0) {
          it->second.slot_index = allocate_slot_locked(hwnd);
        }
        place_window_in_stage_slot(hwnd, *stage, it->second.slot_index, it->second.slot_rect);
      }
      should_focus = true;
    }
    if (should_focus) {
      attach_and_set_foreground(hwnd);
    }
  }

  void
  place_on_stage_and_focus(std::uintptr_t hwnd_value) {
    ensure_per_monitor_dpi_awareness();
    HWND hwnd = reinterpret_cast<HWND>(hwnd_value);
    if (!IsWindow(hwnd)) {
      return;
    }
    const auto stage = window_stage::ensure_stage();
    if (stage) {
      auto &registry = lease_registry();
      std::lock_guard lock { registry.mutex };
      auto it = registry.entries.find(hwnd);
      if (it != registry.entries.end() && it->second.refs > 0 && !it->second.returned) {
        if (it->second.slot_index < 0) {
          it->second.slot_index = allocate_slot_locked(hwnd);
        }
        place_window_in_stage_slot(hwnd, *stage, it->second.slot_index, it->second.slot_rect);
      }
    }
    attach_and_set_foreground(hwnd);
  }

  client_rect_t
  capture_frame_rect(std::uintptr_t hwnd_value) {
    ensure_per_monitor_dpi_awareness();
    client_rect_t out;
    HWND hwnd = reinterpret_cast<HWND>(hwnd_value);
    RECT frame {};
    if (!query_visible_frame_rect(hwnd, frame)) {
      return out;
    }
    out.ok = true;
    out.x = frame.left;
    out.y = frame.top;
    out.width = frame.right - frame.left;
    out.height = frame.bottom - frame.top;
    return out;
  }
}  // namespace window_stream
