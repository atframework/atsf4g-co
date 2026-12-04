// Copyright 2026 atframework

#include "logic/action/task_action_fetch_unlock.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_fetch_unlock::name() const { return "task_action_fetch_unlock"; }

task_action_fetch_unlock::result_type task_action_fetch_unlock::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();
  if (is_stream_rpc()) {
    disable_response_message();
  }

  global_order_manager::me()->refresh_order_index(get_shared_context());
  set_response_code(global_order_manager::me()->fetch_unlock(get_shared_context(), req_body, rsp_body));

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
