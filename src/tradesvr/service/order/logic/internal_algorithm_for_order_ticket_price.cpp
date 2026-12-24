// Copyright 2026 atframework
// Created by owent on 2026-11-30

#include "logic/internal_algorithm_for_order_ticket_price.h"

#include <log/log_wrapper.h>

#include <config/logic_config.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/com.const.config.pb.h>
#include <protocol/config/trade_order.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <rpc/rpc_context.h>

#include <algorithm>
#include <memory>

#include "data/order_utility.h"

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
#  define PROJECT_TRADE_DEBUG_TRACE_ORDER 1
#else
#  define PROJECT_TRADE_DEBUG_TRACE_ORDER 0
#endif

namespace {
template <class Container>
static const Container* get_global_price_index_by_mode(atfw::trade::EnTradePriceMode mode, const Container& current,
                                                       const Container& fixed) noexcept {
  if (mode == atfw::trade::EN_TRADE_PRICE_MODE_FIXED) {
    return &fixed;
  }

  return &current;
}

template <class Container>
static Container* get_global_price_index_by_mode(atfw::trade::EnTradePriceMode mode, Container& current,
                                                 Container& fixed) noexcept {
  if (mode == atfw::trade::EN_TRADE_PRICE_MODE_FIXED) {
    return &fixed;
  }

  return &current;
}
}  // namespace

const internal_algorithm_for_order_ticket_price::order_ticket_price_map_type*
internal_algorithm_for_order_ticket_price::internal_find_index_l1(
    const order_ticket_label_one_type_price_map_type& source, int64_t l1_key) {
  auto index_iter = source.find(l1_key);
  if (index_iter == source.end()) {
    return nullptr;
  }

  return index_iter->second.get();
}

const global_order_manager::order_ticket_price_map_type*
internal_algorithm_for_order_ticket_price::get_global_price_index(
    global_order_manager& /*mgr*/, global_order_manager::global_type_index_data_type& global_index,
    const atfw::trade_api::product_label_view_key& view_key,
    atfw::util::memory::strong_rc_ptr<global_order_manager::index_view_price_cache_type>& parent_index_view_lifetime,
    bool allow_from_index_view) {
  // 优先匹配子视图，可以大幅降低搜索量
  parent_index_view_lifetime.reset();
  if (allow_from_index_view) {
    for (auto& index_view : global_index.index_view_price_index) {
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

  global_order_manager::global_market_index_data_type* market_index =
      global_order_manager::get_global_market_index_set(global_index, view_key.get_search_rule().trade_market_id());
  if (nullptr == market_index) {
    return nullptr;
  }

  auto& market_price_mode_index = market_index->price_mode_price_index;
  auto& current_price_mode_index = market_price_mode_index[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT];
  auto& fixed_price_mode_index = market_price_mode_index[atfw::trade::EN_TRADE_PRICE_MODE_FIXED];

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
        auto* select_container = get_global_price_index_by_mode(
            search_rule.price_mode(), current_price_mode_index.rarity_custom_price_index,
            fixed_price_mode_index.rarity_custom_price_index);
        auto custom_type_iter = select_container->find(custom_index.type_id());
        if (custom_type_iter == select_container->end()) {
          return nullptr;
        }
        auto rarity_iter = custom_type_iter->second.find(rarity);
        if (rarity_iter == custom_type_iter->second.end() || !rarity_iter->second) {
          return nullptr;
        }
        return internal_find_index_l1(*rarity_iter->second, custom_index.type_value(0));
      }

      auto* select_container =
          get_global_price_index_by_mode(search_rule.price_mode(), current_price_mode_index.custom_price_index,
                                         fixed_price_mode_index.custom_price_index);
      auto custom_type_iter = select_container->find(custom_index.type_id());
      if (custom_type_iter == select_container->end()) {
        return nullptr;
      }
      return internal_find_index_l1(custom_type_iter->second, custom_index.type_value(0));
    }
  }

  // 1层索引 - minor_index_type
  if (search_rule.minor_index_type() != 0) {
    auto* select_container = get_global_price_index_by_mode(search_rule.price_mode(),
                                                            current_price_mode_index.minor_index_type_price_index,
                                                            fixed_price_mode_index.minor_index_type_price_index);
    return internal_find_index_l1(*select_container, search_rule.minor_index_type());
  }

  // 1层索引 - 稀有度
  if (rarity > 0) {
    auto* select_container = get_global_price_index_by_mode(search_rule.price_mode(),
                                                            current_price_mode_index.rarity_index_type_price_index,
                                                            fixed_price_mode_index.rarity_index_type_price_index);
    return internal_find_index_l1(*select_container, rarity);
  }

  // 1层索引 - major_index_type
  if (view_key.get_search_rule().major_index_type() != 0) {
    auto* select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                            current_price_mode_index.major_index_type_price_index,
                                                            fixed_price_mode_index.major_index_type_price_index);

    return internal_find_index_l1(*select_container, view_key.get_search_rule().major_index_type());
  }

  return get_global_price_index_by_mode(view_key.get_search_rule().price_mode(), current_price_mode_index.price_index,
                                        fixed_price_mode_index.price_index);
}

int32_t internal_algorithm_for_order_ticket_price::internal_remove_index_l1(
    order_ticket_label_one_type_price_map_type& source, int64_t l1_key,
    const trade_order_ticket_price_index_key& index_key) {
  auto iter = source.find(l1_key);
  if (iter == source.end()) {
    return 0;
  }
  if (!iter->second) {
    source.erase(l1_key);
    return 0;
  }

  if (iter->second->erase(index_key) > 0) {
    if (iter->second->empty()) {
      source.erase(iter);
    }
    return 1;
  }

  return 0;
}

