// Copyright 2026 atframework

#include "logic/action/task_action_publish_purchase_order.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_publish_purchase_order::name() const { return "task_action_publish_purchase_order"; }

task_action_publish_purchase_order::result_type task_action_publish_purchase_order::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();

  global_order_manager::me()->refresh_order_index(get_shared_context());

  PROJECT_NAMESPACE_ID::DUserIDKey operator_user_key;
  operator_user_key.set_zone_id(get_request().head().user_zone_id());
  operator_user_key.set_user_id(get_request().head().user_user_id());

  rpc::result_code_type::value_type res = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->publish_order(
      get_shared_context(), req_body.order(), get_request_node_id(), operator_user_key));

  rsp_body.set_result_code(res);

  global_order_manager::me()->refresh_order_index(get_shared_context());
  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
