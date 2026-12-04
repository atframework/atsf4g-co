// Copyright 2026 atframework
// Created by owent on 2026-11-30

#include "logic/internal_algorithm_for_order_ticket_recommend_score.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/com.const.config.pb.h>
#include <protocol/config/trade_order.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/excel_config_const_index.h>
#include <config/logic_config.h>

#include <log/log_wrapper.h>

#include <rpc/rpc_context.h>

#include <utility>
#include <vector>
#include <memory>

#include "data/order_utility.h"
#include "logic/global_order_manager.h"

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
#  define PROJECT_TRADE_DEBUG_TRACE_ORDER 1
#else
#  define PROJECT_TRADE_DEBUG_TRACE_ORDER 0
#endif

namespace {
static global_order_manager::trade_order_ticket_recommend_score_index_key get_bound_exclude(
    const atfw::trade::DTradeOrderTicketSearchBound& bound_exclude) {
  return global_order_manager::trade_order_ticket_recommend_score_index_key(bound_exclude);
}
}  // namespace

bool internal_algorithm_for_order_ticket_recommend_score::search_recommend_with_index_view(
    rpc::context& ctx, const order_ticket_recommend_score_map_type& index_set,
    const atfw::trade_api::product_label_view_key* view_key, int64_t count,
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderTicketMeta>& output,
    trade_order_ticket_recommend_score_index_key& output_bound, bool& more_data,
    const std::shared_ptr<metrics_market_data>& /*metrics_data*/) {
  auto iter = index_set.lower_bound(output_bound);

  iter = index_set.lower_bound(output_bound);
  if (iter != index_set.end()) {
    if (iter->first == output_bound) {
      ++iter;
    }
  }

  bool has_data = false;
  atfw::util::memory::strong_rc_ptr<order_ticket> last_select;
  for (; (!more_data || output.size() < count) && iter != index_set.end(); ++iter) {
    if (!iter->second) {
      continue;
    }

    if (nullptr != view_key) {
      // Price check
      if (!iter->second->check_price(view_key->get_search_rule().price_mode(), view_key->get_search_rule().min_price(),
                                     view_key->get_search_rule().max_price())) {
        continue;
      }

      // Label check
      if (!view_key->match(iter->second->get_label(), iter->second->get_label_custom_indexes())) {
        continue;
      }
    }

    has_data = true;
    if (output.size() < count) {
      iter->second->dump_meta(ctx, *output.Add());
      output_bound = iter->first;
    } else {
      // data is enough
      more_data = true;
      break;
    }
  }

  return has_data;
}

void internal_algorithm_for_order_ticket_recommend_score::recommend_by_recommend_score(
    rpc::context& ctx, global_order_manager& mgr, int32_t area_code, int32_t order_type, int32_t trade_market_id,
    global_type_index_data_type& global_index, const global_market_index_data_type& market_index_set,
    const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
    std::chrono::system_clock::time_point next_expired_timepoint,
    atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
    const std::shared_ptr<metrics_market_data>& metrics_data) {
  if (rule.count() <= output.order_ticket_size()) {
    return;
  }

  atfw::trade::EnTradePriceMode price_mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
  int64_t search_min_price = 0;
  int64_t search_max_price = -1;
  trade_order_ticket_recommend_score_index_key searched_key =
      trade_order_ticket_recommend_score_index_key::min(price_mode);

  std::unique_ptr<atfw::trade_api::product_label_view_key> view_key{nullptr};
  if (rule.has_filter_rule()) {
    atfw::trade_api::product_label_view_key::ctor_reset_options ctor_options;
    ctor_options.trade_market_id = trade_market_id;
    view_key = std::make_unique<atfw::trade_api::product_label_view_key>(ctor_options, rule.filter_rule());
    if (view_key->get_search_rule().has_bound_exclude()) {
      searched_key = get_bound_exclude(view_key->get_search_rule().bound_exclude());
    }

    price_mode = view_key->get_search_rule().price_mode();
    search_min_price = view_key->get_search_rule().min_price();
    search_max_price = view_key->get_search_rule().max_price();
  }

  // 先尝试从无限价无分页的索引查找
  bool is_finished = false;
  if (view_key && !view_key->is_page_start()) {
    atfw::trade_api::product_label_view_key view_key_page_start = view_key->make_page_start();

    is_finished = internal_recommend_by_recommend_score(
        ctx, mgr, global_index, area_code, order_type, market_index_set, rule, next_expired_timepoint, false,
        &view_key_page_start, price_mode, search_min_price, search_max_price, output, searched_key, metrics_data);

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
    FCTXLOGDEBUG(
        ctx,
        "[OWenT Debug]: recommend score from page start finished:\n\trule: {}\n\toutput_bound: (recommend_score: {}, "
        "price: {}, rarity: {}, order_ticket_id: {})",
        view_key_page_start.get_search_rule().ShortDebugString(), searched_key.recommend_score, searched_key.price,
        searched_key.rarity, searched_key.order_ticket_id);
#endif
  }
  if (!is_finished && (output.order_ticket_size() < rule.count() ||
                       (output.order_ticket_size() == rule.count() && !output.has_more()))) {
    output.set_has_more(false);
    internal_recommend_by_recommend_score(ctx, mgr, global_index, area_code, order_type, market_index_set, rule,
                                          next_expired_timepoint, true, view_key.get(), price_mode, search_min_price,
                                          search_max_price, output, searched_key, metrics_data);
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
    FCTXLOGDEBUG(ctx,
                 "[OWenT Debug]: recommend score finished:\n\trule: {}\n\toutput_bound: (recommend_score: {}, "
                 "price: {}, rarity: {}, order_ticket_id: {})",
                 rule.ShortDebugString(), searched_key.recommend_score, searched_key.price, searched_key.rarity,
                 searched_key.order_ticket_id);
#endif
  }
}

bool internal_algorithm_for_order_ticket_recommend_score::internal_recommend_by_recommend_score(
    rpc::context& ctx, global_order_manager& mgr, global_type_index_data_type& global_index, int32_t area_code,
    int32_t order_type, const global_market_index_data_type& market_index_set,
    const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
    std::chrono::system_clock::time_point next_expired_timepoint, bool allow_out_of_index_view,
    const atfw::trade_api::product_label_view_key* view_key, atfw::trade::EnTradePriceMode price_mode,
    int64_t search_min_price, int64_t search_max_price, atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
    trade_order_ticket_recommend_score_index_key& searched_key,
    const std::shared_ptr<metrics_market_data>& metrics_data) {
  // 先从视图索引中查询
  int32_t index_view_cache_max_order_count = tradesvr_order_get_service_cfg().index_view_cache_max_order_count();
  if (index_view_cache_max_order_count <= 0) {
    index_view_cache_max_order_count = 250;
  }

  int64_t count = rule.count();

  time_t now = std::chrono::system_clock::to_time_t(ctx.logical_now());
  auto metric_start_timepoint = std::chrono::steady_clock::now();

  // 优先从视图索引中查找
  do {
    if (nullptr == view_key) {
      break;
    }

    auto index_view_cache =
        global_order_manager::get_index_view_recommend_score_index(global_index, *view_key, next_expired_timepoint);
    if (!index_view_cache) {
      break;
    }
    FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view {}", view_key->get_search_rule().ShortDebugString());

    // 从已有视图里搜索要考虑分页，从搜索规则最小价格开始
    auto iter = index_view_cache->view_index.lower_bound(searched_key);
    if (iter != index_view_cache->view_index.end()) {
      // 兼容客户端使用当前价作为边界，而视图中存储的是一口价的情况。
      const auto& candidate = iter->first;
      const bool same_order = candidate.recommend_score == searched_key.recommend_score &&
                              candidate.rarity == searched_key.rarity &&
                              candidate.order_ticket_id == searched_key.order_ticket_id;
      if (candidate == searched_key ||
          (same_order && iter->second && searched_key.price == iter->second->get_current_price() &&
           candidate.order_ticket_id == iter->second->get_order_ticket_id())) {
        ++iter;
      }
    }

    // 如果索引集有后续数据（非全量cache），则需要检查索引内的数量是否够，如果不够则不能使用索引搜索
    for (; output.order_ticket_size() <= count; ++iter) {
      // 已经处理过最后一条数据，标记无后续数据（全量索引）
      if (iter == index_view_cache->view_index.end()) {
        break;
      }

      if (!iter->second) {
        continue;
      }

      // Price check
      if (!iter->second->check_price(price_mode, search_min_price, search_max_price)) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view: {} price not matched, skip",
                     iter->second->get_order_ticket_id());
#endif
        continue;
      }

      // 定时器可能延迟触发，跳过已过期商品
      if (iter->second->is_finished() || now >= iter->second->get_expire_timepoint().first) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view: {} finished", iter->second->get_order_ticket_id());
#endif
        continue;
      }

      if (!iter->second->is_trading()) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view: {} not trading",
                     iter->second->get_order_ticket_id());
