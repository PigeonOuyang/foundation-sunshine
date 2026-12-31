#pragma once

#include <memory>

#include "src/nvhttp.h"

namespace nvhttp::window_http {

  using resp_https_t = std::shared_ptr<typename web::ServerBase<SunshineHTTPS>::Response>;
  using req_https_t = std::shared_ptr<typename web::ServerBase<SunshineHTTPS>::Request>;

  void
  list_windows(resp_https_t response, req_https_t request);

  void
  window_icon(resp_https_t response, req_https_t request);

  void
  window_frame(resp_https_t response, req_https_t request);

  void
  window_action(resp_https_t response, req_https_t request);

}  // namespace nvhttp::window_http
