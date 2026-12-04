// Copyright 2026 atframework

#include "logic/action/task_action_fetch_try_lock.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_fetch_try_lock::name() const { return "task_action_fetch_try_lock"; }

task_action_fetch_try_lock::result_type task_action_fetch_try_lock::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();
  if (is_stream_rpc()) {
    disable_response_message();
  }

  global_order_manager::me()->refresh_order_index(get_shared_context());

  set_response_code(global_order_manager::me()->fetch_lock(get_shared_context(), req_body, rsp_body));

  int64_t fetch_result_count = 0;
  for (const auto& product : rsp_body.locked()) {
    for (const auto& unit : product.lock_unit()) {
      fetch_result_count += unit.order_tickets_size();
    }
  }
  global_order_manager::me()->global_metrics_increase_order_ticket_fetch_meta_counter(fetch_result_count);

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
