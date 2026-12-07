// Copyright 2026 atframework

#include "logic/action/task_action_transaction_prepare.h"

#include <utility>

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_transaction_prepare::name() const { return "task_action_transaction_prepare"; }

task_action_transaction_prepare::result_type task_action_transaction_prepare::operator()() {
  rpc_request_type& req_body = get_request_body();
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

  const auto& handle = obj_ptr->get_transaction_handle();
  if (!handle) {
    set_response_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE);
    TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  }

  const auto& uuid = req_body.transaction_request().storage().metadata().transaction_uuid();
  if (obj_ptr->has_finished_transaction(get_shared_context(), uuid) ||
      handle->get_finished_transactions().count(uuid) != 0) {
    set_response_code(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
    TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  }

  order_transaction_participator_handle::storage_ptr_type transaction_ptr;
  set_response_code(RPC_AWAIT_CODE_RESULT(handle->prepare(
      get_shared_context(), std::move(*req_body.mutable_transaction_request()),
      *rsp_body.mutable_transaction_response(), transaction_ptr)));

  obj_ptr->broadcast_event_logs(get_shared_context());

  global_order_manager::me()->refresh_order_index(get_shared_context());
  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
