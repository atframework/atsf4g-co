// Copyright 2026 atframework

#include "logic/action/task_action_cancel_order.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_cancel_order::name() const { return "task_action_cancel_order"; }

task_action_cancel_order::result_type task_action_cancel_order::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();

  PROJECT_NAMESPACE_ID::DUserIDKey operator_user_key;
  operator_user_key.set_zone_id(get_request().head().user_zone_id());
  operator_user_key.set_user_id(get_request().head().user_user_id());

  rpc::result_code_type::value_type result = RPC_AWAIT_CODE_RESULT(
      global_order_manager::me()->cancel_order(get_shared_context(), req_body, rsp_body, get_request_node_id(),
                                               &operator_user_key, req_body.acknowledge_event_id()));

  global_order_manager::me()->refresh_order_index(get_shared_context());
  TASK_ACTION_RETURN_CODE(result);
}
}  // namespace trade_order
}  // namespace handle