#endif
        continue;
      }

      if (output.order_ticket_size() >= count) {
        output.set_has_more(true);
        break;
      }

      iter->second->dump_meta(ctx, *output.add_order_ticket());
      searched_key = iter->first;
    }

    // 如果缓存已经是全量数据，就不需要后续搜索了
    // 全量数据取决于是否缓存外有数据且是否用完缓存
    if (!index_view_cache->more_data) {
      if (metrics_data) {
        ++metrics_data->index_view_hit_count;
        if (!allow_out_of_index_view) {
          ++metrics_data->index_view_zero_page_hit_count;
        }

        auto metric_end_timepoint = std::chrono::steady_clock::now();
        metrics_data->search_index_view_cost_cpu_time_us += static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(metric_end_timepoint - metric_start_timepoint)
                .count());
      }

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: recommend from existed view {}: no more data",
                   view_key->get_search_rule().ShortDebugString());
#endif
      return true;
    }
  } while (false);

  auto metric_index_view_end_timepoint = std::chrono::steady_clock::now();
  if (metrics_data) {
    metrics_data->search_index_view_cost_cpu_time_us += static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(metric_index_view_end_timepoint - metric_start_timepoint)
            .count());
  }

  // 从价格分类索引搜索,如果该分类索引无数据则直接终止流程
  atfw::util::memory::strong_rc_ptr<index_view_recommend_score_cache_type> parent_index_view;
  // 不能来自父级视图，视图的单量是不完整的，可能会误判more_data
  const internal_algorithm_for_order_ticket_recommend_score::order_ticket_recommend_score_map_type*
      recommend_score_index = &market_index_set.recommend_score_index;
  if (nullptr != view_key) {
    recommend_score_index =
        get_global_recommend_score_index(mgr, global_index, market_index_set, *view_key, parent_index_view, false);
    if (nullptr == recommend_score_index) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view {}: no global recommend score index",
                   view_key->get_search_rule().ShortDebugString());
#endif
      return true;
    }
  }

  if (metrics_data) {
    ++metrics_data->index_view_miss_count;
    if (!allow_out_of_index_view) {
      ++metrics_data->index_view_zero_page_miss_count;
    }
  }

  // 先补全视图
  auto recommend_score_iter = recommend_score_index->begin();
  do {
    if (nullptr == view_key) {
      break;
    }

    trade_order_ticket_recommend_score_index_key view_bound =
        trade_order_ticket_recommend_score_index_key::min(atfw::trade::EnTradePriceMode::EN_TRADE_PRICE_MODE_CURRENT);
    if (view_key->get_search_rule().has_bound_exclude()) {
      view_bound = get_bound_exclude(view_key->get_search_rule().bound_exclude());
      recommend_score_iter = recommend_score_index->lower_bound(view_bound);
      if (recommend_score_iter != recommend_score_index->end() && recommend_score_iter->first == view_bound) {
        ++recommend_score_iter;
      }
    }

    int32_t index_count = 0;
    auto new_index_view_cache = global_order_manager::mutable_index_view_recommend_score_index(
        global_index, *view_key, next_expired_timepoint, metrics_data);
    if (!new_index_view_cache.second) {
      break;
    }

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
    FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view {}", view_key->get_search_rule().ShortDebugString());
#endif

    // 先重设为由后续数据，后面迭代过程如果处理到了最后会重新设置 more_data
    if (parent_index_view && parent_index_view->more_data) {
      new_index_view_cache.second->more_data = true;
    } else {
      new_index_view_cache.second->more_data = false;
    }
    order_ticket_recommend_score_map_type::size_type before_cached_order_count =
        new_index_view_cache.second->view_index.size();
    for (; recommend_score_iter != recommend_score_index->end(); ++recommend_score_iter) {
      // 迭代到最后一个，标记为全量索引
      if (!recommend_score_iter->second) {
        continue;
      }

      // 定时器可能延迟触发，跳过已过期商品
      if (recommend_score_iter->second->is_finished() ||
          now >= recommend_score_iter->second->get_expire_timepoint().first) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} is_finished",
                     recommend_score_iter->second->get_order_ticket_id());
#endif
        continue;
      }

      if (!recommend_score_iter->second->is_trading()) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} not trading",
                     recommend_score_iter->second->get_order_ticket_id());
#endif
        continue;
      }

      // 视图索引
      if (order_ticket::global_price_index_mode::kAll != recommend_score_iter->second->get_global_price_index_mode()) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} global_price_index_mode: {}",
                     recommend_score_iter->second->get_order_ticket_id(),
                     static_cast<uint32_t>(recommend_score_iter->second->get_global_price_index_mode()));
#endif
        continue;
      }

      // Price check
      if (!recommend_score_iter->second->check_price(view_key->get_search_rule().price_mode(),
                                                     view_key->get_search_rule().min_price(),
                                                     view_key->get_search_rule().max_price())) {
        continue;
      }

      // 视图规则必须匹配
      if (!view_key->match(recommend_score_iter->second->get_label(),
                         recommend_score_iter->second->get_label_custom_indexes())) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} not match label:\n{}",
                     recommend_score_iter->second->get_order_ticket_id(),
                     recommend_score_iter->second->get_label().ShortDebugString());
#endif
        continue;
      }

      if (index_count >= index_view_cache_max_order_count) {
        new_index_view_cache.second->more_data = true;
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} index_count >= index_view_cache_max_order_count",
                     recommend_score_iter->second->get_order_ticket_id());
