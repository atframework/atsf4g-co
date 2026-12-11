// Copyright 2026 atframework

#include "logic/action/task_action_sync_product_distribution_replicate.h"

#include "logic/global_index_manager.h"

namespace handle {
namespace trade_index {
const char* task_action_sync_product_distribution_replicate::name() const {
  return "task_action_sync_product_distribution_replicate";
}

task_action_sync_product_distribution_replicate::result_type
task_action_sync_product_distribution_replicate::operator()() {
  disable_response_message();

  auto& manager = *global_index_manager::me();
  for (const auto& summary : get_request_body().product_summary()) {
    auto product = manager.get_product_distribution(summary.order_type(), summary.product_key());
    if (product && product->with_replicate_index_slot() && !product->with_main_index_slot()) {
      product->merge_order_slot(summary, true);
    }
  }

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_index
}  // namespace handle
