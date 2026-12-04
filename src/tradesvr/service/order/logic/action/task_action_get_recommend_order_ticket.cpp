// Copyright 2026 atframework

#include "logic/action/task_action_get_recommend_order_ticket.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_get_recommend_order_ticket::name() const { return "task_action_get_recommend_order_ticket"; }

task_action_get_recommend_order_ticket::result_type task_action_get_recommend_order_ticket::operator()() {
  const rpc_request_type& req_body = get_request_body();
  rpc_response_type& rsp_body = get_response_body();

  global_order_manager::me()->refresh_order_index(get_shared_context());

  set_response_code(
      global_order_manager::me()->recommend(get_shared_context(), req_body.query(), *rsp_body.mutable_result()));

  const auto& result = rsp_body.result();
  int64_t result_count = int64_t{result.best_selling_amount_result().order_ticket_size()} +
                         result.best_selling_price_increase_result().order_ticket_size() +
                         result.publish_new_result().order_ticket_size() +
                         result.recommend_score_result().order_ticket_size();
  for (const auto& custom_index : result.rarity_custom_index_result()) {
    result_count += custom_index.order_ticket_size();
  }
  for (const auto& batch : result.batch_result()) {
    result_count += batch.result().order_ticket_size();
  }

  global_order_manager::me()->global_metrics_increase_order_ticket_fetch_meta_counter(result_count);

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_order
}  // namespace handle
