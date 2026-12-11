// Copyright 2026 atframework

#include "logic/action/task_action_fetch_product_histogram_distribution.h"

#include "logic/global_index_manager.h"

namespace handle {
namespace trade_index {
const char* task_action_fetch_product_histogram_distribution::name() const {
  return "task_action_fetch_product_histogram_distribution";
}

task_action_fetch_product_histogram_distribution::result_type
task_action_fetch_product_histogram_distribution::operator()() {
  auto& response = get_response_body();
  const auto result = RPC_AWAIT_CODE_RESULT(global_index_manager::me()->fetch_product_histogram_distribution(
      get_shared_context(), get_request_body(), response));
  if (result != PROJECT_NAMESPACE_ID::err::EN_SUCCESS) {
    response.set_result_code(result);
  }

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_index
}  // namespace handle
