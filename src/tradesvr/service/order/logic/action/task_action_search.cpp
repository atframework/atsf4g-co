// Copyright 2026 atframework

#include "logic/action/task_action_search.h"

#include <limits>

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_search::name() const { return "task_action_search"; }

task_action_search::result_type task_action_search::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();

  global_order_manager::me()->refresh_order_index(get_shared_context());

  if (req_body.count() <= 0 || req_body.count() > std::numeric_limits<int32_t>::max()) {
    rsp_body.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
    TASK_ACTION_RETURN_CODE(0);
  }
  bool query_has_more_data = false;
  int32_t result = global_order_manager::me()->search(
      get_shared_context(), req_body.area_code(),
      static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(req_body.order_type()), req_body.query(),
      static_cast<int32_t>(req_body.count()), *rsp_body.mutable_orders(), query_has_more_data);
  rsp_body.set_result_code(result);
  rsp_body.set_query_has_more_data(query_has_more_data);

  global_order_manager::me()->global_metrics_increase_order_ticket_fetch_meta_counter(rsp_body.orders_size());

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
