// Copyright 2026 atframework

#include "logic/action/task_action_query_standard_price_by_group.h"

#include "logic/action/trade_search_action_log.h"
#include "logic/global_search_cache_manager.h"
#include "utility/protobuf_mini_dumper.h"

namespace handle {
namespace trade_search {
const char* task_action_query_standard_price_by_group::name() const {
  return "task_action_query_standard_price_by_group";
}

task_action_query_standard_price_by_group::result_type task_action_query_standard_price_by_group::operator()() {
  if (is_stream_rpc()) {
    disable_response_message();
  }

  const auto& request = get_request_body();
  auto& response = get_response_body();
  auto result = RPC_AWAIT_CODE_RESULT(
      global_search_cache_manager::me()->query_standard_price_by_group(get_shared_context(), request, response));
  if (result < 0 && response.result_code() >= 0) {
    response.set_result_code(result);
  }
  response.set_slot_id(request.slot_id());
  response.set_ttl(request.ttl());

  TRADE_SEARCH_ACTION_LOG(get_shared_context(), "Query standard prices for request {}: {} group results, code {}",
                          protobuf_mini_dumper_get_readable(request), response.group_result_size(),
                          response.result_code());
  for (const auto& group : response.group_result()) {
    const auto& output = group.result();
    TRADE_SEARCH_ACTION_LOG(get_shared_context(), "Query standard prices for group {}: {} results", group.group_id(),
                            output.query_standard_price_result_size());
    for (const auto& price : output.query_standard_price_result()) {
      TRADE_SEARCH_ACTION_LOG(get_shared_context(),
                              "Standard price for group {}, sequence {}: {} products, has_more {}", group.group_id(),
                              price.callback_sequence(), price.basic_info_size(), price.has_more());
    }
  }
  TASK_ACTION_RETURN_CODE(0);
}
}  // namespace trade_search
}  // namespace handle
