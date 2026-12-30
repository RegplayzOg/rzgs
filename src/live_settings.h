#pragma once

#include <memory>

#include "platform/common.h"

namespace live_settings {
  std::unique_ptr<platf::deinit_t> start();
  void tray_started();
}
