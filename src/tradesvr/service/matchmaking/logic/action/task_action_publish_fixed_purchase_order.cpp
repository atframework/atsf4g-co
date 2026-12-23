// Copyright 2026 atframework

#include "logic/action/task_action_publish_fixed_purchase_order.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/svr.const.err.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <rpc/rpc_context.h>

#include "logic/global_matchmaking_manager.h"

template class task_action_ss_rpc_base<atframework::trade::SSMatchMakingPublishFixedPurchaseOrderReq,
                                       atframework::trade::SSMatchMakingPublishFixedPurchaseOrderRsp>;

namespace handle {
namespace trade_matchmaking {
const char* task_action_publish_fixed_purchase_order::name() const {
  return "task_action_publish_fixed_purchase_order";
}

task_action_publish_fixed_purchase_order::result_type task_action_publish_fixed_purchase_order::operator()() {
  auto& response = get_response_body();
  const auto result = RPC_AWAIT_CODE_RESULT(global_matchmaking_manager::me()->matchmaking_for_publish_purchase_order(
      get_shared_context(), get_request_body(), response));
  if (result == PROJECT_NAMESPACE_ID::err::EN_SYS_SERVER_SHUTDOWN) {
    response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_MAINTENANCE);
  } else if (result < 0 && result != PROJECT_NAMESPACE_ID::EN_ERR_MAINTENANCE &&
             result != PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY &&
             result != PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED) {
    FCTXLOGWARNING(get_shared_context(), "Quick purchase {} failed with {}",
                   get_request_body().order().trade_order_ticket_id(), result);
    response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_INTERAL_ERROR);
  } else {
    response.set_result_code(result);
  }
  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_matchmaking
}  // namespace handle
