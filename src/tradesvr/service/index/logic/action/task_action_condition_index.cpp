// Copyright 2026 atframework

#include "logic/action/task_action_condition_index.h"

#include "logic/action/trade_index_action_log.h"
#include "logic/global_index_manager.h"

namespace handle {
namespace trade_index {
const char* task_action_condition_index::name() const { return "task_action_condition_index"; }

task_action_condition_index::result_type task_action_condition_index::operator()() {
  if (is_stream_rpc()) {
    disable_response_message();
  }

  auto& response = get_response_body();
  const auto result = RPC_AWAIT_CODE_RESULT(
      global_index_manager::me()->condition_index(get_shared_context(), get_request_body(), response));
  response.set_result_code(result);

  const auto& output = response.search_result();
  TRADE_INDEX_ACTION_LOG(get_shared_context(),
                         "Query condition index for group {}, area {}, market {}: {} hot sale products, "
                         "{} custom search results, code {}",
                         atfw::trade_api::get_index_slot_group_id(response.slot_id()), output.area_code(),
                         output.trade_market_id(), output.hot_sale_result().info_size(),
                         output.custom_search_result_size(), response.result_code());

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_index
}  // namespace handle