int32_t internal_algorithm_for_order_ticket_price::internal_remove_index_l2(
    order_ticket_label_two_types_price_map_type& source, int32_t l1_key, int64_t l2_key,
    const trade_order_ticket_price_index_key& index_key) {
  auto iter = source.find(l1_key);
  if (iter == source.end()) {
    return 0;
  }
  if (!iter->second) {
    source.erase(l1_key);
    return 0;
  }

  if (internal_remove_index_l1(*iter->second, l2_key, index_key) > 0) {
    if (iter->second->empty()) {
      source.erase(l1_key);
    }

    return 1;
  }
  return 0;
}

int32_t internal_algorithm_for_order_ticket_price::internal_add_index_l1(
    order_ticket_label_one_type_price_map_type& source, int64_t l1_key,
    const trade_order_ticket_price_index_key& index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return 0;
  }

  auto& l1_index = source[l1_key];
  if (!l1_index) {
    l1_index = atfw::memory::stl::make_strong_rc<order_ticket_price_map_type>();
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

int32_t internal_algorithm_for_order_ticket_price::internal_add_index_l2(
    order_ticket_label_two_types_price_map_type& source, int32_t l1_key, int64_t l2_key,
    const trade_order_ticket_price_index_key& index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  auto& l1_index = source[l1_key];
  if (!l1_index) {
    l1_index = atfw::memory::stl::make_strong_rc<order_ticket_label_one_type_price_map_type>();
  }
  if (!l1_index) {
    return 0;
  }

  return internal_add_index_l1(*l1_index, l2_key, index_key, order_ticket_ptr);
}

bool internal_algorithm_for_order_ticket_price::is_valid_index_price_and_bound(
    const trade_order_ticket_price_index_key& order_index_info,
    const atfw::trade::DTradeOrderTicketSearchBound& search_bound_info,
    const trade_order_ticket_price_index_key& saved_bound_info, atfw::trade::EnTradePriceMode price_mode,
    int64_t min_price, int64_t max_price) {
  // order_index_info数据价格处于min_price和max_price合理范围内
  if (max_price >= 0 && order_index_info.price > max_price) {
    return false;
  }
  if (min_price >= 0 && order_index_info.price < min_price) {
    return false;
  }

  // order_index_info数据需要大于search_bound_info
  int64_t bound_price = static_cast<int64_t>(search_bound_info.price());
  int64_t bound_order_id = search_bound_info.trade_order_ticket_id();
  if (order_index_info <= trade_order_ticket_price_index_key{price_mode, bound_price, bound_order_id}) {
    return false;
  }

  // order_index_info数据需要大于saved_bound_info
  if (order_index_info <= saved_bound_info) {
    return false;
  }
  return true;
}

bool internal_algorithm_for_order_ticket_price::search_price_with_index_view(
    rpc::context& ctx, global_order_manager& mgr, global_type_index_data_type& global_index, int32_t area_code,
    int32_t order_type, const atfw::trade_api::product_label_view_key& view_key,
    atfw::trade::EnTradePriceMode price_mode, int64_t search_min_price, int64_t search_max_price,
    const atfw::trade::DTradeOrderTicketSearchBound& previous_page_bound, int32_t count,
    std::chrono::system_clock::time_point next_expired_timepoint, bool allow_out_of_index_view,
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderTicketMeta>& output,
    atfw::trade_api::trade_order_ticket_price_index_key& output_bound, bool& query_has_more_data,
    const std::shared_ptr<metrics_market_data>& metrics_data) {
  using global_price_index_mode = order_ticket::global_price_index_mode;

  query_has_more_data = false;
  // 先从视图索引中查询
  int32_t index_view_cache_max_order_count = tradesvr_order_get_service_cfg().index_view_cache_max_order_count();
  if (index_view_cache_max_order_count <= 0) {
    index_view_cache_max_order_count = 250;
  }

  time_t now = std::chrono::system_clock::to_time_t(ctx.logical_now());
  auto metric_start_timepoint = std::chrono::steady_clock::now();

  // 记录一下搜索点，减少重复查找
  trade_order_ticket_price_index_key searched_key = {
      price_mode, std::max(view_key.get_search_rule().min_price(), search_min_price), 0};
  const trade_order_ticket_price_index_key previous_page_key{price_mode, previous_page_bound.price(),
                                                             previous_page_bound.trade_order_ticket_id()};
  if (previous_page_key > searched_key) {
    searched_key = previous_page_key;
  }
  // 优先从视图索引中查找
  do {
    auto index_view_cache =
        global_order_manager::get_index_view_price_index(global_index, view_key, next_expired_timepoint);
    if (!index_view_cache) {
      break;
    }
    FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view {}", view_key.get_search_rule().ShortDebugString());

    // 从已有视图里搜索要考虑分页，从搜索规则最小价格开始
    auto iter = index_view_cache->view_index.lower_bound(searched_key);
    if (iter != index_view_cache->view_index.end() && iter->first == previous_page_key) {
      ++iter;
    }

    bool search_max_price_extend = false;
    bool count_limit_extend = false;
    // 如果索引集有后续数据（非全量cache），则需要检查索引内的数量是否够，如果不够则不能使用索引搜索
    for (; output.size() <= count; ++iter) {
      // 已经处理过最后一条数据，标记无后续数据（全量索引）
      if (iter == index_view_cache->view_index.end()) {
        break;
      }

      if (!iter->second) {
        continue;
      }

      // 已经到最大价格，标记无后续数据（全量索引）
      if (search_max_price >= 0 && iter->first.price > search_max_price) {
        search_max_price_extend = true;

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view: {} search_max_price_extend",
                     iter->second->get_order_ticket_id());
#endif
        break;
      }
      searched_key = iter->first;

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

      // 如果之前的索引添加过这个商品，则跳过打包输出
      if (is_valid_index_price_and_bound(iter->first, previous_page_bound, output_bound, price_mode, search_min_price,
                                         search_max_price)) {
        if (output.size() >= count) {
          count_limit_extend = true;
          break;
        }

        iter->second->dump_meta(ctx, *output.Add());
        output_bound = iter->first;
      } else {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view: {} is_valid_index_price_and_bound",
                     iter->second->get_order_ticket_id());
#endif
      }
    }

    // 如果缓存已经是全量数据，就不需要后续搜索了
    // 全量数据取决于是否缓存外有数据且是否用完缓存
    bool more_data = index_view_cache->more_data || count_limit_extend;
    if (!more_data || search_max_price_extend) {
      query_has_more_data = false;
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
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view {}: no more data",
                   view_key.get_search_rule().ShortDebugString());
#endif
      return true;
    }

    query_has_more_data = count_limit_extend;
  } while (false);

  // 已确认下一页还有符合当前请求的订单。
  if (query_has_more_data) {
    if (metrics_data) {
      ++metrics_data->index_view_hit_count;
      if (!allow_out_of_index_view) {
        ++metrics_data->index_view_zero_page_hit_count;
      }

      auto metric_end_timepoint = std::chrono::steady_clock::now();
      metrics_data->search_index_view_cost_cpu_time_us += static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(metric_end_timepoint - metric_start_timepoint).count());
    }
    return true;
  }

  // 后面要重算 more_data , 如果没有订单要置为false
  query_has_more_data = false;

  auto metric_index_view_end_timepoint = std::chrono::steady_clock::now();
  if (metrics_data) {
    metrics_data->search_index_view_cost_cpu_time_us += static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(metric_index_view_end_timepoint - metric_start_timepoint)
            .count());
  }

  // 从价格分类索引搜索,如果该分类索引无数据则直接终止流程
  atfw::util::memory::strong_rc_ptr<index_view_price_cache_type> parent_index_view;
  // 不能来自父级视图，视图的单量是不完整的，可能会误判more_data
  //? FIMXME(owent): 后续看情况要不要优化双索引补单
  const auto* price_index = internal_algorithm_for_order_ticket_price::get_global_price_index(
      mgr, global_index, view_key, parent_index_view, false);
  if (nullptr == price_index) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
    FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view {}: no global price index",
                 view_key.get_search_rule().ShortDebugString());
