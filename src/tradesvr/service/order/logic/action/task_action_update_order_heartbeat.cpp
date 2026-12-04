// Copyright 2026 atframework

#include "logic/action/task_action_update_order_heartbeat.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_update_order_heartbeat::name() const { return "task_action_update_order_heartbeat"; }

task_action_update_order_heartbeat::result_type task_action_update_order_heartbeat::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();

  PROJECT_NAMESPACE_ID::DUserIDKey user_key;
  user_key.set_zone_id(get_request().head().user_zone_id());
  user_key.set_user_id(get_request().head().user_user_id());

  for (const auto& heartbeat_body : req_body.heartbeat_data()) {
    rpc::result_code_type::value_type result = 0;
    do {
      order_ticket::ptr_type obj_ptr;
      result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_readable_order_ticket(
          get_shared_context(), heartbeat_body.ticket_key(), obj_ptr));
      if (!obj_ptr || result < 0) {
        if (PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND != result) {
          rsp_body.set_result_code(result);
        } else {
          protobuf_copy_message(*rsp_body.add_not_found_ticket_key(), heartbeat_body.ticket_key());
        }
        break;
      }
      if (!obj_ptr->is_finished()) {
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(
            get_shared_context(), heartbeat_body.ticket_key(), obj_ptr));
      } else {
        result = RPC_AWAIT_CODE_RESULT(obj_ptr->load_readable_details(get_shared_context()));
      }

      // 如果是未找到则构造虚拟的NOT FOUND事件
      if (!obj_ptr || result < 0) {
        if (PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND != result) {
          rsp_body.set_result_code(result);
        } else {
          protobuf_copy_message(*rsp_body.add_not_found_ticket_key(), heartbeat_body.ticket_key());
        }
        break;
      }

      if (heartbeat_body.event_id() > obj_ptr->get_last_event_id()) {
        protobuf_copy_message(*rsp_body.add_event_id_error_ticket_key(), heartbeat_body.ticket_key());
        break;
      }

      if (obj_ptr->subscribable(user_key)) {
        obj_ptr->subscribe(get_shared_context(), get_request_node_id(), user_key, heartbeat_body);
        obj_ptr->broadcast_event_logs(get_shared_context());
      } else {
        // 虚拟下发数据
        result = obj_ptr->send_standalone_wal_message(get_shared_context(), get_request_node_id(), user_key,
                                                      heartbeat_body.event_id());
        if (result < 0) {
          rsp_body.set_result_code(result);
        }
      }
    } while (false);
  }

  global_order_manager::me()->refresh_order_index(get_shared_context());
  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
