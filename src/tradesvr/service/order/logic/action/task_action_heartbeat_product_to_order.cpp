// Copyright 2026 atframework

#include "logic/action/task_action_heartbeat_product_to_order.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_heartbeat_product_to_order::name() const { return "task_action_heartbeat_product_to_order"; }

task_action_heartbeat_product_to_order::result_type task_action_heartbeat_product_to_order::operator()() {
  const rpc_request_type& req_body = get_request_body();
  // Stream request or stream response, just ignore auto response
  disable_response_message();

  TASK_ACTION_RETURN_CODE(global_order_manager::me()->on_product_heartbeat(get_shared_context(), req_body));
}
}  // namespace trade_order
}  // namespace handle