#endif
        break;
      }

      // 补充或使用视图的stored key
      if (!recommend_score_iter->second->get_stored_global_recommend_view_index_key().is_valid()) {
        order_ticket::manager_accessor::set_stored_global_recommend_view_index_key(*recommend_score_iter->second,
                                                                                   recommend_score_iter->first);
      }
      if (recommend_score_iter->second->get_stored_global_recommend_view_index_key().is_valid()) {
        new_index_view_cache.second
            ->view_index[recommend_score_iter->second->get_stored_global_recommend_view_index_key()] =
            recommend_score_iter->second;
        ++index_count;
      }

      if (recommend_score_iter->first > searched_key) {
        searched_key = recommend_score_iter->first;

        // Price check
        if (recommend_score_iter->second->check_price(price_mode, search_min_price, search_max_price)) {
          if (output.order_ticket_size() < count) {
            recommend_score_iter->second->dump_meta(ctx, *output.add_order_ticket());
          } else {
            output.set_has_more(true);
          }
        } else {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
          FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view: {} price not matched, skip",
                       recommend_score_iter->second->get_order_ticket_id());
#endif
        }
      }

      if (output.order_ticket_size() >= count &&
          new_index_view_cache.second->view_index.size() >
              static_cast<order_ticket_recommend_score_map_type::size_type>(index_view_cache_max_order_count)) {
        break;
      }
    }

    // 存在缓存消减则必然不是全量数据
    // 之前查找没有查到end则也不是全量数据
    if (new_index_view_cache.second->view_index.size() >
        static_cast<order_ticket_recommend_score_map_type::size_type>(index_view_cache_max_order_count)) {
      new_index_view_cache.second->more_data = true;

      // 缩减视图索引存量限制
      while (new_index_view_cache.second->view_index.size() >
             static_cast<order_ticket_recommend_score_map_type::size_type>(index_view_cache_max_order_count)) {
        new_index_view_cache.second->view_index.erase(new_index_view_cache.second->view_index.rbegin()->first);
      }
    }

    if (new_index_view_cache.first) {
      FWLOGDEBUG(
          "index view (area_code={}, order_type={}, market_id={}, major_type={}, minor_type={}) cache in global "
          "index with {} indexes is created",
          area_code, order_type, view_key->get_search_rule().trade_market_id(),
          static_cast<int32_t>(view_key->get_search_rule().major_index_type()),
          static_cast<int32_t>(view_key->get_search_rule().minor_index_type()),
          new_index_view_cache.second->view_index.size());
    } else if (new_index_view_cache.second->view_index.size() > before_cached_order_count) {
      FWLOGDEBUG(
          "index view (area_code={}, order_type={}, market_id={}, major_type={}, minor_type={}) cache in global "
          "index increase index count from {} to {}",
          area_code, order_type, view_key->get_search_rule().trade_market_id(),
          static_cast<int32_t>(view_key->get_search_rule().major_index_type()),
          static_cast<int32_t>(view_key->get_search_rule().minor_index_type()), before_cached_order_count,
          new_index_view_cache.second->view_index.size());
    }

    // 如果不需要后续流程且本层视图已经处理了所有订单，那么直接返回true，终止后续不必要的查找
    if (!new_index_view_cache.second->more_data) {
      if (metrics_data) {
        auto metric_end_timepoint = std::chrono::steady_clock::now();
        metrics_data->search_fallback_index_cost_cpu_time_us +=
            static_cast<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(metric_end_timepoint -
                                                                                       metric_index_view_end_timepoint)
                                     .count());
      }

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view {}: no more data",
                   view_key->get_search_rule().ShortDebugString());
#endif
      return true;
    }
  } while (false);

  // 接下来，继续补全剩余的商品存量
  if (!allow_out_of_index_view) {
    if (metrics_data) {
      auto metric_end_timepoint = std::chrono::steady_clock::now();
      metrics_data->search_fallback_index_cost_cpu_time_us += static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(metric_end_timepoint - metric_index_view_end_timepoint)
              .count());
    }

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
    if (nullptr == view_key) {
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from index without allow_out_of_index_view");
    } else {
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} without allow_out_of_index_view",
                   view_key->get_search_rule().ShortDebugString());
    }
#endif
    return false;
  }

  if (recommend_score_iter != recommend_score_index->end() && searched_key > recommend_score_iter->first) {
    recommend_score_iter = recommend_score_index->lower_bound(searched_key);
    if (recommend_score_iter != recommend_score_index->end() && searched_key == recommend_score_iter->first) {
      ++recommend_score_iter;
    }
  }

  for (; recommend_score_iter != recommend_score_index->end(); ++recommend_score_iter) {
    // 迭代到最后一个
    if (!recommend_score_iter->second) {
      continue;
    }

    // 定时器可能延迟触发，跳过已过期商品
    if (recommend_score_iter->second->is_finished() ||
        now >= recommend_score_iter->second->get_expire_timepoint().first) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} is_finished",
                   recommend_score_iter->second->get_order_ticket_id());
#endif
      continue;
    }

    if (!recommend_score_iter->second->is_trading()) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} not trading",
                   recommend_score_iter->second->get_order_ticket_id());
#endif
      continue;
    }

    // Price check
    if (!recommend_score_iter->second->check_price(price_mode, search_min_price, search_max_price)) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} price checking",
                   recommend_score_iter->second->get_order_ticket_id(),
                   recommend_score_iter->second->get_label().ShortDebugString());
#endif
      continue;
    }

    // 视图规则必须匹配
    if (nullptr != view_key && !view_key->match(recommend_score_iter->second->get_label(),
                         recommend_score_iter->second->get_label_custom_indexes())) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} not match label:\n{}",
                   recommend_score_iter->second->get_order_ticket_id(),
                   recommend_score_iter->second->get_label().ShortDebugString());
#endif
      continue;
    }

    if (output.order_ticket_size() >= count) {
      output.set_has_more(true);
      break;
    }

    recommend_score_iter->second->dump_meta(ctx, *output.add_order_ticket());
    searched_key = recommend_score_iter->first;
  }

  if (metrics_data) {
    auto metric_end_timepoint = std::chrono::steady_clock::now();
    metrics_data->search_fallback_index_cost_cpu_time_us += static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(metric_end_timepoint - metric_index_view_end_timepoint)
            .count());
  }
  return true;
}

void internal_algorithm_for_order_ticket_recommend_score::recommend_by_publish_new(
    rpc::context& ctx, global_order_manager& /*mgr*/, const global_market_index_data_type& market_index_set,
    int32_t trade_market_id, const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
    atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
    const std::shared_ptr<metrics_market_data>& metrics_data) {
  if (rule.count() <= output.order_ticket_size()) {
    return;
  }

  std::unique_ptr<atfw::trade_api::product_label_view_key> view_key{nullptr};
  const atfw::trade::DTradeOrderTicketSearchBound* previous_page_bound = nullptr;
  if (rule.has_filter_rule()) {
    atfw::trade_api::product_label_view_key::ctor_reset_options ctor_options;
    ctor_options.trade_market_id = trade_market_id;
    view_key = std::make_unique<atfw::trade_api::product_label_view_key>(ctor_options, rule.filter_rule());
    if (view_key->get_search_rule().has_bound_exclude()) {
      previous_page_bound = &view_key->get_search_rule().bound_exclude();
    }
  }

  bool more_data = false;

  // 按上架时间和稀有度，从后往前找
  for (auto iter_timepoint = market_index_set.recommend_publish_new_index.rbegin();
       (!more_data || output.order_ticket_size() < rule.count()) &&
       iter_timepoint != market_index_set.recommend_publish_new_index.rend();
       ++iter_timepoint) {
    for (auto iter_rarity = iter_timepoint->second.rbegin();
         (!more_data || output.order_ticket_size() < rule.count()) && iter_rarity != iter_timepoint->second.rend();
         ++iter_rarity) {
      trade_order_ticket_recommend_score_index_key output_bound =
          trade_order_ticket_recommend_score_index_key::min(atfw::trade::EnTradePriceMode::EN_TRADE_PRICE_MODE_CURRENT);
      if (nullptr != previous_page_bound) {
        output_bound = get_bound_exclude(*previous_page_bound);
      }

      search_recommend_with_index_view(ctx, iter_rarity->second, view_key.get(), rule.count(),
                                       *output.mutable_order_ticket(), output_bound, more_data, metrics_data);
    }
  }

  output.set_has_more(more_data);
}

