// Copyright 2026 atframework
// @brief Created by owent with mako-generator.py at 2026-12-03 16:09:40

#pragma once

#include <config/compile_optimize.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/lobby_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <dispatcher/task_action_ss_req_base.h>

#ifndef ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API
#  define ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API ATFW_UTIL_SYMBOL_VISIBLE
#endif

class task_action_trade_order_ticket_event_sync
    : public task_action_ss_rpc_base<atframework::shared::SSTradeOrderTicketEventSync, google::protobuf::Empty> {
 public:
  using base_type = task_action_ss_rpc_base<atframework::shared::SSTradeOrderTicketEventSync, google::protobuf::Empty>;
  using base_type::message_type;
  using base_type::msg_cref_type;
  using base_type::msg_ref_type;
  using base_type::rpc_request_type;
  using base_type::rpc_response_type;

  using task_action_ss_req_base::operator();

 public:
  ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API explicit task_action_trade_order_ticket_event_sync(
      dispatcher_start_data_type&& param);
  ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API ~task_action_trade_order_ticket_event_sync() override;

  ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API const char* name() const override;

  ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API result_type operator()() override;

  ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API int on_success() override;
  ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API int on_failed() override;
};
