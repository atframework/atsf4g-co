// Copyright 2026 atframework
// @brief Created by yousongyang with mako-generator.py at 2026-12-07 11:58:10

#include "logic/trade/task_action_trade_purchase_order_publish.h"

#include <log/log_wrapper.h>
#include <std/explicit_declare.h>
#include <time/time_utility.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/logic_config.h>
#include <config/server_frame_build_feature.h>
#include <utility/protobuf_mini_dumper.h>

#include <rpc/rpc_context.h>

#include <utility>

#include "data/user.h"
#include "logic/trade/user_trade_manager.h"

ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API
task_action_trade_purchase_order_publish::task_action_trade_purchase_order_publish(dispatcher_start_data_type&& param)
    : base_type(std::move(param)) {}

ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API
    task_action_trade_purchase_order_publish::~task_action_trade_purchase_order_publish() {}

ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API const char* task_action_trade_purchase_order_publish::name() const {
  return "task_action_trade_purchase_order_publish";
}

ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API task_action_trade_purchase_order_publish::result_type
task_action_trade_purchase_order_publish::operator()() {
  // const rpc_request_type& req_body = get_request_body();
  // rpc_response_type& rsp_body = get_response_body();

  user::ptr_t user_inst = get_user<user>();
  if (!user_inst) {
    FCTXLOGERROR(get_shared_context(), "not logined.");
    set_response_code(PROJECT_NAMESPACE_ID::EN_ERR_LOGIN_NOT_LOGINED);
    TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  }

  auto& trade_manager = user_inst->get_user_trade_manager();
  // 一口价订单不受下架惩罚频率限制
  if (!get_request_body().is_fixed() && trade_manager.is_trade_op_lock()) {
    set_response_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_OP_TOO_FREQUENTLY);
    TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  }

  set_response_code(RPC_AWAIT_CODE_RESULT(
      trade_manager.trade_purchase_order_publish(get_shared_context(), get_request_body(), get_response_body())));

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API int task_action_trade_purchase_order_publish::on_success() {
  return get_result();
}

ATFRAMEWORK_SHARED_LOBBYSVRCLIENTSERVICE_API int task_action_trade_purchase_order_publish::on_failed() {
  return get_result();
}
