// Copyright 2026 atframework

#include "logic/action/task_action_query_aggregation_standard_price.h"

#include "logic/action/trade_search_action_log.h"
#include "logic/global_search_cache_manager.h"
#include "utility/protobuf_mini_dumper.h"

namespace handle {
namespace trade_search {
const char* task_action_query_aggregation_standard_price::name() const {
  return "task_action_query_aggregation_standard_price";
}

task_action_query_aggregation_standard_price::result_type task_action_query_aggregation_standard_price::operator()() {
  const auto& request = get_request_body();
  auto& response = get_response_body();
  auto result = RPC_AWAIT_CODE_RESULT(
      global_search_cache_manager::me()->query_aggregation_standard_price(get_shared_context(), request, response));
  if (result < 0 && response.result_code() >= 0) {
    response.set_result_code(result);
  }

  TRADE_SEARCH_ACTION_LOG(get_shared_context(), "Query aggregated standard prices for request {}: {} results, code {}",
                          protobuf_mini_dumper_get_readable(request),
                          response.result().query_standard_price_result_size(), response.result_code());
  for (const auto& price : response.result().query_standard_price_result()) {
    TRADE_SEARCH_ACTION_LOG(get_shared_context(), "Standard price sequence {}: {} products, has_more {}",
                            price.callback_sequence(), price.basic_info_size(), price.has_more());
  }
  TASK_ACTION_RETURN_CODE(0);
}
}  // namespace trade_search
}  // namespace handle
