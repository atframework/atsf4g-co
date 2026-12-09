// Copyright 2026 atframework

#include "logic/action/task_action_query_product.h"

#include "logic/action/trade_search_action_log.h"
#include "logic/global_search_cache_manager.h"
#include "utility/protobuf_mini_dumper.h"

namespace handle {
namespace trade_search {
const char* task_action_query_product::name() const { return "task_action_query_product"; }

task_action_query_product::result_type task_action_query_product::operator()() {
  if (is_stream_rpc()) {
    disable_response_message();
  }

  const auto& request = get_request_body();
  auto& response = get_response_body();
  auto result =
      RPC_AWAIT_CODE_RESULT(global_search_cache_manager::me()->query_product(get_shared_context(), request, response));
  if (result < 0 && response.result_code() >= 0) {
    response.set_result_code(result);
  }
  response.set_slot_id(request.slot_id());
  response.set_ttl(request.ttl());

  TRADE_SEARCH_ACTION_LOG(get_shared_context(), "Query products for request {}: {} group results, code {}",
                          protobuf_mini_dumper_get_readable(request), response.group_result_size(),
                          response.result_code());
  for (const auto& group : response.group_result()) {
    const auto& output = group.result();
    TRADE_SEARCH_ACTION_LOG(get_shared_context(),
                            "Query products for group {}: hot_sale {} products, more_info {}, custom_search {} results",
                            group.group_id(), output.hot_sale_result().info_size(),
                            output.hot_sale_result().more_info(), output.custom_search_result_size());
  }
  TASK_ACTION_RETURN_CODE(0);
}
}  // namespace trade_search
}  // namespace handle
