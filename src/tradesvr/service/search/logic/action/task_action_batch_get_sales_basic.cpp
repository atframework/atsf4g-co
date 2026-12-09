// Copyright 2026 atframework

#include "logic/action/task_action_batch_get_sales_basic.h"

#include "logic/global_search_cache_manager.h"

namespace handle {
namespace trade_search {
const char* task_action_batch_get_sales_basic::name() const { return "task_action_batch_get_sales_basic"; }

task_action_batch_get_sales_basic::result_type task_action_batch_get_sales_basic::operator()() {
  const auto& request = get_request_body();
  auto& response = get_response_body();
  auto result = RPC_AWAIT_CODE_RESULT(
      global_search_cache_manager::me()->batch_get_product_basic(get_shared_context(), request, response));
  if (result < 0 && response.result_code() >= 0) {
    response.set_result_code(result);
  }

  TASK_ACTION_RETURN_CODE(result);
}
}  // namespace trade_search
}  // namespace handle
