// Copyright 2026 atframework
// Created by owent on 2026-12-02

#pragma once

#include <config/server_frame_build_feature.h>

namespace atframework {
namespace trade {
namespace config {
class tradesvr_order_cfg;
}
}  // namespace trade
}  // namespace atframework

const atfw::trade::config::tradesvr_order_cfg& tradesvr_order_get_service_cfg();
