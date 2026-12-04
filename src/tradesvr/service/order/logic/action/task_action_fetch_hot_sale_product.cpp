// Copyright 2026 atframework

#include "logic/action/task_action_fetch_hot_sale_product.h"

#include "logic/global_order_manager.h"

namespace handle {
namespace trade_order {
const char* task_action_fetch_hot_sale_product::name() const { return "task_action_fetch_hot_sale_product"; }

task_action_fetch_hot_sale_product::result_type task_action_fetch_hot_sale_product::operator()() {
  auto& manager = *global_order_manager::me();
  manager.refresh_order_index(get_shared_context());
  set_response_code(manager.fetch_hot_sale(get_shared_context(), get_request_body(), get_response_body()));
  TASK_ACTION_RETURN_CODE(0);
}
}  // namespace trade_order
}  // namespace handle