#endif
    return true;
  }

  if (metrics_data) {
    ++metrics_data->index_view_miss_count;
    if (!allow_out_of_index_view) {
      ++metrics_data->index_view_zero_page_miss_count;
    }
  }

  // 先补全视图
  do {
    // 当前页已满时只需判断是否还有下一页。
    if (output.size() >= count) {
      break;
    }
    auto new_index_view_cache = global_order_manager::mutable_index_view_price_index(
        global_index, view_key, next_expired_timepoint, metrics_data);
    if (!new_index_view_cache.second) {
      break;
    }

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
    FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view {}", view_key.get_search_rule().ShortDebugString());
#endif

    // 先重设为由后续数据，后面迭代过程如果处理到了最后会重新设置 more_data
    if (parent_index_view && parent_index_view->more_data) {
      new_index_view_cache.second->more_data = true;
    } else {
      new_index_view_cache.second->more_data = false;
    }
    const auto& cached_orders = new_index_view_cache.second->view_index;
    const auto before_cached_order_count = cached_orders.size();
    const auto& view_bound = view_key.get_search_rule().bound_exclude();
    const auto view_begin = std::max(
        trade_order_ticket_price_index_key{price_mode, view_key.get_search_rule().min_price(), 0},
        trade_order_ticket_price_index_key{price_mode, view_bound.price(), view_bound.trade_order_ticket_id()});
    // 已有缓存从前缀尾项之后续扫，空缓存从视图下界开始。
    auto price_iter = cached_orders.empty() ? price_index->lower_bound(view_begin)
                                            : price_index->upper_bound(cached_orders.rbegin()->first);
    bool count_limit_extend = false;
    for (; price_iter != price_index->end(); ++price_iter) {
      // 迭代到最后一个，标记为全量索引
      if (!price_iter->second) {
        continue;
      }

      // 迭代到价格上限，标记为全量索引
      if (view_key.get_search_rule().max_price() >= 0 &&
          price_iter->first.price > view_key.get_search_rule().max_price()) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} max_price",
                     price_iter->second->get_order_ticket_id());
#endif
        break;
      }

      // 定时器可能延迟触发，跳过已过期商品
      if (price_iter->second->is_finished() || now >= price_iter->second->get_expire_timepoint().first) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} is_finished",
                     price_iter->second->get_order_ticket_id());
#endif
        continue;
      }

      if (!price_iter->second->is_trading()) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} not trading",
                     price_iter->second->get_order_ticket_id());
#endif
        continue;
      }

      // 视图索引
      if (global_price_index_mode::kAll != price_iter->second->get_global_price_index_mode()) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} global_price_index_mode: {}",
                     price_iter->second->get_order_ticket_id(),
                     static_cast<uint32_t>(price_iter->second->get_global_price_index_mode()));
#endif
        continue;
      }

      // 视图规则必须匹配
      if (!view_key.match(price_iter->second->get_label(), price_iter->second->get_label_custom_indexes())) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} not match label:\n{}",
                     price_iter->second->get_order_ticket_id(), price_iter->second->get_label().ShortDebugString());
#endif
        continue;
      }

      if (cached_orders.size() >=
          static_cast<order_ticket_price_map_type::size_type>(index_view_cache_max_order_count)) {
        new_index_view_cache.second->more_data = true;
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} cache capacity reached",
                     price_iter->second->get_order_ticket_id());
