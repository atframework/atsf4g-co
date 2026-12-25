// Copyright 2026 atframework

#include "logic/action/task_action_query.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

// clang-format off
#include "config/compiler/protobuf_prefix.h"
// clang-format on

#include "protocol/config/trade_search.config.pb.h"

// clang-format off
#include "config/compiler/protobuf_suffix.h"
// clang-format on

#include "config/logic_config.h"
#include "logic/action/trade_search_action_log.h"
#include "logic/global_search_cache_manager.h"
#include "rpc/rpc_shared_message.h"
#include "trade/sharding.h"
#include "trade/trade_index_ulility.h"
#include "utility/protobuf_mini_dumper.h"

namespace handle {
namespace trade_search {
const char* task_action_query::name() const { return "task_action_query"; }

task_action_query::result_type task_action_query::operator()() {
  const auto& request = get_request_body();
  auto& response = get_response_body();
  response.set_slot_id(request.slot_id());
  response.set_ttl(request.ttl());
  if (request.sort_by() == atfw::trade::EN_TRADE_SEARCH_SORT_BY_RECOMMEND_SCORE &&
      !atfw::trade_api::has_supported_recommend_price_modes(request.query())) {
    response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
    TASK_ACTION_RETURN_CODE(0);
  }
  if (request.count() <= 0) {
    TASK_ACTION_RETURN_CODE(0);
  }

  auto& ctx = get_shared_context();
  auto manager = global_search_cache_manager::me();
  const auto& config = logic_config::me()->get_server_instance_config<atfw::trade::config::tradesvr_search_cfg>();
  constexpr size_t kDefaultGroupLimit = 4;
  const size_t group_limit =
      config.order_ticket_max_internal_groups() > 0 ? config.order_ticket_max_internal_groups() : kDefaultGroupLimit;
  size_t available_group_count = 0;
  size_t queried_group_count = 0;

  if (request.sort_by() == atfw::trade::EN_TRADE_SEARCH_SORT_BY_RECOMMEND_SCORE) {
    constexpr uint64_t kSearchSequence = 1;
    const int64_t count =
        config.search_max_count() > 0 ? std::min(request.count(), config.search_max_count()) : request.count();
    auto query = rpc::make_shared_message<atfw::trade::DTradeRecommendOrderTicketRule>(ctx);
    query->set_area_code(request.area_code());
    query->set_order_ticket_type(request.order_type());
    query->set_trade_market_id(request.query().trade_market_id());
    auto& batch = *query->add_batch_recommend_score_rule();
    batch.set_sequence(kSearchSequence);
    batch.mutable_rule()->set_count(count);
    protobuf_copy_message(*batch.mutable_rule()->mutable_filter_rule(), request.query());

    const auto slot_type = atfw::trade_api::is_main_search_view_index_slot(request.slot_id())
                               ? atfw::trade_api::EnSearchSlotType::kMain
                               : atfw::trade_api::EnSearchSlotType::kReplicate;
    const auto recommend_slot = atfw::trade_api::get_recommend_order_ticket_random_slot(
        query->trade_market_id(), query->order_ticket_type(), slot_type);
    global_search_cache_manager::recommend_order_ticket_batch_rule_map batch_rules;
    global_order_ticket_recommend_result_group combined;
    available_group_count = manager->get_recommend_order_ticket_order_group_count();
    const size_t group_count = std::min(group_limit, available_group_count);
    if (group_count == 0) {
      response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    uint64_t seed = request.random_seed();
    for (size_t group = 0; group < group_count; ++group) {
      ++queried_group_count;
      global_order_ticket_recommend_result_data result;
      auto code = RPC_AWAIT_CODE_RESULT(manager->recommend_order_ticket(ctx, recommend_slot, request.ttl(), *query,
                                                                        result, batch_rules, seed, false));
      auto page = result.batch_result.find(kSearchSequence);
      if (page != result.batch_result.end()) {
        combined.more_data = combined.more_data || page->second.result.more_data;
        for (auto& order : page->second.result.orders) {
          combined.orders.insert_or_assign(order.first, std::move(order.second));
        }
      }
      if (code < 0) {
        response.set_result_code(code);
        break;
      }
      if (request.no_next_seed() || combined.orders.size() >= static_cast<uint64_t>(count)) {
        break;
      }
      seed = global_search_cache_manager::next_order_ticket_group_seed(seed, available_group_count);
    }

    response.set_query_has_more_data(combined.more_data || combined.orders.size() > static_cast<uint64_t>(count));
    for (auto& order : combined.orders) {
      if (response.orders_size() >= count) {
        break;
      }
      protobuf_move_message(*response.add_orders(), std::move(order.second));
    }
  } else {
    const int64_t count =
        config.search_max_count() > 0 ? std::min(request.count(), config.search_max_count()) : request.count();
    global_order_ticket_search_result_data combined;
    available_group_count = manager->get_search_order_ticket_order_group_count();
    const size_t group_count = std::min(group_limit, available_group_count);
    if (group_count == 0) {
      response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    uint64_t seed = request.random_seed();
    for (size_t group = 0; group < group_count; ++group) {
      ++queried_group_count;
      auto code = RPC_AWAIT_CODE_RESULT(manager->search_query(ctx, request, combined, seed));
      if (code < 0) {
        response.set_result_code(code);
        break;
      }
      if (combined.result_code < 0) {
        response.set_result_code(combined.result_code);
        break;
      }
      if (request.no_next_seed() || combined.orders.size() >= static_cast<uint64_t>(count)) {
        break;
      }
      seed = global_search_cache_manager::next_order_ticket_group_seed(seed, available_group_count);
    }

    response.set_query_has_more_data(combined.more_data);
    for (auto& order : combined.orders) {
      protobuf_move_message(*response.add_orders(), std::move(order.second));
    }
  }

  TRADE_SEARCH_ACTION_LOG(ctx, "Search request {}: sort_by {}, queried {}/{} groups, orders {}, more_data {}, code {}",
                          protobuf_mini_dumper_get_readable(request), static_cast<int>(request.sort_by()),
                          queried_group_count, available_group_count, response.orders_size(),
                          response.query_has_more_data(), response.result_code());
  TASK_ACTION_RETURN_CODE(0);
}
}  // namespace trade_search
}  // namespace handle
