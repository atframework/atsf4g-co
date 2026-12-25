// Copyright 2026 atframework

#include "logic/action/task_action_get_recommend_order_ticket.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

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
#include "trade/trade_index_ulility.h"
#include "utility/protobuf_mini_dumper.h"

namespace handle {
namespace trade_search {
namespace {
static void merge_recommendations(global_order_ticket_recommend_result_group& target,
                                  global_order_ticket_recommend_result_group& source) {
  target.more_data = target.more_data || source.more_data;
  for (auto& order : source.orders) {
    target.orders.insert_or_assign(order.first, std::move(order.second));
  }
}

static bool has_enough_orders(const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule, int64_t count_limit,
                              const global_order_ticket_recommend_result_group& result) {
  return rule.count() <= 0 || result.orders.size() >= static_cast<uint64_t>(std::max(rule.count(), count_limit));
}

static void write_recommendations(atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
                                  const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
                                  global_order_ticket_recommend_result_group& result, bool by_publish_time = false) {
  output.set_min_rarity(rule.filter_rule().min_rarity());
  output.set_max_rarity(rule.filter_rule().max_rarity());
  output.set_has_more(result.more_data);
  output.mutable_order_ticket()->Reserve(static_cast<int>(result.orders.size()));
  if (!by_publish_time) {
    for (auto& order : result.orders) {
      protobuf_move_message(*output.add_order_ticket(), std::move(order.second));
    }
    return;
  }

  std::vector<std::pair<global_trade_order_ticket_recommend_score_index_key, const atfw::trade::DTradeOrderTicketMeta*>>
      sorted;
  sorted.reserve(result.orders.size());
  for (const auto& order : result.orders) {
    sorted.emplace_back(order.first, &order.second);
  }
  std::sort(sorted.begin(), sorted.end(), global_search_cache_manager::compare_order_ticket_for_search_publish_time);
  for (const auto& order : sorted) {
    protobuf_copy_message(*output.add_order_ticket(), *order.second);
  }
}
}  // namespace

const char* task_action_get_recommend_order_ticket::name() const { return "task_action_get_recommend_order_ticket"; }

task_action_get_recommend_order_ticket::result_type task_action_get_recommend_order_ticket::operator()() {
  const auto& request = get_request_body();
  const auto& query = request.query();
  auto& response = get_response_body();
  response.set_slot_id(request.slot_id());
  response.set_ttl(request.ttl());
  auto& output = *response.mutable_result();
  output.set_area_code(query.area_code());
  output.set_order_ticket_type(query.order_ticket_type());
  output.set_trade_market_id(query.trade_market_id());

  if (!atfw::trade_api::has_supported_recommend_price_modes(query)) {
    response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
    TASK_ACTION_RETURN_CODE(0);
  }

  global_search_cache_manager::recommend_order_ticket_batch_rule_map batch_rules;
  batch_rules.reserve(static_cast<size_t>(query.batch_recommend_score_rule_size()));
  for (int index = 0; index < query.batch_recommend_score_rule_size(); ++index) {
    const auto& batch = query.batch_recommend_score_rule(index);
    if (batch.rule().count() > 0) {
      // 内部按位置分配序号，回包保留调用方的 sequence（允许重复或为 0）。
      batch_rules.emplace(static_cast<uint64_t>(index) + 1, &batch);
    }
  }
  if (query.publish_new_rule().count() <= 0 && query.best_selling_amount_rule().count() <= 0 &&
      query.best_selling_price_increase_rule().count() <= 0 && batch_rules.empty()) {
    TASK_ACTION_RETURN_CODE(0);
  }

  auto& ctx = get_shared_context();
  auto manager = global_search_cache_manager::me();
  const auto& config = logic_config::me()->get_server_instance_config<atfw::trade::config::tradesvr_search_cfg>();
  constexpr size_t kDefaultGroupLimit = 4;
  const size_t group_limit =
      config.order_ticket_max_internal_groups() > 0 ? config.order_ticket_max_internal_groups() : kDefaultGroupLimit;
  const size_t available_group_count = manager->get_recommend_order_ticket_order_group_count();
  const size_t group_count = std::min(group_limit, available_group_count);
  if (group_count == 0) {
    response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }
  size_t queried_group_count = 0;
  global_order_ticket_recommend_result_data combined;
  uint64_t seed = request.random_seed();
  for (size_t group = 0; group < group_count; ++group) {
    ++queried_group_count;
    global_order_ticket_recommend_result_data result;
    auto code = RPC_AWAIT_CODE_RESULT(
        manager->recommend_order_ticket(ctx, request.slot_id(), request.ttl(), query, result, batch_rules, seed, true));
    merge_recommendations(combined.publish_new_result, result.publish_new_result);
    merge_recommendations(combined.best_selling_amount_result, result.best_selling_amount_result);
    merge_recommendations(combined.best_selling_price_increase_result, result.best_selling_price_increase_result);

    bool batch_complete = true;
    for (const auto& rule : batch_rules) {
      auto& target = combined.batch_result[rule.first];
      auto source = result.batch_result.find(rule.first);
      if (source != result.batch_result.end()) {
        target.count_limit = source->second.count_limit;
        merge_recommendations(target.result, source->second.result);
      }
      batch_complete = batch_complete && has_enough_orders(rule.second->rule(), target.count_limit, target.result);
    }
    if (code < 0) {
      response.set_result_code(code);
      break;
    }
    if (request.no_next_seed() ||
        (batch_complete &&
         has_enough_orders(query.publish_new_rule(), result.publish_new_count_limit, combined.publish_new_result) &&
         has_enough_orders(query.best_selling_amount_rule(), result.best_selling_amount_count_limit,
                           combined.best_selling_amount_result) &&
         has_enough_orders(query.best_selling_price_increase_rule(), result.best_selling_price_increase_count_limit,
                           combined.best_selling_price_increase_result))) {
      break;
    }
    seed = global_search_cache_manager::next_order_ticket_group_seed(seed, available_group_count);
  }

  if (query.publish_new_rule().count() > 0) {
    write_recommendations(*output.mutable_publish_new_result(), query.publish_new_rule(), combined.publish_new_result,
                          true);
  }
  if (query.best_selling_amount_rule().count() > 0) {
    write_recommendations(*output.mutable_best_selling_amount_result(), query.best_selling_amount_rule(),
                          combined.best_selling_amount_result);
  }
  if (query.best_selling_price_increase_rule().count() > 0) {
    write_recommendations(*output.mutable_best_selling_price_increase_result(),
                          query.best_selling_price_increase_rule(), combined.best_selling_price_increase_result);
  }
  for (int index = 0; index < query.batch_recommend_score_rule_size(); ++index) {
    const auto& rule = query.batch_recommend_score_rule(index);
    if (rule.rule().count() <= 0) {
      continue;
    }
    auto& page = *output.add_batch_recommend_score_result();
    page.set_sequence(rule.sequence());
    if (rule.has_private_data()) {
      protobuf_copy_message(*page.mutable_private_data(), rule.private_data());
    }
    write_recommendations(*page.mutable_result(), rule.rule(),
                          combined.batch_result[static_cast<uint64_t>(index) + 1].result);
  }

  TRADE_SEARCH_ACTION_LOG(
      ctx,
      "Recommend order tickets for request {}: queried {}/{} groups, code {}\n"
      "  publish_new: {} orders, has_more {}\n  best_selling_amount: {} orders, has_more {}\n"
      "  best_selling_price_increase: {} orders, has_more {}\n  batch_recommend_score: {} results",
      protobuf_mini_dumper_get_readable(request), queried_group_count, available_group_count, response.result_code(),
      output.publish_new_result().order_ticket_size(), output.publish_new_result().has_more(),
      output.best_selling_amount_result().order_ticket_size(), output.best_selling_amount_result().has_more(),
      output.best_selling_price_increase_result().order_ticket_size(),
      output.best_selling_price_increase_result().has_more(), output.batch_recommend_score_result_size());
  for (const auto& page : output.batch_recommend_score_result()) {
    const auto& result = page.result();
    TRADE_SEARCH_ACTION_LOG(ctx, "Recommend score sequence {}: rarity {} to {}, orders {}, has_more {}",
                            page.sequence(), result.min_rarity(), result.max_rarity(), result.order_ticket_size(),
                            result.has_more());
  }

  TASK_ACTION_RETURN_CODE(0);
}
}  // namespace trade_search
}  // namespace handle