void internal_algorithm_for_order_ticket_recommend_score::recommend_by_best_selling_amount(
    rpc::context& ctx, global_order_manager& /*mgr*/,
    const ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>& best_selling_set,
    const global_market_index_data_type& /*market_index_set*/, int32_t trade_market_id,
    const global_type_index_data_type& type_index_set, const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
    atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
    const std::shared_ptr<metrics_market_data>& /*metrics_data*/) {
  // 热销（销量）推荐

  std::unique_ptr<atfw::trade_api::product_label_view_key> view_key{nullptr};
  trade_order_ticket_recommend_score_index_key search_bound =
      trade_order_ticket_recommend_score_index_key::min(atfw::trade::EnTradePriceMode::EN_TRADE_PRICE_MODE_CURRENT);
  if (rule.has_filter_rule()) {
    atfw::trade_api::product_label_view_key::ctor_reset_options ctor_options;
    ctor_options.trade_market_id = trade_market_id;
    view_key = std::make_unique<atfw::trade_api::product_label_view_key>(ctor_options, rule.filter_rule());
    if (view_key->get_search_rule().has_bound_exclude()) {
      search_bound = trade_order_ticket_recommend_score_index_key{view_key->get_search_rule().bound_exclude()};
    }
  }

  int64_t product_count = rule.count();
  bool more = true;
  uint32_t trade_market_product_best_selling_count =
      excel::get_const_config().trade_market_product_best_selling_count();
  if (trade_market_product_best_selling_count <= 0) {
    trade_market_product_best_selling_count = 20;
  }

  std::vector<
      std::pair<const order_ticket_recommend_score_map_type*, order_ticket_recommend_score_map_type::const_iterator>>
      select_products;
  select_products.reserve(static_cast<size_t>(best_selling_set.size()));

  {
    uint32_t scan_count = 0;
    for (const auto& product_info : best_selling_set) {
      if (scan_count >= trade_market_product_best_selling_count) {
        break;
      }

      auto iter_product_index = type_index_set.product_recommend_score_index.find(product_info);
      if (iter_product_index == type_index_set.product_recommend_score_index.end()) {
        continue;
      }
      if (!iter_product_index->second) {
        continue;
      }
      if (iter_product_index->second->empty()) {
        continue;
      }

      ++scan_count;
      auto start_iter = iter_product_index->second->lower_bound(search_bound);
      if (start_iter != iter_product_index->second->end() && start_iter->first == search_bound) {
        ++start_iter;
      }
      select_products.emplace_back(iter_product_index->second.get(), start_iter);
    }
  }

  while (more && output.order_ticket_size() < product_count) {
    bool has_data = false;
    for (auto& select_product : select_products) {
      if (select_product.second == select_product.first->end()) {
        continue;
      }
      if (!select_product.second->second) {
        continue;
      }

      if (nullptr != view_key) {
        // Price check
        if (!select_product.second->second->check_price(view_key->get_search_rule().price_mode(),
                                                        view_key->get_search_rule().min_price(),
                                                        view_key->get_search_rule().max_price())) {
          continue;
        }

        // Label check
        if (!view_key->match(select_product.second->second->get_label(),
                         select_product.second->second->get_label_custom_indexes())) {
          continue;
        }
      }

      select_product.second->second->dump_meta(ctx, *output.add_order_ticket());
      has_data = true;
    }

    if (!has_data) {
      more = false;
    }
  }

  output.set_has_more(more);
}

void internal_algorithm_for_order_ticket_recommend_score::recommend_by_best_selling_price_increase(
    rpc::context& ctx, global_order_manager& /*mgr*/,
    const ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>& best_selling_set,
    const global_market_index_data_type& /*market_index_set*/, int32_t trade_market_id,
    const global_type_index_data_type& type_index_set, const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
    atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
    const std::shared_ptr<metrics_market_data>& /*metrics_data*/) {
  // 热销（提价）推荐

  std::unique_ptr<atfw::trade_api::product_label_view_key> view_key{nullptr};
  trade_order_ticket_recommend_score_index_key search_bound =
      trade_order_ticket_recommend_score_index_key::min(atfw::trade::EnTradePriceMode::EN_TRADE_PRICE_MODE_CURRENT);
  if (rule.has_filter_rule()) {
    atfw::trade_api::product_label_view_key::ctor_reset_options ctor_options;
    ctor_options.trade_market_id = trade_market_id;
    view_key = std::make_unique<atfw::trade_api::product_label_view_key>(ctor_options, rule.filter_rule());
    if (view_key->get_search_rule().has_bound_exclude()) {
      search_bound = trade_order_ticket_recommend_score_index_key{view_key->get_search_rule().bound_exclude()};
    }
  }

  int64_t product_count = rule.count();
  bool more = true;
  uint32_t trade_market_product_price_increase_count =
      excel::get_const_config().trade_market_product_price_increase_count();
  if (trade_market_product_price_increase_count <= 0) {
    trade_market_product_price_increase_count = 20;
  }

  std::vector<
      std::pair<const order_ticket_recommend_score_map_type*, order_ticket_recommend_score_map_type::const_iterator>>
      select_products;
  select_products.reserve(static_cast<size_t>(best_selling_set.size()));

  {
    uint32_t scan_count = 0;
    for (const auto& product_info : best_selling_set) {
      if (scan_count >= trade_market_product_price_increase_count) {
        break;
      }

      auto iter_product_index = type_index_set.product_recommend_score_index.find(product_info);
      if (iter_product_index == type_index_set.product_recommend_score_index.end()) {
        continue;
      }
      if (!iter_product_index->second) {
        continue;
      }
      if (iter_product_index->second->empty()) {
        continue;
      }

      ++scan_count;
      auto start_iter = iter_product_index->second->lower_bound(search_bound);
      if (start_iter != iter_product_index->second->end() && start_iter->first == search_bound) {
        ++start_iter;
      }
      select_products.emplace_back(iter_product_index->second.get(), start_iter);
    }
  }

  while (more && output.order_ticket_size() < product_count) {
    bool has_data = false;
    for (auto& select_product : select_products) {
      if (select_product.second == select_product.first->end()) {
        continue;
      }
      if (!select_product.second->second) {
        continue;
      }

      if (nullptr != view_key) {
        // Price check
        if (!select_product.second->second->check_price(view_key->get_search_rule().price_mode(),
                                                        view_key->get_search_rule().min_price(),
                                                        view_key->get_search_rule().max_price())) {
          continue;
        }

        // Label check
        if (!view_key->match(select_product.second->second->get_label(),
                         select_product.second->second->get_label_custom_indexes())) {
          continue;
        }
      }

      select_product.second->second->dump_meta(ctx, *output.add_order_ticket());
      has_data = true;
    }

    if (!has_data) {
      more = false;
    }
  }

  output.set_has_more(more);
}

