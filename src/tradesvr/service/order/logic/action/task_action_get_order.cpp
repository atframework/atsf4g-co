// Copyright 2026 atframework

#include "logic/action/task_action_get_order.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_get_order::name() const { return "task_action_get_order"; }

task_action_get_order::result_type task_action_get_order::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();

  global_order_manager::me()->refresh_order_index(get_shared_context());

  for (const auto& ticket_key : req_body.ticket_key()) {
    order_ticket::ptr_type obj_ptr;
    rpc::result_code_type::value_type res = RPC_AWAIT_CODE_RESULT(
        global_order_manager::me()->mutable_writeable_order_ticket(get_shared_context(), ticket_key, obj_ptr));

    if (!obj_ptr || res < 0) {
      if (PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND == res) {
        protobuf_copy_message(*rsp_body.add_not_found_ticket_key(), ticket_key);
      }

      if (res < 0) {
        rsp_body.set_result_code(res);
        set_response_code(res);
      }
      continue;
    }

    obj_ptr->dump_snapshot(get_shared_context(), *rsp_body.add_order_detail());

    obj_ptr->broadcast_event_logs(get_shared_context());
  }

  if (!global_order_manager::is_instance_destroyed()) {
    global_order_manager::me()->global_metrics_increase_order_ticket_fetch_details_counter(
        rsp_body.order_detail_size());
  }

  TASK_ACTION_RETURN_CODE(0);
}
}  // namespace trade_order
}  // namespace handle