#endif
        break;
      }

      auto use_stored_price_index_key = price_mode == atfw::trade::EN_TRADE_PRICE_MODE_FIXED
                                            ? price_iter->second->get_stored_global_fixed_price_index()
                                            : price_iter->second->get_stored_global_current_price_index();
      new_index_view_cache.second->view_index[use_stored_price_index_key] = price_iter->second;
      searched_key = std::max(searched_key, price_iter->first);

      // 如果之前的索引添加过这个商品，则跳过打包输出
      if (is_valid_index_price_and_bound(price_iter->first, previous_page_bound, output_bound, price_mode,
                                         search_min_price, search_max_price)) {
        if (output.size() >= count) {
          count_limit_extend = true;
        } else {
          price_iter->second->dump_meta(ctx, *output.Add());
          output_bound = price_iter->first;
        }
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      } else {
        FCTXLOGDEBUG(ctx,
                     "[OWenT Debug]: search from new view: {} is_valid_index_price_and_bound\n\torder index: "
                     "{}\n\tprevious_page_bound: {},{}\n\toutput_bound: {}\n\tsearch_min_price: {}, "
                     "search_max_price: {}",
                     price_iter->second->get_order_ticket_id(), price_iter->first, previous_page_bound.price(),
                     previous_page_bound.trade_order_ticket_id(), output_bound, search_min_price, search_max_price);
#endif
      }
    }

    // 存在缓存消减则必然不是全量数据
    // 之前查找没有查到end则也不是全量数据
    if (new_index_view_cache.second->view_index.size() >
        static_cast<order_ticket_price_map_type::size_type>(index_view_cache_max_order_count)) {
      new_index_view_cache.second->more_data = true;

      // 缩减视图索引存量限制
      while (new_index_view_cache.second->view_index.size() >
             static_cast<order_ticket_price_map_type::size_type>(index_view_cache_max_order_count)) {
        new_index_view_cache.second->view_index.erase(new_index_view_cache.second->view_index.rbegin()->first);
      }
    }

    if (new_index_view_cache.first) {
      FWLOGDEBUG(
          "index view (area_code={}, order_type={}, market_id={}, major_type={}, minor_type={}) cache in global "
          "index "
          ",  with {} indexes is created",
          area_code, order_type, view_key.get_search_rule().trade_market_id(),
          static_cast<int32_t>(view_key.get_search_rule().major_index_type()),
          static_cast<int32_t>(view_key.get_search_rule().minor_index_type()),
          new_index_view_cache.second->view_index.size());
    } else if (new_index_view_cache.second->view_index.size() > before_cached_order_count) {
      FWLOGDEBUG(
          "index view (area_code={}, order_type={}, market_id={}, major_type={}, minor_type={}) cache in global "
          "index "
          ",  increase index count from {} to {}",
          area_code, order_type, view_key.get_search_rule().trade_market_id(),
          static_cast<int32_t>(view_key.get_search_rule().major_index_type()),
          static_cast<int32_t>(view_key.get_search_rule().minor_index_type()), before_cached_order_count,
          new_index_view_cache.second->view_index.size());
    }

    query_has_more_data = count_limit_extend;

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
                   view_key.get_search_rule().ShortDebugString());
#endif
      return true;
    }
  } while (false);

  if (query_has_more_data) {
    if (metrics_data) {
      auto metric_end_timepoint = std::chrono::steady_clock::now();
      metrics_data->search_fallback_index_cost_cpu_time_us += static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(metric_end_timepoint - metric_index_view_end_timepoint)
              .count());
    }
    return true;
  }

  // 接下来，继续补全剩余的商品存量
  if (!allow_out_of_index_view) {
    if (metrics_data) {
      auto metric_end_timepoint = std::chrono::steady_clock::now();
      metrics_data->search_fallback_index_cost_cpu_time_us += static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(metric_end_timepoint - metric_index_view_end_timepoint)
              .count());
    }

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
    FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view {}: allow_out_of_index_view",
                 view_key.get_search_rule().ShortDebugString());
#endif
    return false;
  }

  // 按已填充输出数据调整搜索范围
  if (output_bound > searched_key) {
    searched_key = output_bound;
  }
  // 按最低价格限制调整搜索范围
  if (search_min_price > searched_key.price) {
    searched_key.price = search_min_price;
    searched_key.order_ticket_id = 0;
  }
  // 按分页参数调整搜索范围
  if (previous_page_key > searched_key) {
    searched_key = previous_page_key;
  }
  for (auto price_iter = price_index->lower_bound(searched_key); price_iter != price_index->end(); ++price_iter) {
    // 迭代到最后一个
    if (!price_iter->second) {
      continue;
    }

    // 迭代到价格上限
    if (search_max_price >= 0 && price_iter->first.price > search_max_price) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} max price",
                   price_iter->second->get_order_ticket_id());
#endif
      break;
    }

    // 定时器可能延迟触发，跳过已过期商品
    if (price_iter->second->is_finished() || now >= price_iter->second->get_expire_timepoint().first) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} is_finished",
                   price_iter->second->get_order_ticket_id());
#endif
      continue;
    }

    if (!price_iter->second->is_trading()) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} not trading",
                   price_iter->second->get_order_ticket_id());
#endif
      continue;
    }

    // 视图规则必须匹配
    if (!view_key.match(price_iter->second->get_label(), price_iter->second->get_label_custom_indexes())) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} not match label:\n{}",
                   price_iter->second->get_order_ticket_id(), price_iter->second->get_label().ShortDebugString());
#endif
      continue;
    }

    if (!is_valid_index_price_and_bound(price_iter->first, previous_page_bound, output_bound, price_mode,
                                        search_min_price, search_max_price)) {
      continue;
    }
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} is_valid_index_price_and_bound",
                   price_iter->second->get_order_ticket_id());
#endif

    if (output.size() >= count) {
      query_has_more_data = true;
      break;
    }

    price_iter->second->dump_meta(ctx, *output.Add());
    output_bound = price_iter->first;
  }

  if (metrics_data) {
    auto metric_end_timepoint = std::chrono::steady_clock::now();
    metrics_data->search_fallback_index_cost_cpu_time_us += static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(metric_end_timepoint - metric_index_view_end_timepoint)
            .count());
  }
  return true;
}