void internal_algorithm_for_order_ticket_recommend_score::recommend_by_rarity_custom_index(
    rpc::context& ctx, global_order_manager& /*mgr*/, const global_market_index_data_type& market_index_set,
    int32_t trade_market_id, const atfw::trade::DTradeRecommendOrderTicketRarityCustomIndexTypeRule& rule,
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeRecommendOrderTicketRarityCustomIndexTypeResult>& output,
    const std::shared_ptr<metrics_market_data>& metrics_data) {
  if (!rule.has_filter_rule() || rule.filter_rule().custom_index_type_size() == 0) {
    return;
  }

  atfw::trade_api::product_label_view_key::ctor_reset_options ctor_options;
  ctor_options.trade_market_id = trade_market_id;
  atfw::trade_api::product_label_view_key view_key{ctor_options, rule.filter_rule()};
  const auto& filter_rule = view_key.get_search_rule();
  const auto& first_custom_index = filter_rule.custom_index_type(0);

  auto& output_group = *output.Add();
  output_group.set_min_rarity(filter_rule.min_rarity());
  output_group.set_max_rarity(filter_rule.max_rarity());
  *output_group.mutable_custom_index_type() = first_custom_index;

  int64_t start_rarity = filter_rule.max_rarity();
  int64_t end_rarity = filter_rule.min_rarity();
  if (start_rarity <= 0 || end_rarity <= 0) {
    for (const auto& rarity_pair : market_index_set.recommend_rarity_recommend_score_index) {
      if (rarity_pair.first > start_rarity) {
        start_rarity = rarity_pair.first;
      }
      if (end_rarity <= 0 || end_rarity > rarity_pair.first) {
        end_rarity = rarity_pair.first;
      }
    }
  }

  bool more_data = false;
  trade_order_ticket_recommend_score_index_key initial_output_bound =
      trade_order_ticket_recommend_score_index_key::min(atfw::trade::EnTradePriceMode::EN_TRADE_PRICE_MODE_CURRENT);
  if (filter_rule.has_bound_exclude()) {
    initial_output_bound = get_bound_exclude(filter_rule.bound_exclude());
  }

  auto search_index = [&](const order_ticket_recommend_score_map_type* index_set) {
    if (index_set == nullptr) {
      return;
    }
    auto output_bound = initial_output_bound;
    search_recommend_with_index_view(ctx, *index_set, &view_key, rule.count(), *output_group.mutable_order_ticket(),
                                     output_bound, more_data, metrics_data);
  };

  // 不同类型的自定义索引是 AND 关系。首个单值索引只用于缩小候选集,其余条件仍由 view_key 完整检查。
  if (first_custom_index.type_value_size() == 1) {
    auto iter_custom_type =
        market_index_set.recommend_rarity_custom_recommend_score_index.find(first_custom_index.type_id());
    if (iter_custom_type != market_index_set.recommend_rarity_custom_recommend_score_index.end()) {
      for (int64_t select_rarity = start_rarity;
           (!more_data || output_group.order_ticket_size() < rule.count()) && select_rarity >= end_rarity &&
           select_rarity > 0;
           --select_rarity) {
        search_index(internal_find_index_l2(iter_custom_type->second, static_cast<int32_t>(select_rarity),
                                            first_custom_index.type_value(0)));
      }
    }
  } else {
    // 同类型多个值是 OR 关系,不能只用其中一个值作为候选集。
    for (int64_t select_rarity = start_rarity;
         (!more_data || output_group.order_ticket_size() < rule.count()) && select_rarity >= end_rarity &&
         select_rarity > 0;
         --select_rarity) {
      search_index(internal_find_index_l1(market_index_set.recommend_rarity_recommend_score_index, select_rarity));
    }
  }

  output_group.set_has_more(more_data);
}

const internal_algorithm_for_order_ticket_recommend_score::order_ticket_recommend_score_map_type*
internal_algorithm_for_order_ticket_recommend_score::internal_find_index_l1(
    const order_ticket_label_one_type_recommend_score_map_type& source, int64_t l1_key) {
  auto index_iter = source.find(l1_key);
  if (index_iter == source.end()) {
    return nullptr;
  }

  return index_iter->second.get();
}

const internal_algorithm_for_order_ticket_recommend_score::order_ticket_recommend_score_map_type*
internal_algorithm_for_order_ticket_recommend_score::internal_find_index_l2(
    const order_ticket_label_two_types_recommend_score_map_type& source, int32_t l1_key, int64_t l2_key) {
  auto index_iter_l1 = source.find(l1_key);
  if (index_iter_l1 == source.end()) {
    return nullptr;
  }
  if (!index_iter_l1->second) {
    return nullptr;
  }

  return internal_find_index_l1(*index_iter_l1->second, l2_key);
}

const internal_algorithm_for_order_ticket_recommend_score::order_ticket_recommend_score_map_type*
internal_algorithm_for_order_ticket_recommend_score::get_global_recommend_score_index(
    global_order_manager& /*mgr*/, global_type_index_data_type& global_index,
    const global_market_index_data_type& market_index_set, const atfw::trade_api::product_label_view_key& view_key,
    atfw::util::memory::strong_rc_ptr<index_view_recommend_score_cache_type>& parent_index_view_lifetime,
    bool allow_from_index_view) {
  // 优先匹配子视图，可以大幅降低搜索量
  parent_index_view_lifetime.reset();
  if (allow_from_index_view) {
    for (auto& index_view : global_index.index_view_recommend_score_index) {
      if (!index_view.second) {
        continue;
      }

      // 子视图总是后创建，最小子视图时搜索量最小的
      if ((!parent_index_view_lifetime ||
           index_view.second->expired_timepoint > parent_index_view_lifetime->expired_timepoint) &&
          index_view.first.check_subview(view_key, true)) {
        parent_index_view_lifetime = index_view.second;

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FWLOGDEBUG("[OWenT Debug]: subview ->\n parent -> {}\n child -> {}",
                   index_view.first.get_search_rule().ShortDebugString(),
                   view_key.get_search_rule().ShortDebugString());
#endif
      }
    }
    if (parent_index_view_lifetime) {
      return &parent_index_view_lifetime->view_index;
    }
  }

  const auto& search_rule = view_key.get_search_rule();
  int32_t rarity = 0;
  if (search_rule.min_rarity() > 0 && search_rule.min_rarity() == search_rule.max_rarity()) {
    rarity = search_rule.min_rarity();
  }

  // 首个单值自定义索引可以缩小候选集;其余自定义条件仍由完整匹配检查。
  if (search_rule.custom_index_type_size() > 0) {
    const auto& custom_index = search_rule.custom_index_type(0);
    if (custom_index.type_value_size() == 1) {
      if (rarity > 0) {
        auto custom_type_iter =
            market_index_set.recommend_rarity_custom_recommend_score_index.find(custom_index.type_id());
        if (custom_type_iter == market_index_set.recommend_rarity_custom_recommend_score_index.end()) {
          return nullptr;
        }
        return internal_find_index_l2(custom_type_iter->second, rarity, custom_index.type_value(0));
      }

      auto custom_type_iter = market_index_set.recommend_custom_recommend_score_index.find(custom_index.type_id());
      if (custom_type_iter == market_index_set.recommend_custom_recommend_score_index.end()) {
        return nullptr;
      }
      return internal_find_index_l1(custom_type_iter->second, custom_index.type_value(0));
    }
  }

  // 1层索引 - (minor_index_type)
  if (search_rule.minor_index_type() != 0) {
    return internal_find_index_l1(market_index_set.recommend_minor_index_type_recommend_score_index,
                                  search_rule.minor_index_type());
  }

  // 1层索引 - 稀有度
  if (rarity > 0) {
    return internal_find_index_l1(market_index_set.recommend_rarity_recommend_score_index, rarity);
  }

  // 1层索引 - (major_index_type)
  if (search_rule.major_index_type() != 0) {
    return internal_find_index_l1(market_index_set.recommend_major_index_type_recommend_score_index,
                                  search_rule.major_index_type());
  }

  return &market_index_set.recommend_score_index;
}

int32_t internal_algorithm_for_order_ticket_recommend_score::internal_remove_index_l1(
    order_ticket_label_one_type_recommend_score_map_type& source, int64_t l1_key,
    const trade_order_ticket_recommend_score_index_key& index_key) {
  auto iter = source.find(l1_key);
  if (iter == source.end()) {
    return 0;
  }
  if (!iter->second) {
    source.erase(l1_key);
    return 0;
  }

  if (iter->second->erase(index_key) > 0) {
    return 1;
  }

  return 0;
}

int32_t internal_algorithm_for_order_ticket_recommend_score::internal_remove_index_l2(
    order_ticket_label_two_types_recommend_score_map_type& source, int32_t l1_key, int64_t l2_key,
    const trade_order_ticket_recommend_score_index_key& index_key) {
  auto iter = source.find(l1_key);
  if (iter == source.end()) {
    return 0;
  }
  auto* index = iter->second.get();
  if (index == nullptr) {
    source.erase(l1_key);
    return 0;
  }

  if (internal_remove_index_l1(*index, l2_key, index_key) > 0) {
    if (index->empty()) {
      source.erase(l1_key);
    }

    return 1;
  }
  return 0;
}

