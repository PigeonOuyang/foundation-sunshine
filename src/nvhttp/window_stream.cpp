#include "window_stream.h"

#include <charconv>
#include <sstream>
#include <string>

#include "src/http/server.h"
#include <nlohmann/json.hpp>

#include "src/logging.h"
#ifdef _WIN32
  #include "src/platform/windows/window_stream.h"
#endif

using json = nlohmann::json;

namespace nvhttp::window_http {
  namespace {
    web::CaseInsensitiveMultimap
    json_headers() {
      web::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "application/json");
      return headers;
    }

    bool
    parse_hwnd(std::string_view text, std::uintptr_t &hwnd) {
      if (text.empty()) {
        return false;
      }
      int base = 10;
      if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        text.remove_prefix(2);
      }
      if (text.empty()) {
        return false;
      }
      std::uint64_t value = 0;
      const auto result = std::from_chars(text.data(), text.data() + text.size(), value, base);
      if (result.ec != std::errc {} || result.ptr != text.data() + text.size() || value == 0) {
        return false;
      }
      hwnd = static_cast<std::uintptr_t>(value);
      return true;
    }

    void
    write_json(const resp_https_t &response, web::StatusCode status, const json &body) {
      response->write(status, body.dump(), json_headers());
    }
  }  // namespace

  void
  list_windows(resp_https_t response, req_https_t request) {
    BOOST_LOG(debug) << "Request - Protocol: HTTPS, METHOD: " << request->method << ", PATH: " << request->path;

    json windows = json::array();
    int desktop_width = 0;
    int desktop_height = 0;
#ifdef _WIN32
    for (const auto &info : window_stream::list_windows()) {
      windows.push_back({
        { "id", std::to_string(info.hwnd) },
        { "title", info.title },
        { "process_name", info.process_name },
        { "class_name", info.class_name },
        { "x", info.x },
        { "y", info.y },
        { "width", info.width },
        { "height", info.height },
        { "client_x", info.client_x },
        { "client_y", info.client_y },
        { "client_width", info.client_width },
        { "client_height", info.client_height },
        { "visible", info.visible },
        { "minimized", info.minimized },
        { "corner_radius", info.corner_radius },
        { "on_stage", info.on_stage },
      });
    }
    desktop_width = static_cast<int>(GetSystemMetrics(SM_CXSCREEN));
    desktop_height = static_cast<int>(GetSystemMetrics(SM_CYSCREEN));
#endif
    write_json(response, web::StatusCode::ok, json {
      { "windows", std::move(windows) },
      { "desktop_width", desktop_width },
      { "desktop_height", desktop_height },
    });
  }

  void
  window_icon(resp_https_t response, req_https_t request) {
    BOOST_LOG(debug) << "Request - Protocol: HTTPS, METHOD: " << request->method << ", PATH: " << request->path;
    const auto args = request->parse_query_string_ci();
    const auto it = args.find("id");
    std::uintptr_t hwnd = 0;
    if (it == args.end() || !parse_hwnd(it->second, hwnd)) {
      response->write(web::StatusCode::bad_request, "Missing or invalid id parameter");
      return;
    }
#ifdef _WIN32
    const auto png = window_stream::icon_png(hwnd);
    if (!png) {
      response->write(web::StatusCode::not_found, "Window icon not found");
      return;
    }
    web::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/png");
    headers.emplace("Cache-Control", "no-cache");
    std::string body(reinterpret_cast<const char *>(png->data()), png->size());
    response->write(web::StatusCode::ok, body, headers);
#else
    response->write(web::StatusCode::not_found, "Window icon not found");
#endif
  }

  void
  window_frame(resp_https_t response, req_https_t request) {
    BOOST_LOG(debug) << "Request - Protocol: HTTPS, METHOD: " << request->method << ", PATH: " << request->path;
    const auto args = request->parse_query_string_ci();
    const auto it = args.find("id");
    std::uintptr_t hwnd = 0;
    if (it == args.end() || !parse_hwnd(it->second, hwnd)) {
      response->write(web::StatusCode::bad_request, "Missing or invalid id parameter");
      return;
    }
#ifdef _WIN32
    const auto png = window_stream::frame_png(hwnd);
    if (!png) {
      response->write(web::StatusCode::not_found, "Window frame not available");
      return;
    }
    web::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/png");
    headers.emplace("Cache-Control", "no-cache");
    std::string body(reinterpret_cast<const char *>(png->data()), png->size());
    response->write(web::StatusCode::ok, body, headers);
#else
    response->write(web::StatusCode::not_found, "Window frame not available");
#endif
  }

  void
  window_action(resp_https_t response, req_https_t request) {
    BOOST_LOG(debug) << "Request - Protocol: HTTPS, METHOD: " << request->method << ", PATH: " << request->path;
#ifndef _WIN32
    write_json(response, web::StatusCode::not_implemented, json { { "ok", false } });
#else
    try {
      std::stringstream ss;
      ss << request->content.rdbuf();
      const auto body = json::parse(ss.str());
      if (!body.is_object() || !body.contains("id") || !body["id"].is_string() ||
          !body.contains("action") || !body["action"].is_string()) {
        write_json(response, web::StatusCode::bad_request, json { { "ok", false }, { "error", "id and action are required" } });
        return;
      }
      std::uintptr_t hwnd = 0;
      if (!parse_hwnd(body["id"].get<std::string>(), hwnd)) {
        write_json(response, web::StatusCode::bad_request, json { { "ok", false }, { "error", "invalid id" } });
        return;
      }
      const auto action = body["action"].get<std::string>();
      if (action != "minimize" && action != "restore" && action != "return" && action != "restore_to_main" &&
          action != "resize") {
        write_json(response, web::StatusCode::bad_request, json { { "ok", false }, { "error", "unknown action" } });
        return;
      }
      if (!window_stream::is_alive(hwnd)) {
        write_json(response, web::StatusCode::not_found, json { { "ok", false }, { "error", "window not found" } });
        return;
      }
      if (action == "resize") {
        if (!body.contains("width") || !body.contains("height") ||
            !body["width"].is_number() || !body["height"].is_number()) {
          write_json(response, web::StatusCode::bad_request, json { { "ok", false }, { "error", "width and height are required" } });
          return;
        }
        const int width = body["width"].get<int>();
        const int height = body["height"].get<int>();
        if (width <= 0 || height <= 0 ||
            width > window_stream::max_frame_width || height > window_stream::max_frame_height) {
          write_json(response, web::StatusCode::bad_request, json { { "ok", false }, { "error", "invalid size" } });
          return;
        }
        if (!window_stream::resize_window(hwnd, width, height)) {
          write_json(response, web::StatusCode::internal_server_error, json { { "ok", false }, { "error", "resize failed" } });
          return;
        }
        write_json(response, web::StatusCode::ok, json { { "ok", true } });
        return;
      }
      if (!window_stream::perform_action(hwnd, action)) {
        write_json(response, web::StatusCode::internal_server_error, json { { "ok", false }, { "error", "action failed" } });
        return;
      }
      write_json(response, web::StatusCode::ok, json { { "ok", true } });
    }
    catch (const std::exception &) {
      write_json(response, web::StatusCode::bad_request, json { { "ok", false }, { "error", "invalid JSON body" } });
    }
#endif
  }

}  // namespace nvhttp::window_http
