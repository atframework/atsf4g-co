// Copyright 2026 atframework
// Created by owent on 2026-12-02

#include "data/order_utility.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/trade_order.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/logic_config.h>

const atfw::trade::config::tradesvr_order_cfg& tradesvr_order_get_service_cfg() {
  return logic_config::me()->get_server_instance_config<atfw::trade::config::tradesvr_order_cfg>();
}
