// Copyright 2026 atframework
// @brief Created by owent with mako-generator.py at 2026-12-03 16:09:40

#include "logic/trade/task_action_trade_order_ticket_event_sync.h"

#include <log/log_wrapper.h>
#include <std/explicit_declare.h>
#include <time/time_utility.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/lobby_service.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>
#include <protocol/pbdesc/svr.struct.trade.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/logic_config.h>
#include <utility/protobuf_mini_dumper.h>

#include <config/extern_service_types.h>

#include <rpc/rpc_context.h>

#include <data/user.h>
#include <logic/trade/user_trade_manager.h>
#include <logic/user_manager.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>

#include <utility>

ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API
task_action_trade_order_ticket_event_sync::task_action_trade_order_ticket_event_sync(dispatcher_start_data_type&& param)
    : base_type(std::move(param)) {}

ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API
    task_action_trade_order_ticket_event_sync::~task_action_trade_order_ticket_event_sync() {}

ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API const char* task_action_trade_order_ticket_event_sync::name() const {
  return "task_action_trade_order_ticket_event_sync";
}

ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API task_action_trade_order_ticket_event_sync::result_type
task_action_trade_order_ticket_event_sync::operator()() {
  const rpc_request_type& req_body = get_request_body();
  // Stream request or stream response, just ignore auto response
  disable_response_message();

  auto& ctx = get_shared_context();
  const uint64_t source_order_svr_id = get_request_node_id();

  for (const auto& user_key : req_body.user_keys()) {
    auto user_inst = user_manager::me()->find_as<user>(user_key.user_id(), user_key.zone_id());
    if (!user_inst) {
      // 用户不在本进程时直接退订该订单，避免订单服务持续向本进程推送
      rpc::context::message_holder<atframework::trade::SSTradeOrderUnsubscribeReq> unsubscribe_req{ctx};
      protobuf_copy_message(*unsubscribe_req->add_ticket_key(), req_body.data().ticket_key());
      int32_t ret = rpc::trade_order::order_unsubscribe(ctx, source_order_svr_id, user_key.zone_id(),
                                                       user_key.user_id(), *unsubscribe_req);
      if (ret != 0) {
        FCTXLOGWARNING(ctx, "[TRADE_MARKET] order unsubscribe failed, user={}:{}, ret={}, order={}", user_key.user_id(),
                       user_key.zone_id(), ret, req_body.data().ticket_key().trade_order_ticket_id());
      }
      continue;
    }

    user_inst->get_user_trade_manager().notify_order_status_update(ctx, req_body.data(), false);
    user_inst->send_all_syn_msg(ctx);
  }

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API int task_action_trade_order_ticket_event_sync::on_success() {
  return get_result();
}

ATFRAMEWORK_SHARED_LOBBYSVRSERVICE_API int task_action_trade_order_ticket_event_sync::on_failed() {
  return get_result();
}
