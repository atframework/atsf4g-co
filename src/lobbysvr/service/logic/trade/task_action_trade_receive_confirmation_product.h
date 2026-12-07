// Copyright 2026 atframework
// @brief Created by yousongyang with mako-generator.py at 2026-12-07 11:58:10

#pragma once

#include <config/compile_optimize.h>

#include <dispatcher/task_action_cs_req_base.h>

#ifndef ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API
#  define ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API ATFW_UTIL_SYMBOL_VISIBLE
#endif

class task_action_trade_receive_confirmation_product
    : public task_action_cs_rpc_base<atframework::trade::CSTradeReceiveConfirmationProductReq,
                                     atframework::trade::SCTradeReceiveConfirmationProductRsp> {
 public:
  using base_type = task_action_cs_rpc_base<atframework::trade::CSTradeReceiveConfirmationProductReq,
                                            atframework::trade::SCTradeReceiveConfirmationProductRsp>;
  using base_type::message_type;
  using base_type::msg_cref_type;
  using base_type::msg_ref_type;
  using base_type::rpc_request_type;
  using base_type::rpc_response_type;

  using task_action_cs_req_base::operator();

 public:
  ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API explicit task_action_trade_receive_confirmation_product(
      dispatcher_start_data_type&& param);
  ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API ~task_action_trade_receive_confirmation_product() override;

  ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API const char* name() const override;

  ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API result_type operator()() override;

  ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API int on_success() override;
  ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API int on_failed() override;
};
