// Copyright 2026 atframework
// @brief Created by owent with mako-generator.py at 2026-12-02 18:47:05

#pragma once

#include <config/compile_optimize.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/trade_order_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <dispatcher/task_action_ss_req_base.h>

#ifndef ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API
#  define ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API ATFW_UTIL_SYMBOL_VISIBLE
#endif

class task_action_product_standard_price_sync
    : public task_action_ss_rpc_base<atframework::trade::SSTradeOrderProductStandardPriceSync,
                                     google::protobuf::Empty> {
 public:
  using base_type =
      task_action_ss_rpc_base<atframework::trade::SSTradeOrderProductStandardPriceSync, google::protobuf::Empty>;
  using base_type::message_type;
  using base_type::msg_cref_type;
  using base_type::msg_ref_type;
  using base_type::rpc_request_type;
  using base_type::rpc_response_type;

  using task_action_ss_req_base::operator();

 public:
  ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API explicit task_action_product_standard_price_sync(
      dispatcher_start_data_type&& param);
  ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API ~task_action_product_standard_price_sync() override;

  ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API const char* name() const override;

  ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API result_type operator()() override;

  ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API int on_success() override;
  ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API int on_failed() override;
};
