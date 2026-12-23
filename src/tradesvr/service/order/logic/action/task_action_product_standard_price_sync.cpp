// Copyright 2026 atframework
// @brief Created by owent with mako-generator.py at 2026-12-02 18:47:05

#include "logic/action/task_action_product_standard_price_sync.h"

#include <utility>

#include "logic/global_order_manager.h"

ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API
task_action_product_standard_price_sync::task_action_product_standard_price_sync(dispatcher_start_data_type&& param)
    : base_type(std::move(param)) {}

ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API
task_action_product_standard_price_sync::~task_action_product_standard_price_sync() {}

ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API const char* task_action_product_standard_price_sync::name() const {
  return "task_action_product_standard_price_sync";
}

ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API task_action_product_standard_price_sync::result_type
task_action_product_standard_price_sync::operator()() {
  disable_response_message();
  TASK_ACTION_RETURN_CODE(
      global_order_manager::me()->set_product_standard_price(get_shared_context(), get_request_body()));
}

ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API int task_action_product_standard_price_sync::on_success() {
  return get_result();
}

ATFRAMEWORK_TRADE_TRADEORDERSERVICE_API int task_action_product_standard_price_sync::on_failed() {
  return get_result();
}
