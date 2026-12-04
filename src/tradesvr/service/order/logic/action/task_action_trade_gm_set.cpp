// Copyright 2026 atframework

#include "logic/action/task_action_trade_gm_set.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_trade_gm_set::name() const { return "task_action_trade_gm_set"; }

task_action_trade_gm_set::result_type task_action_trade_gm_set::operator()() {
  const auto& req = get_request_body();
  auto& rsp = get_response_body();
  if (!req.has_get_standard_price()) {
    rsp.set_error_code(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
    TASK_ACTION_RETURN_CODE(0);
  }

  const auto result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->on_gm_get_price_key_standard_price(
      get_shared_context(), req.get_standard_price().price_key(), *rsp.mutable_standard_price()));
  rsp.set_error_code(result);
  TASK_ACTION_RETURN_CODE(0);
}
}  // namespace trade_order
}  // namespace handle