bool internal_algorithm_for_order_ticket_price::is_valid_pirce_mode(atfw::trade::EnTradePriceMode price_mode) {
  if (price_mode == atfw::trade::EN_TRADE_PRICE_MODE_CURRENT) {
    return true;
  }
  if (price_mode == atfw::trade::EN_TRADE_PRICE_MODE_FIXED) {
    return true;
  }
  FWLOGERROR("wrong price_mode {}", static_cast<int32_t>(price_mode));
  return false;
}

void internal_algorithm_for_order_ticket_price::put_into_index(
    atfw::util::memory::strong_rc_ptr<order_ticket_price_map_type>& index_ptr,
    atfw::trade_api::trade_order_ticket_price_index_key& price_index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr, int32_t& index_count) {
  if (!index_ptr) {
    index_ptr = atfw::memory::stl::make_strong_rc<order_ticket_price_map_type>();
  }
  if (!index_ptr) {
    return;
  }

  (*index_ptr)[price_index_key] = order_ticket_ptr;
  ++index_count;
}

void internal_algorithm_for_order_ticket_price::add_global_price_index_internal(
    rpc::context& ctx, global_order_manager& mgr, atfw::trade_api::trade_order_ticket_price_index_key price_index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr, atfw::trade::EnTradePriceMode price_mode) {
  if (!order_ticket_ptr || !order_ticket_ptr->is_readable()) {
    return;
  }

  // 限制添加索引的价格类型
  if (!is_valid_pirce_mode(price_mode)) {
    return;
  }

  bool is_current_price = price_mode == atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
  bool is_fixed_price = price_mode == atfw::trade::EN_TRADE_PRICE_MODE_FIXED;

  auto start_timepoint = std::chrono::steady_clock::now();

  int32_t index_count = 0;
  int32_t view_count = 0;

  // ID索引
  bool first_add_index = false;
  if (is_current_price) {
    first_add_index =
        mgr.global_index_.id_index.find(order_ticket_ptr->get_order_ticket_id()) == mgr.global_index_.id_index.end();
    mgr.global_index_.id_index[order_ticket_ptr->get_order_ticket_id()] = order_ticket_ptr;
    ++index_count;
  }

  if (order_ticket_ptr->get_order_type() == atfw::trade::DTradeOrderTicketMeta::TYPE_NOT_SET) {
    return;
  }

  auto* type_index_ptr = global_order_manager::mutable_global_type_index_set(
      mgr.global_index_, order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type());

  if (is_current_price) {
    // ID索引
    if (nullptr != type_index_ptr) {
      type_index_ptr->id_index[order_ticket_ptr->get_order_ticket_id()] = order_ticket_ptr;
      ++index_count;
    }
  }

  using global_price_index_mode = order_ticket::global_price_index_mode;
  global_price_index_mode index_mode = order_ticket_ptr->get_global_price_index_mode();

  do {
    if (nullptr == type_index_ptr) {
      break;
    }
    // (商品Key) -> (价格, ID) 索引
    do {
      if (global_price_index_mode::kNone == index_mode) {
        break;
      }
      auto product_key = order_ticket_ptr->get_product_key();
      if (product_key.trade_product_id() <= 0 || product_key.trade_market_id() <= 0) {
        break;
      }
      auto& index_ptr = type_index_ptr->price_mode_price_index[price_mode][order_ticket_ptr->get_product_key()];
      put_into_index(index_ptr, price_index_key, order_ticket_ptr, index_count);
      // 使用价格索引，更新商品的特定价格信息（最低价等）
      mgr.update_order_single_price_info(ctx, order_ticket_ptr, *index_ptr, price_mode);
    } while (false);

    // (交易行ID) -> (价格, ID) 索引 : 混合商品
    global_market_index_data_type* market_index_ptr = nullptr;
    if (nullptr != type_index_ptr) {
      market_index_ptr = global_order_manager::mutable_global_market_index_set(*type_index_ptr,
                                                                               order_ticket_ptr->get_trade_market_id());
    }
    if (market_index_ptr == nullptr) {
      break;
    }

    auto& price_mode_price_index = market_index_ptr->price_mode_price_index[price_mode];
    do {
      price_mode_price_index.price_index[price_index_key] = order_ticket_ptr;
      ++index_count;
    } while (false);

    // (交易行ID) -> (一级大类) -> (价格, ID) 索引 : 混合商品
    // (交易行ID) -> (二级大类) -> (价格, ID) 索引 : 混合商品
    do {
      if (global_price_index_mode::kAll != index_mode) {
        break;
      }
      if (order_ticket_ptr->get_label().major_index_type() <= 0) {
        break;
      }

      index_count +=
          internal_add_index_l1(price_mode_price_index.major_index_type_price_index,
                                order_ticket_ptr->get_label().major_index_type(), price_index_key, order_ticket_ptr);
      index_count +=
          internal_add_index_l1(price_mode_price_index.minor_index_type_price_index,
                                order_ticket_ptr->get_label().minor_index_type(), price_index_key, order_ticket_ptr);
    } while (false);

    // (交易行ID) -> (自定义索引类型) -> (自定义索引值) -> (价格, ID) 索引 : 混合商品
    // (交易行ID) -> (自定义索引类型) -> (稀有度, 自定义索引值) -> (价格, ID) 索引 : 混合商品
    do {
      if (global_price_index_mode::kAll != index_mode) {
        break;
      }

      for (const auto& custom_index : order_ticket_ptr->get_label_custom_indexes()) {
        if (custom_index.second.empty()) {
          continue;
        }
        if (is_current_price && order_ticket_ptr->get_stored_global_current_price_custom_index(custom_index.first)) {
          continue;
        }
        if (is_fixed_price && order_ticket_ptr->get_stored_global_fixed_price_custom_index(custom_index.first)) {
          continue;
        }

        for (auto custom_value : custom_index.second) {
          index_count += internal_add_index_l1(price_mode_price_index.custom_price_index[custom_index.first],
                                               custom_value, price_index_key, order_ticket_ptr);
          if (order_ticket_ptr->get_label_rarity() > 0) {
            index_count += internal_add_index_l2(price_mode_price_index.rarity_custom_price_index[custom_index.first],
                                                 order_ticket_ptr->get_label_rarity(), custom_value, price_index_key,
                                                 order_ticket_ptr);
          }
        }

        if (is_current_price) {
          order_ticket::manager_accessor::set_stored_global_current_price_custom_index(*order_ticket_ptr,
                                                                                       custom_index.first, true);
        }
        if (is_fixed_price) {
          order_ticket::manager_accessor::set_stored_global_fixed_price_custom_index(*order_ticket_ptr,
                                                                                     custom_index.first, true);
        }
      }
    } while (false);

    // (交易行ID) -> (稀有度) -> (价格, ID) 索引 : 混合商品
    do {
      if (global_price_index_mode::kAll != index_mode) {
        break;
      }
      if (order_ticket_ptr->get_label_rarity() <= 0) {
        break;
      }

      index_count += internal_add_index_l1(price_mode_price_index.rarity_index_type_price_index,
                                           order_ticket_ptr->get_label_rarity(), price_index_key, order_ticket_ptr);
    } while (false);
  } while (false);

  auto basic_index_finish_timepoint = std::chrono::steady_clock::now();

  // 添加到视图索引
  int32_t index_view_cache_max_order_count = tradesvr_order_get_service_cfg().index_view_cache_max_order_count();
  if (index_view_cache_max_order_count <= 0) {
    index_view_cache_max_order_count = 250;
  }
  if (global_price_index_mode::kAll == index_mode && nullptr != type_index_ptr) {
    for (auto& index_view_cache : type_index_ptr->index_view_price_index) {
      if (index_view_cache.first.get_search_rule().trade_market_id() != order_ticket_ptr->get_trade_market_id()) {
        continue;
      }

      // Price check
      if (price_index_key.price_type != index_view_cache.first.get_search_rule().price_mode()) {
        continue;
      }
      if (index_view_cache.first.get_search_rule().min_price() >= 0 &&
          price_index_key.price < index_view_cache.first.get_search_rule().min_price()) {
        continue;
      }
      if (index_view_cache.first.get_search_rule().max_price() >= 0 &&
          price_index_key.price > index_view_cache.first.get_search_rule().max_price()) {
        continue;
      }
      const auto& bound = index_view_cache.first.get_search_rule().bound_exclude();
      if (price_index_key < trade_order_ticket_price_index_key{price_index_key.price_type, bound.price(),
                                                               bound.trade_order_ticket_id()}) {
        continue;
      }

      if (index_view_cache.first.match(order_ticket_ptr->get_label(), order_ticket_ptr->get_label_custom_indexes())) {
        auto& cache = index_view_cache.second;
        // 部分缓存只接收前缀内的变更。尾项之后的订单按价格顺序续扫。
        if (cache && (!cache->more_data ||
                      (!cache->view_index.empty() && price_index_key <= cache->view_index.rbegin()->first))) {
          cache->view_index[price_index_key] = order_ticket_ptr;
          ++view_count;
        }
      }

      while (index_view_cache.second &&
             index_view_cache.second->view_index.size() >
                 static_cast<order_ticket_price_map_type::size_type>(index_view_cache_max_order_count)) {
        index_view_cache.second->view_index.erase(index_view_cache.second->view_index.rbegin()->first);
        index_view_cache.second->more_data = true;
      }
    }
  }
  auto index_view_finish_timepoint = std::chrono::steady_clock::now();

  // Update metric
  std::shared_ptr<metrics_market_data> metric_data = mgr.mutable_market_metrics_data(
      order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type(), order_ticket_ptr->get_trade_market_id());
  do {
    if (nullptr == type_index_ptr) {
      break;
    }

    if (!metric_data) {
      break;
    }

    metric_data->update_global_index_cost_cpu_time_us += static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(basic_index_finish_timepoint - start_timepoint).count());
    metric_data->update_index_view_cost_cpu_time_us +=
        static_cast<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(index_view_finish_timepoint -
                                                                                   basic_index_finish_timepoint)
                                 .count());

    metric_data->order_ticket_count.store(static_cast<int64_t>(type_index_ptr->id_index.size()),
                                          std::memory_order_release);
  } while (false);

  if (nullptr != type_index_ptr) {
    global_order_manager::maybe_gc_global_index(order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type(),
                                                *type_index_ptr, metric_data);
  }

  if (is_current_price) {
    if (order_ticket_ptr->is_sales_order() && first_add_index) {
      FWLOGDEBUG(
          "async_update_product_onsale_info add_index by product_id:{} slot_id:{} order_ticket_id:{} onsale_price:{} "
          "item_count:{}",
          order_ticket_ptr->get_product_key().trade_product_id(), order_ticket_ptr->get_slot_id(),
          order_ticket_ptr->get_order_ticket_id(), order_ticket_ptr->get_onsale_price().first,
          order_ticket_ptr->get_onsale_price().second);

      mgr.update_product_onsale_info(ctx, order_ticket_ptr);
    }
  }

  FCTXLOGDEBUG(ctx,
               "{} add global price_mode {} price index (slot id: {}, product id: {}) into {},{},{} major_type={}, "
               "minor_type={}, "
               "{} with {} indexes and {} views",
               *order_ticket_ptr, static_cast<int32_t>(price_mode), order_ticket_ptr->get_slot_id(),
               order_ticket_ptr->get_product_key().trade_product_id(), order_ticket_ptr->get_area_code(),
               order_ticket_ptr->get_order_type(), order_ticket_ptr->get_trade_market_id(),
               static_cast<int32_t>(order_ticket_ptr->get_label().major_index_type()),
               static_cast<int32_t>(order_ticket_ptr->get_label().minor_index_type()), price_index_key, index_count,
               view_count);
}

