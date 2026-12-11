// Copyright 2026 atframework

#include "logic/action/task_action_product_histogram_replicated_pull_main.h"

#include "logic/global_index_manager.h"

namespace handle {
namespace trade_index {
const char* task_action_product_histogram_replicated_pull_main::name() const {
  return "task_action_product_histogram_replicated_pull_main";
}

task_action_product_histogram_replicated_pull_main::result_type
task_action_product_histogram_replicated_pull_main::operator()() {
  const auto& request = get_request_body();
  auto& response = get_response_body();
  const auto result = RPC_AWAIT_CODE_RESULT(global_index_manager::me()->pull_main_product_histogram(
      get_shared_context(), request.trade_product_key(), request.ttl(), response));
  response.set_result_code(result);

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_index
}  // namespace handle