int32_t internal_algorithm_for_order_ticket_recommend_score::internal_add_index_l1(
    order_ticket_label_one_type_recommend_score_map_type& source, int64_t l1_key,
    const trade_order_ticket_recommend_score_index_key& index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return 0;
  }

  auto& l1_index = source[l1_key];
  if (!l1_index) {
    l1_index = atfw::memory::stl::make_strong_rc<order_ticket_recommend_score_map_type>();
  }
  if (!l1_index) {
    return 0;
  }

  auto& ptr = (*l1_index)[index_key];
  if (ptr != order_ticket_ptr) {
    ptr = order_ticket_ptr;
    return 1;
  }

  return 0;
}

int32_t internal_algorithm_for_order_ticket_recommend_score::internal_add_index_l2(
    order_ticket_label_two_types_recommend_score_map_type& source, int32_t l1_key, int64_t l2_key,
    const trade_order_ticket_recommend_score_index_key& index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  auto& l1_index = source[l1_key];
  if (!l1_index) {
    l1_index = atfw::memory::stl::make_strong_rc<order_ticket_label_one_type_recommend_score_map_type>();
  }
  if (!l1_index) {
    return 0;
  }

  return internal_add_index_l1(*l1_index, l2_key, index_key, order_ticket_ptr);
}

std::pair<int32_t, int32_t>
internal_algorithm_for_order_ticket_recommend_score::remove_order_ticket_global_recommend_index(
    rpc::context& /*ctx*/, global_order_manager& /*mgr*/,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr, bool allow_recommend_index,
    global_market_index_data_type* market_index_ptr, global_type_index_data_type* type_index_set) {
  int32_t remove_index_counter = 0;
  int32_t remove_view_counter = 0;
  if (!order_ticket_ptr) {
    return {remove_index_counter, remove_view_counter};
  }

  auto previous_index = order_ticket_ptr->get_stored_global_recommend_score_index();
  auto current_index = order_ticket_ptr->get_recommend_score_index();
  int32_t previous_rarity = order_ticket_ptr->get_stored_global_recommend_rarity_index();
  int32_t current_rarity = order_ticket_ptr->get_label_rarity();
  atfw::trade_api::trade_order_ticket_recommend_score_index_key previous_view_index_key =
      order_ticket_ptr->get_stored_global_recommend_view_index_key();
  atfw::trade_api::trade_order_ticket_recommend_score_index_key current_view_index_key = current_index;
  atfw::trade::DTradeMarketProductKey product_key = order_ticket_ptr->get_product_key();

  // 移除老索引
  bool remove_old_recommend_score =
      previous_index.is_valid() && (previous_index != current_index || !allow_recommend_index);
  bool remove_old_rarity = previous_rarity > 0 && (previous_rarity != current_rarity || !allow_recommend_index);
  bool remove_old_view_index_key = previous_view_index_key.is_valid() &&
                                   (previous_view_index_key != current_view_index_key || !allow_recommend_index);

  FWLOGDEBUG(
      "[chenxuma DEBUG] previous_index is {}:{}:{}:{}, current_index is {}:{}:{}:{}, remove_old_recommend_score {}, "
      "remove_old_view_index_key {}",
      previous_index.recommend_score, previous_index.order_ticket_id, previous_index.price, previous_index.rarity,
      current_index.recommend_score, current_index.order_ticket_id, current_index.price, current_index.rarity,
      remove_old_recommend_score, remove_old_view_index_key);

  if (!remove_old_recommend_score && !remove_old_rarity && !remove_old_view_index_key) {
    return {remove_index_counter, remove_view_counter};
  }

  // 基础
  if (remove_old_recommend_score) {
    if (nullptr != market_index_ptr && market_index_ptr->recommend_score_index.erase(previous_index) > 0) {
      ++remove_index_counter;
    }

    // 商品维度索引
    auto iter_recommend_score_product = type_index_set->product_recommend_score_index.find(product_key);
    if (iter_recommend_score_product != type_index_set->product_recommend_score_index.end()) {
      if (iter_recommend_score_product->second) {
        if (iter_recommend_score_product->second->erase(previous_index) > 0) {
          ++remove_index_counter;
        }
        if (iter_recommend_score_product->second->empty()) {
          type_index_set->product_recommend_score_index.erase(iter_recommend_score_product);
        }
      }
    }

    if (market_index_ptr != nullptr) {
      // minor_index_type
      if (internal_remove_index_l1(market_index_ptr->recommend_minor_index_type_recommend_score_index,
                                   order_ticket_ptr->get_label().minor_index_type(), previous_index)) {
        ++remove_index_counter;
      }
      // major_index_type
      if (internal_remove_index_l1(market_index_ptr->recommend_major_index_type_recommend_score_index,
                                   order_ticket_ptr->get_label().major_index_type(), previous_index)) {
        ++remove_index_counter;
      }
    }
  }

  // 推荐位 - 稀有度
  do {
    if (nullptr == market_index_ptr || !remove_old_rarity) {
      break;
    }

    if (internal_remove_index_l1(market_index_ptr->recommend_rarity_recommend_score_index, previous_rarity,
                                 previous_index)) {
      ++remove_index_counter;
    }
  } while (false);

  // 推荐位 - 自定义索引
  if (remove_old_recommend_score || remove_old_rarity) {
    for (const auto& custom_index : order_ticket_ptr->get_label_custom_indexes()) {
      int32_t custom_index_type = custom_index.first;
      if (!order_ticket_ptr->get_stored_global_recommend_custom_index(custom_index_type)) {
        continue;
      }

      if (nullptr != market_index_ptr) {
        auto custom_values = gsl::make_span(custom_index.second);
        if (remove_old_recommend_score) {
          auto iter_custom_type = market_index_ptr->recommend_custom_recommend_score_index.find(custom_index_type);
          if (iter_custom_type != market_index_ptr->recommend_custom_recommend_score_index.end()) {
            remove_index_counter +=
                internal_remove_index_l1_range(iter_custom_type->second, custom_values, previous_index);
            if (iter_custom_type->second.empty()) {
              market_index_ptr->recommend_custom_recommend_score_index.erase(iter_custom_type);
            }
          }
        }

        auto iter_rarity_custom_type =
            market_index_ptr->recommend_rarity_custom_recommend_score_index.find(custom_index_type);
        if (iter_rarity_custom_type != market_index_ptr->recommend_rarity_custom_recommend_score_index.end()) {
          remove_index_counter += internal_remove_index_l2_range(iter_rarity_custom_type->second, previous_rarity,
                                                                 custom_values, previous_index);
          if (iter_rarity_custom_type->second.empty()) {
            market_index_ptr->recommend_rarity_custom_recommend_score_index.erase(iter_rarity_custom_type);
          }
        }
      }

      order_ticket::manager_accessor::set_stored_global_recommend_custom_index(*order_ticket_ptr, custom_index_type,
                                                                               false);
    }
  }

  // 从视图索引中删除
  if (nullptr != type_index_set && remove_old_view_index_key) {
    for (auto& index_view_cache : type_index_set->index_view_recommend_score_index) {
      if (index_view_cache.first.get_search_rule().trade_market_id() != order_ticket_ptr->get_trade_market_id()) {
        continue;
      }

      // Price check
      if (index_view_cache.first.get_search_rule().min_price() >= 0 &&
          previous_view_index_key.price < index_view_cache.first.get_search_rule().min_price()) {
        continue;
      }
      if (index_view_cache.first.get_search_rule().max_price() >= 0 &&
          previous_view_index_key.price > index_view_cache.first.get_search_rule().max_price()) {
        continue;
      }

      if (index_view_cache.first.match(order_ticket_ptr->get_label(), order_ticket_ptr->get_label_custom_indexes())) {
        if (index_view_cache.second) {
          FWLOGDEBUG(
              "[chenxuma DEBUG] try to remove index_view_recommend_score_index previous_view_index_key {}:{}:{}:{}",
              previous_view_index_key.recommend_score, previous_view_index_key.order_ticket_id,
              previous_view_index_key.price, previous_view_index_key.rarity);
          if (index_view_cache.second->view_index.erase(previous_view_index_key) > 0) {
            ++remove_view_counter;
          }
        }
      }
    }
  }

  FWLOGDEBUG("[chenxuma DEBUG] try to reset stored_global_recommend_score_index {}",
             order_ticket_ptr->get_order_ticket_id());
  if (remove_old_recommend_score) {
    order_ticket::manager_accessor::set_stored_global_recommend_score_index(
        *order_ticket_ptr, order_ticket::get_invalid_recommend_score_index());
    FWLOGDEBUG("[chenxuma DEBUG] reset stored_global_recommend_score_index {} success",
               order_ticket_ptr->get_order_ticket_id());
  }

  if (remove_old_rarity) {
    order_ticket::manager_accessor::set_stored_global_recommend_rarity_index(*order_ticket_ptr, -1);
  }

  if (remove_old_view_index_key) {
    order_ticket::manager_accessor::set_stored_global_recommend_view_index_key(
        *order_ticket_ptr, order_ticket::get_invalid_recommend_score_index());
  }

  return {remove_index_counter, remove_view_counter};
}

