// Copyright 2026 atframework

#include "logic/action/task_action_get_order.h"

#include "logic/global_search_cache_manager.h"

namespace handle {
namespace trade_search {
const char* task_action_get_order::name() const { return "task_action_get_order"; }

task_action_get_order::result_type task_action_get_order::operator()() {
  const auto& request = get_request_body();
  auto& response = get_response_body();
  auto result =
      RPC_AWAIT_CODE_RESULT(global_search_cache_manager::me()->get_orders(get_shared_context(), request, response));
  if (result < 0 && response.result_code() >= 0) {
    response.set_result_code(result);
  }
  response.set_slot_id(request.slot_id());
  response.set_ttl(request.ttl());

  TASK_ACTION_RETURN_CODE(0);
}
}  // namespace trade_search
}  // namespace handle
