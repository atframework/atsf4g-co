// Copyright 2026 atframework

#include "logic/action/task_action_heartbeat_product_distribution.h"

#include "logic/global_index_manager.h"
#include "rpc/rpc_context.h"

namespace handle {
namespace trade_index {
const char* task_action_heartbeat_product_distribution::name() const {
  return "task_action_heartbeat_product_distribution";
}

task_action_heartbeat_product_distribution::result_type task_action_heartbeat_product_distribution::operator()() {
  disable_response_message();

  auto& context = get_shared_context();
  auto& manager = *global_index_manager::me();
  for (const auto& heartbeat : get_request_body().product_hearteat()) {
    const auto& key = heartbeat.product_index_key();
    auto product = manager.get_product_distribution(key.order_type(), key.product_key());
    if (!product || !product->with_main_index_slot()) {
      continue;
    }

    const auto latest = product_distribution::cycle_mode::kLatest;
    const auto latest_cycle_id = product->get_cycle_id(latest);
    const auto summary_version = product->get_summary_version(latest);
    const bool sync_summary =
        summary_version > 0 && (latest_cycle_id > key.cycle_id() ||
                                (latest_cycle_id == key.cycle_id() && summary_version > heartbeat.summary_version()));
    const bool sync_price_pool = product->get_price_pool_cycle_id(latest) > heartbeat.price_pool_cycle_id();
    if (!sync_summary && !sync_price_pool) {
      continue;
    }

    rpc::context::message_holder<atfw::trade::SSTradeProductDistributionReplicateChangeSync> sync{context};
    product->dump(*sync->add_product_summary(), sync_summary, sync_price_pool, 0);
    manager.do_product_distribution_sync_one(context, get_request_node_id(), *sync);
  }

  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_index
}  // namespace handle
