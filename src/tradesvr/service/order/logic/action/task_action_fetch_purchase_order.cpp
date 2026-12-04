// Copyright 2026 atframework

#include "logic/action/task_action_fetch_purchase_order.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_fetch_purchase_order::name() const { return "task_action_fetch_purchase_order"; }

task_action_fetch_purchase_order::result_type task_action_fetch_purchase_order::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();

  global_order_manager::me()->refresh_order_index(get_shared_context());
  global_order_manager::me()->fetch_purchase_order(get_shared_context(), req_body, rsp_body);

  global_order_manager::me()->global_metrics_increase_order_ticket_fetch_meta_counter(rsp_body.orders_size());

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
