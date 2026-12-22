// Copyright 2026 atframework

#pragma once

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/trade_matchmaking_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <map>
#include <utility>

#include "data/matchmaking_orders.h"

namespace trade_matchmaking {
class gm_recycle_product {
 public:
  using time_info = atfw::trade::table_trade_matchmaking_product_recycle_time_info;
  using request_type = atfw::trade::SSMatchMakingDoOnOffRecycleProductReq;

  explicit gm_recycle_product(product_key key) : key_(std::move(key)) {}
  rpc::result_code_type db_load(rpc::context& ctx);
  rpc::result_code_type db_save(rpc::context& ctx);
  int32_t process_gm_cmd(const request_type& request, int64_t now);
  time_info* get_running(int64_t now);
  int64_t next_running_time(int64_t now) const;

 private:
  product_key key_;
  std::map<int64_t, time_info> schedule_;
  int64_t invalidated_before_ = 0;
  uint64_t version_ = 0;
  int32_t save_error_ = 0;
  bool loaded_ = false;
};
}  // namespace trade_matchmaking
