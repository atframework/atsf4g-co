// Copyright 2026 atframework

#include "logic/action/task_action_sync_product_distribution_order_slot.h"

#include "logic/global_index_manager.h"

namespace handle {
namespace trade_index {
const char* task_action_sync_product_distribution_order_slot::name() const {
  return "task_action_sync_product_distribution_order_slot";
}

task_action_sync_product_distribution_order_slot::result_type
task_action_sync_product_distribution_order_slot::operator()() {
  disable_response_message();

  auto& manager = *global_index_manager::me();
  for (const auto& detail : get_request_body().product_order_slot()) {
    auto product = manager.get_product_distribution(detail.order_type(), detail.product_key());
    if (product && product->with_main_index_slot()) {
      product->merge_order_slot(detail, true);
    }
  }

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_index
}  // namespace handle