std::pair<int32_t, int32_t>
internal_algorithm_for_order_ticket_recommend_score::add_order_ticket_global_recommend_index(
    rpc::context& /*ctx*/, global_order_manager& /*mgr*/,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr, bool allow_recommend_index,
    global_market_index_data_type* market_index_ptr, global_type_index_data_type* type_index_set) {
  int32_t insert_index_counter = 0;
  int32_t insert_view_counter = 0;

  if (!allow_recommend_index) {
    return {insert_index_counter, insert_view_counter};
  }

  if (!order_ticket_ptr) {
    return {insert_index_counter, insert_view_counter};
  }

  auto current_index = order_ticket_ptr->get_recommend_score_index();
  int32_t current_rarity = order_ticket_ptr->get_label_rarity();
  atfw::trade::DTradeMarketProductKey product_key = order_ticket_ptr->get_product_key();

  if (!current_index.is_valid()) {
    return {insert_index_counter, insert_view_counter};
  }
  atfw::trade_api::trade_order_ticket_recommend_score_index_key current_view_index_key = current_index;

  bool add_rarity = false;
  bool add_view_index_price = false;
  using global_price_index_mode = order_ticket::global_price_index_mode;
  global_price_index_mode index_mode = order_ticket_ptr->get_global_price_index_mode();

  // 增加新索引 - 基础
  do {
    if (global_price_index_mode::kNone == index_mode) {
      break;
    }

    if (product_key.trade_product_id() <= 0 || product_key.trade_market_id() <= 0) {
      break;
    }

    // 商品维度索引
    auto& recommend_score_product = type_index_set->product_recommend_score_index[product_key];
    if (!recommend_score_product) {
      recommend_score_product = atfw::memory::stl::make_strong_rc<order_ticket_recommend_score_map_type>();
    }
    if (recommend_score_product) {
      auto& ptr = (*recommend_score_product)[current_index];
      if (ptr != order_ticket_ptr) {
        ptr = order_ticket_ptr;
        ++insert_index_counter;
      }
    }
  } while (false);

  // 推荐位 - 市场推荐分
  do {
    if (global_price_index_mode::kAll != index_mode || (market_index_ptr == nullptr)) {
      break;
    }

    auto& ptr = market_index_ptr->recommend_score_index[current_index];
    if (ptr != order_ticket_ptr) {
      ptr = order_ticket_ptr;
      ++insert_index_counter;
    }
  } while (false);

  // 推荐位 - minor_index_type/major_index_type
  do {
    if (global_price_index_mode::kAll != index_mode || (market_index_ptr == nullptr)) {
      break;
    }

    insert_index_counter +=
        internal_add_index_l1(market_index_ptr->recommend_minor_index_type_recommend_score_index,
                              order_ticket_ptr->get_label().minor_index_type(), current_index, order_ticket_ptr);
    insert_index_counter +=
        internal_add_index_l1(market_index_ptr->recommend_major_index_type_recommend_score_index,
                              order_ticket_ptr->get_label().major_index_type(), current_index, order_ticket_ptr);
  } while (false);

  // 推荐位 - 稀有度
  do {
    if (global_price_index_mode::kAll != index_mode || (market_index_ptr == nullptr) || current_rarity <= 0) {
      break;
    }
    add_rarity = true;

    insert_index_counter += internal_add_index_l1(market_index_ptr->recommend_rarity_recommend_score_index,
                                                  current_rarity, current_index, order_ticket_ptr);
  } while (false);

  // 推荐位 - 自定义索引
  do {
    if (global_price_index_mode::kAll != index_mode || (market_index_ptr == nullptr)) {
      break;
    }

    for (const auto& custom_index : order_ticket_ptr->get_label_custom_indexes()) {
      int32_t custom_index_type = custom_index.first;
      if (custom_index.second.empty()) {
        continue;
      }

      auto custom_values = gsl::make_span(custom_index.second);
      insert_index_counter +=
          internal_add_index_l1_range(market_index_ptr->recommend_custom_recommend_score_index[custom_index_type],
                                      custom_values, current_index, order_ticket_ptr);

      if (current_rarity > 0) {
        insert_index_counter += internal_add_index_l2_range(
            market_index_ptr->recommend_rarity_custom_recommend_score_index[custom_index_type], current_rarity,
            custom_values, current_index, order_ticket_ptr);
      }

      order_ticket::manager_accessor::set_stored_global_recommend_custom_index(*order_ticket_ptr, custom_index_type,
                                                                               true);
    }
  } while (false);

  // 添加到视图索引
  int32_t index_view_cache_max_order_count = tradesvr_order_get_service_cfg().index_view_cache_max_order_count();
  if (index_view_cache_max_order_count <= 0) {
    index_view_cache_max_order_count = 250;
  }
  if (global_price_index_mode::kAll == index_mode && nullptr != type_index_set && current_view_index_key.is_valid()) {
    for (auto& index_view_cache : type_index_set->index_view_recommend_score_index) {
      if (index_view_cache.first.get_search_rule().trade_market_id() != order_ticket_ptr->get_trade_market_id()) {
        continue;
      }

      // Price check
      if (index_view_cache.first.get_search_rule().min_price() >= 0 &&
          current_view_index_key.price < index_view_cache.first.get_search_rule().min_price()) {
        continue;
      }
      if (index_view_cache.first.get_search_rule().max_price() >= 0 &&
          current_view_index_key.price > index_view_cache.first.get_search_rule().max_price()) {
        continue;
      }

      if (index_view_cache.first.match(order_ticket_ptr->get_label(), order_ticket_ptr->get_label_custom_indexes())) {
        if (index_view_cache.second) {
          auto& ptr = index_view_cache.second->view_index[current_view_index_key];
          if (ptr == nullptr) {
            FWLOGDEBUG("[chenxuma DEBUG] try insert index_view_recommend_score_index, and new ptr is nullptr");
          } else {
            FWLOGDEBUG("[chenxuma DEBUG] try insert index_view_recommend_score_index, and new ptr is valid");
          }
          if (ptr != order_ticket_ptr) {
            ptr = order_ticket_ptr;
            FWLOGDEBUG("[chenxuma DEBUG] try insert index_view_recommend_score_index, and insert_view_counter++");
            ++insert_view_counter;
          }
          add_view_index_price = true;
        }
      }

      while (index_view_cache.second &&
             index_view_cache.second->view_index.size() >
                 static_cast<order_ticket_recommend_score_map_type::size_type>(index_view_cache_max_order_count)) {
        index_view_cache.second->view_index.erase(index_view_cache.second->view_index.rbegin()->first);
        index_view_cache.second->more_data = true;
      }
    }
  }

  if (insert_index_counter > 0 || insert_view_counter > 0) {
    order_ticket::manager_accessor::set_stored_global_recommend_score_index(*order_ticket_ptr, current_index);
    FWLOGDEBUG("[chenxuma DEBUG] set stored_global_recommend_score_index, current_index is {}:{}:{}:{}",
               current_index.recommend_score, current_index.order_ticket_id, current_index.price, current_index.rarity);
  }
  if (add_rarity) {
    order_ticket::manager_accessor::set_stored_global_recommend_rarity_index(*order_ticket_ptr, current_rarity);
  }

  if (add_view_index_price) {
    order_ticket::manager_accessor::set_stored_global_recommend_view_index_key(*order_ticket_ptr,
                                                                               current_view_index_key);
  }

  return {insert_index_counter, insert_view_counter};
}

