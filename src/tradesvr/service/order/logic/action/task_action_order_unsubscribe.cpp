// Copyright 2026 atframework

#include "logic/action/task_action_order_unsubscribe.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_order_unsubscribe::name() const { return "task_action_order_unsubscribe"; }

task_action_order_unsubscribe::result_type task_action_order_unsubscribe::operator()() {
  const rpc_request_type& req_body = get_request_body();
  // Stream request or stream response, just ignore auto response
  disable_response_message();

  PROJECT_NAMESPACE_ID::DUserIDKey user_key;
  user_key.set_zone_id(get_request().head().user_zone_id());
  user_key.set_user_id(get_request().head().user_user_id());

  for (const auto& order_ticket_key : req_body.ticket_key()) {
    order_ticket::ptr_type obj_ptr;
    int32_t result = RPC_AWAIT_CODE_RESULT(
        global_order_manager::me()->mutable_readable_order_ticket(get_shared_context(), order_ticket_key, obj_ptr));
    if (!obj_ptr || result < 0) {
      continue;
    }
    obj_ptr->unsubscribe(get_shared_context(), user_key);
  }

  global_order_manager::me()->refresh_order_index(get_shared_context());

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
