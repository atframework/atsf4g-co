// Copyright 2026 atframework

#include "logic/action/task_action_load_product_distribution.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/com.const.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include "logic/global_index_manager.h"

namespace handle {
namespace trade_index {
const char* task_action_load_product_distribution::name() const { return "task_action_load_product_distribution"; }

task_action_load_product_distribution::result_type task_action_load_product_distribution::operator()() {
  auto& context = get_shared_context();
  auto& manager = *global_index_manager::me();
  auto& response = get_response_body();
  for (const auto& key : get_request_body().product_index_key()) {
    auto product = manager.get_product_distribution(key.order_type(), key.product_key());
    if (!product || !product->with_main_index_slot()) {
      if (response.result_code() == PROJECT_NAMESPACE_ID::err::EN_SUCCESS) {
        response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
      }
      continue;
    }

    const auto result = RPC_AWAIT_CODE_RESULT(product->await_io_task(context));
    if (result == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || result == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
      response.set_result_code(result);
      break;
    }
    if (result < 0 || !product->with_main_index_slot()) {
      if (response.result_code() == PROJECT_NAMESPACE_ID::err::EN_SUCCESS) {
        response.set_result_code(result < 0 ? result : PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
      }
      continue;
    }

    auto* summary = response.add_product_summary();
    product->dump(*summary, key.need_summary(), key.need_price_pool(), key.cycle_id());
    if (summary->cycle_id() <= 0) {
      response.mutable_product_summary()->RemoveLast();
      if (response.result_code() == PROJECT_NAMESPACE_ID::err::EN_SUCCESS) {
        response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
      }
      continue;
    }

    if (key.cycle_id() == 0) {
      const auto current_cycle_id = product->get_cycle_id(product_distribution::cycle_mode::kCurrent);
      if (current_cycle_id > 0 && current_cycle_id != summary->cycle_id()) {
        product->dump(*response.add_product_summary(), key.need_summary(), key.need_price_pool(), current_cycle_id);
      }
    }
  }

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_index
}  // namespace handle
