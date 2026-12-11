// Copyright 2026 atframework

#include "logic/action/task_action_batch_fetch_product_distribution.h"

#include "logic/global_index_manager.h"

namespace handle {
namespace trade_index {
const char* task_action_batch_fetch_product_distribution::name() const {
  return "task_action_batch_fetch_product_distribution";
}

task_action_batch_fetch_product_distribution::result_type task_action_batch_fetch_product_distribution::operator()() {
  if (is_stream_rpc()) {
    disable_response_message();
  }

  const auto& request = get_request_body();
  auto& response = get_response_body();
  const auto result = RPC_AWAIT_CODE_RESULT(
      global_index_manager::me()->batch_fetch_product_distribution(get_shared_context(), request, response));
  response.set_result_code(result);
  response.set_slot_id(request.slot_id());
  response.set_ttl(request.ttl());

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_index
}  // namespace handle
