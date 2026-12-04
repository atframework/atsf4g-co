// Copyright 2026 atframework

#include "logic/action/task_action_get_product_stat_info.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_get_product_stat_info::name() const { return "task_action_get_product_stat_info"; }

task_action_get_product_stat_info::result_type task_action_get_product_stat_info::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();

  global_order_manager::me()->refresh_order_index(get_shared_context());
  auto ret = global_order_manager::me()->get_product_stat_info(get_shared_context(), req_body, rsp_body);
  rsp_body.set_error_code(ret);
  set_response_code(ret);

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
