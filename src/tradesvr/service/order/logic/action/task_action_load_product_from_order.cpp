// Copyright 2026 atframework

#include "logic/action/task_action_load_product_from_order.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_load_product_from_order::name() const { return "task_action_load_product_from_order"; }

task_action_load_product_from_order::result_type task_action_load_product_from_order::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();
  if (is_stream_rpc()) {
    disable_response_message();
  }

  global_order_manager::me()->fetch_product_by_index(get_shared_context(), req_body, rsp_body);

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