void internal_algorithm_for_order_ticket_price::add_global_current_price_index(
    rpc::context& ctx, global_order_manager& mgr,
    const atfw::trade_api::trade_order_ticket_price_index_key& current_price_index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  add_global_price_index_internal(ctx, mgr, current_price_index_key, order_ticket_ptr,
                                  atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
}

void internal_algorithm_for_order_ticket_price::add_global_fixed_price_index(
    rpc::context& ctx, global_order_manager& mgr,
    const atfw::trade_api::trade_order_ticket_price_index_key& fixed_price_index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  add_global_price_index_internal(ctx, mgr, fixed_price_index_key, order_ticket_ptr,
                                  atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
}

void internal_algorithm_for_order_ticket_price::remove_global_price_index_internal(
    rpc::context& ctx, global_order_manager& mgr, atfw::trade_api::trade_order_ticket_price_index_key price_index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr, atfw::trade::EnTradePriceMode price_mode) {
  if (!order_ticket_ptr) {
    return;
  }
  // 限制添加索引的价格类型
  if (!is_valid_pirce_mode(price_mode)) {
    return;
  }

  bool is_current_price = price_mode == atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
  bool is_fixed_price = price_mode == atfw::trade::EN_TRADE_PRICE_MODE_FIXED;

  auto start_timepoint = std::chrono::steady_clock::now();

  int32_t index_count = 0;
  int32_t view_count = 0;

  // ID索引
  bool first_earse_index = false;
  if (is_current_price) {
    if (mgr.global_index_.id_index.erase(order_ticket_ptr->get_order_ticket_id()) > 0) {
      ++index_count;
      first_earse_index = true;
    }
  }
  int32_t rarity = order_ticket_ptr->get_label_rarity();

  if (order_ticket_ptr->get_order_type() == atfw::trade::DTradeOrderTicketMeta::TYPE_NOT_SET) {
    if (is_current_price) {
      FWLOGDEBUG(
          "async_update_product_onsale_info remove_index by product_id:{} slot_id:{} order_ticket_id:{} "
          "onsale_price:{} "
          "item_count:{}",
          order_ticket_ptr->get_product_key().trade_product_id(), order_ticket_ptr->get_slot_id(),
          order_ticket_ptr->get_order_ticket_id(), order_ticket_ptr->get_onsale_price().first,
          order_ticket_ptr->get_onsale_price().second);

      mgr.update_product_onsale_info(ctx, order_ticket_ptr, EnProductOnSaleUpdateType::kDel);
    }

    return;
  }

  auto* type_index_ptr = global_order_manager::get_global_type_index_set(
      mgr.global_index_, order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type());

  // ID索引
  if (type_index_ptr != nullptr && type_index_ptr->id_index.erase(order_ticket_ptr->get_order_ticket_id()) > 0) {
    ++index_count;
  }

  // (商品Key) -> (价格, ID) 索引
  do {
    if (nullptr == type_index_ptr) {
      break;
    }
    if (type_index_ptr->price_mode_price_index.find(price_mode) == type_index_ptr->price_mode_price_index.end()) {
      break;
    }

    auto index_iter = type_index_ptr->price_mode_price_index[price_mode].find(order_ticket_ptr->get_product_key());
    if (index_iter == type_index_ptr->price_mode_price_index[price_mode].end()) {
      break;
    }

    if (index_iter->second) {
      if (index_iter->second->erase(price_index_key) > 0) {
        ++index_count;
      }
      // 使用价格索引，更新商品的特定价格信息（最低价等）
      mgr.update_order_single_price_info(ctx, order_ticket_ptr, *index_iter->second, price_mode);
    }

    if (!index_iter->second || index_iter->second->empty()) {
      type_index_ptr->price_mode_price_index[price_mode].erase(index_iter);
    }
  } while (false);

  global_market_index_data_type* market_index_ptr = nullptr;
  if (nullptr != type_index_ptr) {
    market_index_ptr =
        global_order_manager::get_global_market_index_set(*type_index_ptr, order_ticket_ptr->get_trade_market_id());
  }

  do {
    // (交易行ID) -> (价格, ID) 索引 : 混合商品
    if (market_index_ptr == nullptr) {
      break;
    }
    if (market_index_ptr->price_mode_price_index.find(price_mode) == market_index_ptr->price_mode_price_index.end()) {
      break;
    }

    auto& price_mode_price_index = market_index_ptr->price_mode_price_index[price_mode];

    do {
      if (price_mode_price_index.price_index.erase(price_index_key) > 0) {
        ++index_count;
      }
    } while (false);

    // (交易行ID) -> (一级大类) -> (价格, ID) 索引 : 混合商品
    // (交易行ID) -> (二级大类) -> (价格, ID) 索引 : 混合商品
    do {
      index_count += internal_remove_index_l1(price_mode_price_index.major_index_type_price_index,
                                              order_ticket_ptr->get_label().major_index_type(), price_index_key);
      index_count += internal_remove_index_l1(price_mode_price_index.minor_index_type_price_index,
                                              order_ticket_ptr->get_label().minor_index_type(), price_index_key);
    } while (false);

    // (交易行ID) -> (自定义索引类型) -> (自定义索引值) -> (价格, ID) 索引 : 混合商品
    // (交易行ID) -> (自定义索引类型) -> (稀有度, 自定义索引值) -> (价格, ID) 索引 : 混合商品
    for (const auto& custom_index : order_ticket_ptr->get_label_custom_indexes()) {
      if (is_current_price && !order_ticket_ptr->get_stored_global_current_price_custom_index(custom_index.first)) {
        continue;
      }
      if (is_fixed_price && !order_ticket_ptr->get_stored_global_fixed_price_custom_index(custom_index.first)) {
        continue;
      }

      auto custom = price_mode_price_index.custom_price_index.find(custom_index.first);
      if (custom != price_mode_price_index.custom_price_index.end()) {
        for (auto custom_value : custom_index.second) {
          index_count += internal_remove_index_l1(custom->second, custom_value, price_index_key);
        }
        if (custom->second.empty()) {
          price_mode_price_index.custom_price_index.erase(custom);
        }
      }
      auto rarity_custom = price_mode_price_index.rarity_custom_price_index.find(custom_index.first);
      if (rarity > 0 && rarity_custom != price_mode_price_index.rarity_custom_price_index.end()) {
        for (auto custom_value : custom_index.second) {
          index_count += internal_remove_index_l2(rarity_custom->second, rarity, custom_value, price_index_key);
        }
        if (rarity_custom->second.empty()) {
          price_mode_price_index.rarity_custom_price_index.erase(rarity_custom);
        }
      }

      if (is_current_price) {
        order_ticket::manager_accessor::set_stored_global_current_price_custom_index(*order_ticket_ptr,
                                                                                     custom_index.first, false);
      }
      if (is_fixed_price) {
        order_ticket::manager_accessor::set_stored_global_fixed_price_custom_index(*order_ticket_ptr,
                                                                                   custom_index.first, false);
      }
    }

    // (交易行ID) -> (稀有度) -> (价格, ID) 索引 : 混合商品
    do {
      index_count +=
          internal_remove_index_l1(price_mode_price_index.rarity_index_type_price_index, rarity, price_index_key);
    } while (false);
  } while (false);

  auto basic_index_finish_timepoint = std::chrono::steady_clock::now();

  // 从视图索引中删除
  if (nullptr != type_index_ptr) {
    for (auto& index_view_cache : type_index_ptr->index_view_price_index) {
      if (index_view_cache.first.get_search_rule().trade_market_id() != order_ticket_ptr->get_trade_market_id()) {
        continue;
      }

      // Price check
      if (price_index_key.price_type != index_view_cache.first.get_search_rule().price_mode()) {
        continue;
      }
      if (index_view_cache.first.get_search_rule().min_price() >= 0 &&
          price_index_key.price < index_view_cache.first.get_search_rule().min_price()) {
        continue;
      }
      if (index_view_cache.first.get_search_rule().max_price() >= 0 &&
          price_index_key.price > index_view_cache.first.get_search_rule().max_price()) {
        continue;
      }

      if (index_view_cache.first.match(order_ticket_ptr->get_label(), order_ticket_ptr->get_label_custom_indexes())) {
        if (index_view_cache.second) {
          if (index_view_cache.second->view_index.erase(price_index_key) > 0) {
            ++view_count;
          }
        }
      }
    }
  }
  auto index_view_finish_timepoint = std::chrono::steady_clock::now();
  // Update metric
  std::shared_ptr<metrics_market_data> metric_data = mgr.mutable_market_metrics_data(
      order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type(), order_ticket_ptr->get_trade_market_id());
  do {
    if (nullptr == type_index_ptr) {
      break;
    }

    if (!metric_data) {
      break;
    }

    metric_data->update_global_index_cost_cpu_time_us += static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(basic_index_finish_timepoint - start_timepoint).count());
    metric_data->update_index_view_cost_cpu_time_us +=
        static_cast<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(index_view_finish_timepoint -
                                                                                   basic_index_finish_timepoint)
                                 .count());

    metric_data->order_ticket_count.store(static_cast<int64_t>(type_index_ptr->id_index.size()),
                                          std::memory_order_release);
  } while (false);

  if (nullptr != type_index_ptr) {
    global_order_manager::maybe_gc_global_index(order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type(),
                                                *type_index_ptr, metric_data);

    // market_index_ptr = nullptr;
    global_order_manager::cleanup_global_market_index_set(*type_index_ptr, order_ticket_ptr->get_trade_market_id());
  }

  if (is_current_price) {
    if (order_ticket_ptr->is_sales_order() && first_earse_index) {
      FWLOGDEBUG(
          "async_update_product_onsale_info remove_index by product_id:{} slot_id:{} order_ticket_id:{} "
          "onsale_price:{} "
          "item_count:{}",
          order_ticket_ptr->get_product_key().trade_product_id(), order_ticket_ptr->get_slot_id(),
          order_ticket_ptr->get_order_ticket_id(), order_ticket_ptr->get_onsale_price().first,
          order_ticket_ptr->get_onsale_price().second);

      mgr.update_product_onsale_info(ctx, order_ticket_ptr, EnProductOnSaleUpdateType::kDel);
    }
  }

  FCTXLOGDEBUG(ctx,
               "{} remove global price_mode {} price index (slot id: {}, product id: {}) into {},{},{} major_type={}, "
               "minor_type={}, "
               "{} with "
               "{} indexes and {} views",
               *order_ticket_ptr, static_cast<int32_t>(price_mode), order_ticket_ptr->get_slot_id(),
               order_ticket_ptr->get_product_key().trade_product_id(), order_ticket_ptr->get_area_code(),
               order_ticket_ptr->get_order_type(), order_ticket_ptr->get_trade_market_id(),
               static_cast<int32_t>(order_ticket_ptr->get_label().major_index_type()),
               static_cast<int32_t>(order_ticket_ptr->get_label().minor_index_type()), price_index_key, index_count,
               view_count);
}

void internal_algorithm_for_order_ticket_price::remove_global_current_price_index(
    rpc::context& ctx, global_order_manager& mgr,
    const atfw::trade_api::trade_order_ticket_price_index_key& current_price_index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  remove_global_price_index_internal(ctx, mgr, current_price_index_key, order_ticket_ptr,
                                     atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
}

void internal_algorithm_for_order_ticket_price::remove_global_fixed_price_index(
    rpc::context& ctx, global_order_manager& mgr,
    const atfw::trade_api::trade_order_ticket_price_index_key& fixed_price_index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  remove_global_price_index_internal(ctx, mgr, fixed_price_index_key, order_ticket_ptr,
                                     atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
}
