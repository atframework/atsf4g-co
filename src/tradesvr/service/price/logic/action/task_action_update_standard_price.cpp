// Copyright 2026 atframework

#include "logic/action/task_action_update_standard_price.h"

#include "logic/global_price_manager.h"

namespace handle {
namespace trade_price {
const char* task_action_update_standard_price::name() const { return "task_action_update_standard_price"; }

task_action_update_standard_price::result_type task_action_update_standard_price::operator()() {
  if (is_stream_rpc()) {
    disable_response_message();
  }
  const auto& request = get_request_body();
  auto& response = get_response_body();
  const auto result = RPC_AWAIT_CODE_RESULT(global_price_manager::me()->update_standard_price(
      get_shared_context(), request.trade_product_key(), request.ttl()));
  response.set_result_code(result);
  response.set_ttl(request.ttl());
  TASK_ACTION_RETURN_CODE(0);
}
}  // namespace trade_price
}  // namespace handle
