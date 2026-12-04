// Copyright 2026 atframework

#include "logic/action/task_action_publish_bid_order.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_publish_bid_order::name() const { return "task_action_publish_bid_order"; }

task_action_publish_bid_order::result_type task_action_publish_bid_order::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();

  PROJECT_NAMESPACE_ID::DUserIDKey operator_user_key;
  operator_user_key.set_zone_id(get_request().head().user_zone_id());
  operator_user_key.set_user_id(get_request().head().user_user_id());

  order_ticket::ptr_type obj_ptr;
  rpc::result_code_type::value_type res = RPC_AWAIT_CODE_RESULT(
      global_order_manager::me()->mutable_writeable_order_ticket(get_shared_context(), req_body.ticket_key(), obj_ptr));

  if (!obj_ptr || res < 0) {
    rsp_body.set_result_code(res < 0 ? res : PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND);
    TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  }

  rsp_body.set_result_code(obj_ptr->auction_bid(get_shared_context(), req_body.bid_data(), req_body.client_profile(),
                                                get_request_node_id(), &operator_user_key));

  obj_ptr->dump_meta(get_shared_context(), *rsp_body.mutable_meta());

  global_order_manager::me()->refresh_order_index(get_shared_context());
  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
