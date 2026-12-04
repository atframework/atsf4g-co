// Copyright 2026 atframework

#include "logic/action/task_action_trade_slot_transfer_sync.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_trade_slot_transfer_sync::name() const { return "task_action_trade_slot_transfer_sync"; }

task_action_trade_slot_transfer_sync::result_type task_action_trade_slot_transfer_sync::operator()() {
  const rpc_request_type& req_body = get_request_body();
  // Stream request or stream response, just ignore auto response
  disable_response_message();

  global_order_manager::me()->refresh_order_index(get_shared_context());

  global_order_manager::me()->trade_slot_transfer_notify(get_shared_context(), req_body.transfer_data());

  global_order_manager::me()->refresh_order_index(get_shared_context());
  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