void internal_algorithm_for_order_ticket_recommend_score::update_order_ticket_global_recommend_index(
    rpc::context& ctx, global_order_manager& mgr,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return;
  }

  order_ticket_ptr->update_recommend_score_index(ctx);

  global_type_index_data_type* type_index_set = global_order_manager::get_global_type_index_set(
      mgr.global_index_, order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type());
  if (nullptr == type_index_set) {
    return;
  }

  // 推荐位变更,由于价格索引更新在前，在价格索引里会执行空集清理。
  // 如果这里获取不到，说明没数据了，也就不需要额外的清理了，忽略重建索引即可。
  global_market_index_data_type* market_index_ptr =
      global_order_manager::get_global_market_index_set(*type_index_set, order_ticket_ptr->get_trade_market_id());
  auto metric_begin_timepoint = std::chrono::steady_clock::now();

  bool allow_recommend_index = true;
  if (!order_ticket_ptr->is_writeable()) {
    allow_recommend_index = false;
  }
  if (!order_ticket_ptr->is_trading() || !order_ticket_ptr->is_global_recommend_index_available()) {
    allow_recommend_index = false;
  }

  // 推荐位 - 推荐分指标
  auto remove_index_counter = remove_order_ticket_global_recommend_index(
      ctx, mgr, order_ticket_ptr, allow_recommend_index, market_index_ptr, type_index_set);
  auto insert_index_counter = add_order_ticket_global_recommend_index(ctx, mgr, order_ticket_ptr, allow_recommend_index,
                                                                      market_index_ptr, type_index_set);
  // 推荐位 - 新上架
  do {
    auto previous_index = order_ticket_ptr->get_stored_global_recommend_new_index();
    auto current_index = order_ticket_ptr->get_current_global_recommend_new_index();
    bool has_remove_index = false;
    if (previous_index.valid() && (previous_index != current_index || !allow_recommend_index)) {
      if (nullptr != market_index_ptr) {
        remove_index_counter.first +=
            remove_recommend_publish_new_index(*market_index_ptr, previous_index, order_ticket_ptr);
      }
      has_remove_index = true;
    }

    if (allow_recommend_index && current_index.valid()) {
      if (nullptr != market_index_ptr) {
        insert_index_counter.first +=
            add_recommend_publish_new_index(*market_index_ptr, current_index, order_ticket_ptr);
      }
      order_ticket::manager_accessor::set_stored_global_recommend_new_index(*order_ticket_ptr, current_index);
    } else if (has_remove_index) {
      order_ticket::manager_accessor::set_stored_global_recommend_new_index(*order_ticket_ptr,
                                                                            order_ticket::recommend_publish_new_info{});
    }
  } while (false);

  if (remove_index_counter.first > 0 || remove_index_counter.second > 0) {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
    FWLOGINFO("{} remove recommend index: {}, view: {}", *order_ticket_ptr, remove_index_counter.first,
              remove_index_counter.second);
#else
    FWLOGDEBUG("{} remove recommend index: {}, view: {}", *order_ticket_ptr, remove_index_counter.first,
               remove_index_counter.second);
#endif
  }
  if (insert_index_counter.first > 0 || insert_index_counter.second) {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
    FWLOGINFO("{} add recommend index: {}, view: {}", *order_ticket_ptr, insert_index_counter.first,
              insert_index_counter.second);
#else
    FWLOGDEBUG("{} add recommend index: {}, view: {}", *order_ticket_ptr, insert_index_counter.first,
               insert_index_counter.second);
#endif
  }

  // 交易行整体过期，移除交易行索引
  global_order_manager::cleanup_global_market_index_set(*type_index_set, order_ticket_ptr->get_trade_market_id());

  // 更新推荐索引集合的CPU开销
  auto metric_end_timepoint = std::chrono::steady_clock::now();
  std::shared_ptr<global_order_manager::metrics_market_data> metrics_data = mgr.mutable_market_metrics_data(
      order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type(), order_ticket_ptr->get_trade_market_id());
  if (metrics_data) {
    metrics_data->update_recommend_index_cost_cpu_time_us += static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(metric_end_timepoint - metric_begin_timepoint).count());
  }
}

int32_t internal_algorithm_for_order_ticket_recommend_score::add_recommend_publish_new_index(
    global_market_index_data_type& target, const order_ticket::recommend_publish_new_info& key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr || !key.valid()) {
    return 0;
  }

  trade_order_ticket_recommend_score_index_key recommend_score_key = key.recommend_score_key;
  auto& ptr = target.recommend_publish_new_index[key.timepoint][key.rarity][recommend_score_key];
  if (ptr != order_ticket_ptr) {
    ptr = order_ticket_ptr;
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
    FWLOGDEBUG("{} add recommend index: new: {}, {}, {}", *order_ticket_ptr, key.timepoint, key.rarity,
               recommend_score_key);
#endif

    return 1;
  }

  return 0;
}

int32_t internal_algorithm_for_order_ticket_recommend_score::remove_recommend_publish_new_index(
    global_market_index_data_type& target, const order_ticket::recommend_publish_new_info& key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return 0;
  }

  auto iter_timepoint = target.recommend_publish_new_index.find(key.timepoint);
  if (iter_timepoint == target.recommend_publish_new_index.end()) {
    return 0;
  }

  auto iter_rarity = iter_timepoint->second.find(key.rarity);
  if (iter_rarity == iter_timepoint->second.end()) {
    return 0;
  }

  trade_order_ticket_recommend_score_index_key recommend_score_key = key.recommend_score_key;
  int32_t ret = 0;
  const bool removed = iter_rarity->second.erase(recommend_score_key) > 0;
  if (removed) {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
    FWLOGDEBUG("{} remove recommend index: new: {}, {}, {}", *order_ticket_ptr, key.timepoint, key.rarity,
               recommend_score_key);
#endif
    ++ret;
  }
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
  if (!removed) {
    FWLOGDEBUG("{} remove recommend index but not found: new: {}, {}, {}", *order_ticket_ptr, key.timepoint, key.rarity,
               recommend_score_key);
  }
#endif

  if (iter_rarity->second.empty()) {
    iter_timepoint->second.erase(iter_rarity);
  }

  if (iter_timepoint->second.empty()) {
    target.recommend_publish_new_index.erase(iter_timepoint);
  }

  return ret;
}
