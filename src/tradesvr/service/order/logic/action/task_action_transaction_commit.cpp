// Copyright 2026 atframework

#include "logic/action/task_action_transaction_commit.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_transaction_commit::name() const { return "task_action_transaction_commit"; }

task_action_transaction_commit::result_type task_action_transaction_commit::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();
  if (is_stream_rpc()) {
    disable_response_message();
  }

  order_ticket::ptr_type obj_ptr;
  rpc::result_code_type::value_type res = RPC_AWAIT_CODE_RESULT(
      global_order_manager::me()->mutable_writeable_order_ticket(get_shared_context(), req_body.ticket_key(), obj_ptr));

  if (!obj_ptr || res < 0) {
    set_response_code(res < 0 ? res : PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND);
    TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  }

  if (!obj_ptr->get_transaction_handle()) {
    set_response_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE);
    TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  }

  set_response_code(RPC_AWAIT_CODE_RESULT(obj_ptr->get_transaction_handle()->commit(
      get_shared_context(), req_body.transaction_request(), *rsp_body.mutable_transaction_response())));

  // 等待IO任务结束
  int32_t ret = RPC_AWAIT_CODE_RESULT(obj_ptr->await_io_task_running(get_shared_context()));

  if (get_response_code() >= 0) {
    obj_ptr->refresh_feature_limit(get_shared_context());
  }

  global_order_manager::me()->refresh_order_index(get_shared_context());
  TASK_ACTION_RETURN_CODE(ret);
}
}  // namespace trade_order
}  // namespace handle
