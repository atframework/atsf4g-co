// Copyright 2026 atframework
// Created by owent on 2026-11-30

#include "logic/internal_algorithm_for_order_ticket_price.h"

#include <log/log_wrapper.h>

#include <config/logic_config.h>

//clang-format off
#include <config/compiler/protobuf_prefix.h>
//clang-format on

#include <protocol/config/com.const.config.pb.h>
#include <protocol/config/trade_order.config.pb.h>

//clang-format off
#include <config/compiler/protobuf_suffix.h>
//clang-format on

#include <rpc/rpc_context.h>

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
    const order_ticket_label_one_type_price_map_type& source, int32_t l1_key) {
  auto index_iter = source.find(l1_key);
  if (index_iter == source.end()) {
    return nullptr;
  }

  return index_iter->second.get();
}

const internal_algorithm_for_order_ticket_price::order_ticket_price_map_type*
internal_algorithm_for_order_ticket_price::internal_find_index_l2(
    const order_ticket_label_two_types_price_map_type& source, int32_t l1_key, int32_t l2_key) {
  auto index_iter_l1 = source.find(l1_key);
  if (index_iter_l1 == source.end()) {
    return nullptr;
  }
  if (!index_iter_l1->second) {
    return nullptr;
  }

  return internal_find_index_l1(*index_iter_l1->second, l2_key);
}

const internal_algorithm_for_order_ticket_price::order_ticket_price_map_type*
internal_algorithm_for_order_ticket_price::internal_find_index_l3(
    const order_ticket_label_three_types_price_map_type& source, int32_t l1_key, int32_t l2_key, int32_t l3_key) {
  auto index_iter_l1 = source.find(l1_key);
  if (index_iter_l1 == source.end()) {
    return nullptr;
  }
  if (!index_iter_l1->second) {
    return nullptr;
  }

  return internal_find_index_l2(*index_iter_l1->second, l2_key, l3_key);
}

const global_order_manager::order_ticket_price_map_type*
internal_algorithm_for_order_ticket_price::get_global_price_index(
    global_order_manager& mgr, global_order_manager::global_type_index_data_type& global_index,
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
      mgr.get_global_market_index_set(global_index, view_key.get_search_rule().trade_market_id());
  if (nullptr == market_index) {
    return nullptr;
  }

  // 然后fallback到基础索引
  int32_t rarity = 0;
  for (auto& label_attribute : view_key.get_search_rule().attributes()) {
    if (label_attribute.type() == atfw::trade::EN_TRADE_ORDER_TICKET_LABEL_ATTRIBUTE_RARITY) {
      if (label_attribute.min_value() > 0 && label_attribute.max_value() == label_attribute.min_value()) {
        rarity = label_attribute.min_value();
      }
      break;
    }
  }

  int32_t wearing_part = 0;
  int32_t gear_equip_sub_type = 0;
  int32_t affix_gear_set = 0;
  int32_t career = 0;
  for (auto& label_tag : view_key.get_search_rule().tags()) {
    if (label_tag.type() == atfw::trade::EN_TRADE_ORDER_TICKET_LABEL_TAG_WEARING_PART) {
      if (label_tag.values_size() == 1) {
        wearing_part = label_tag.values(0);
      }
    } else if (label_tag.type() == atfw::trade::EN_TRADE_ORDER_TICKET_LABEL_TAG_GEAR_SUB_TYPE) {
      if (label_tag.values_size() == 1) {
        gear_equip_sub_type = label_tag.values(0);
      }
    } else if (label_tag.type() == atfw::trade::EN_TRADE_ORDER_TICKET_LABEL_TAG_AFFIX_GEAR_SET) {
      if (label_tag.values_size() == 1) {
        affix_gear_set = label_tag.values(0);
      }
    } else if (label_tag.type() == atfw::trade::EN_TRADE_ORDER_TICKET_LABEL_TAG_ROLE_CAREER) {
      if (label_tag.values_size() == 1) {
        career = label_tag.values(0);
      }
    }

    if (wearing_part > 0 && gear_equip_sub_type > 0 && affix_gear_set > 0 && career > 0) {
      break;
    }
  }

  auto& market_price_mode_index = market_index->price_mode_price_index;
  auto& current_price_mode_index = market_price_mode_index[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT];
  auto& fixed_price_mode_index = market_price_mode_index[atfw::trade::EN_TRADE_PRICE_MODE_FIXED];

  // 2层索引 - (稀有度,装备类型)
  if (rarity > 0 && gear_equip_sub_type != 0) {
    auto select_container = get_global_price_index_by_mode(
        view_key.get_search_rule().price_mode(), current_price_mode_index.rarity_gear_equip_sub_type_price_index,
        fixed_price_mode_index.rarity_gear_equip_sub_type_price_index);
    auto rarity_index_iter = select_container->find(rarity);
    if (rarity_index_iter == select_container->end()) {
      return nullptr;
    }
    if (!rarity_index_iter->second) {
      return nullptr;
    }

    auto gear_equip_sub_type_iter = rarity_index_iter->second->find(gear_equip_sub_type);
    if (gear_equip_sub_type_iter == rarity_index_iter->second->end()) {
      return nullptr;
    }

    return gear_equip_sub_type_iter->second.get();
  }

  // 2层索引 - (稀有度,装备位置)
  if (rarity > 0 && wearing_part != 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.rarity_wearing_part_price_index,
                                                           fixed_price_mode_index.rarity_wearing_part_price_index);

    auto rarity_index_iter = select_container->find(rarity);
    if (rarity_index_iter == select_container->end()) {
      return nullptr;
    }
    if (!rarity_index_iter->second) {
      return nullptr;
    }

    auto wearing_part_iter = rarity_index_iter->second->find(wearing_part);
    if (wearing_part_iter == rarity_index_iter->second->end()) {
      return nullptr;
    }

    return wearing_part_iter->second.get();
  }

  // 3层索引 - (职业, 稀有度, 装备类型)
  if (career > 0 && rarity > 0 && gear_equip_sub_type != 0) {
    auto select_container = get_global_price_index_by_mode(
        view_key.get_search_rule().price_mode(), current_price_mode_index.career_rarity_gear_equip_sub_type_price_index,
        fixed_price_mode_index.career_rarity_gear_equip_sub_type_price_index);
    return internal_find_index_l3(*select_container, career, rarity, gear_equip_sub_type);
  }

  // 3层索引 - (职业, 稀有度, 套装ID)
  if (career > 0 && rarity > 0 && affix_gear_set != 0) {
    auto select_container = get_global_price_index_by_mode(
        view_key.get_search_rule().price_mode(), current_price_mode_index.career_rarity_affix_gear_set_price_index,
        fixed_price_mode_index.career_rarity_affix_gear_set_price_index);
    return internal_find_index_l3(*select_container, career, rarity, affix_gear_set);
  }

  // 2层索引 - (职业,装备类型)
  if (career > 0 && gear_equip_sub_type != 0) {
    auto select_container = get_global_price_index_by_mode(
        view_key.get_search_rule().price_mode(), current_price_mode_index.career_gear_equip_sub_type_price_index,
        fixed_price_mode_index.career_gear_equip_sub_type_price_index);
    return internal_find_index_l2(*select_container, career, gear_equip_sub_type);
  }

  // 2层索引 - (职业,装备位置)
  if (career > 0 && wearing_part != 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.career_wearing_part_price_index,
                                                           fixed_price_mode_index.career_wearing_part_price_index);
    return internal_find_index_l2(*select_container, career, wearing_part);
  }

  // 2层索引 - (稀有度,套装ID)
  if (rarity > 0 && affix_gear_set != 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.rarity_affix_gear_set_price_index,
                                                           fixed_price_mode_index.rarity_affix_gear_set_price_index);

    return internal_find_index_l2(*select_container, rarity, affix_gear_set);
  }

  // 2层索引 - (职业,套装ID)
  if (career > 0 && affix_gear_set != 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.career_affix_gear_set_price_index,
                                                           fixed_price_mode_index.career_affix_gear_set_price_index);

    return internal_find_index_l2(*select_container, career, affix_gear_set);
  }

  // 2层索引 - (职业, 稀有度)
  if (career > 0 && rarity > 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.career_rarity_price_index,
                                                           fixed_price_mode_index.career_rarity_price_index);

    return internal_find_index_l2(*select_container, career, rarity);
  }

  // 1层索引 - (装备类型)
  if (gear_equip_sub_type != 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.gear_equip_sub_type_price_index,
                                                           fixed_price_mode_index.gear_equip_sub_type_price_index);

    return internal_find_index_l1(*select_container, gear_equip_sub_type);
  }

  // 1层索引 - (套装ID)
  if (affix_gear_set != 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.affix_gear_set_price_index,
                                                           fixed_price_mode_index.affix_gear_set_price_index);
    return internal_find_index_l1(*select_container, affix_gear_set);
  }

  // 1层索引 - minor_index_type
  if (view_key.get_search_rule().minor_index_type() != 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.minor_index_type_price_index,
                                                           fixed_price_mode_index.minor_index_type_price_index);
    return internal_find_index_l1(*select_container, view_key.get_search_rule().minor_index_type());
  }

  // 1层索引 - 职业
  if (career > 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.career_index_type_price_index,
                                                           fixed_price_mode_index.career_index_type_price_index);

    return internal_find_index_l1(*select_container, career);
  }

  // 1层索引 - 稀有度
  if (rarity > 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.rarity_index_type_price_index,
                                                           fixed_price_mode_index.rarity_index_type_price_index);

    return internal_find_index_l1(*select_container, rarity);
  }

  // 1层索引 - major_index_type
  if (view_key.get_search_rule().major_index_type() != 0) {
    auto select_container = get_global_price_index_by_mode(view_key.get_search_rule().price_mode(),
                                                           current_price_mode_index.major_index_type_price_index,
                                                           fixed_price_mode_index.major_index_type_price_index);

    return internal_find_index_l1(*select_container, view_key.get_search_rule().major_index_type());
  }

  return get_global_price_index_by_mode(view_key.get_search_rule().price_mode(), current_price_mode_index.price_index,
                                        fixed_price_mode_index.price_index);
}

int32_t internal_algorithm_for_order_ticket_price::internal_remove_index_l1(
    order_ticket_label_one_type_price_map_type& source, int32_t l1_key,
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
    return 1;
  }

  return 0;
}

int32_t internal_algorithm_for_order_ticket_price::internal_remove_index_l2(
    order_ticket_label_two_types_price_map_type& source, int32_t l1_key, int32_t l2_key,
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
    order_ticket_label_one_type_price_map_type& source, int32_t l1_key,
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
    order_ticket_label_two_types_price_map_type& source, int32_t l1_key, int32_t l2_key,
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

int32_t internal_algorithm_for_order_ticket_price::internal_add_index_l1_career(
    global_market_index_data_type* market_index_ptr, atfw::trade::EnTradePriceMode price_mode, int32_t rarity,
    const trade_order_ticket_price_index_key& current_index,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return 0;
  }

  if (nullptr == market_index_ptr) {
    return 0;
  }

  auto careers = order_ticket_ptr->get_label_careers();
  if (careers.empty()) {
    return 0;
  }

  auto& market_price_mode_index = market_index_ptr->price_mode_price_index;
  auto& current_price_mode_index = market_price_mode_index[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT];
  auto& fixed_price_mode_index = market_price_mode_index[atfw::trade::EN_TRADE_PRICE_MODE_FIXED];

  int32_t insert_index_counter = 0;

  // 委托单 - (职业) -> (价格, ID) 索引 : 混合商品
  insert_index_counter += internal_add_index_l1_range(
      *get_global_price_index_by_mode(price_mode, current_price_mode_index.career_index_type_price_index,
                                      fixed_price_mode_index.career_index_type_price_index),
      careers, current_index, order_ticket_ptr);

  do {
    if (rarity <= 0) {
      break;
    }

    for (auto& career : careers) {
      // 委托单 - (职业, 稀有度) -> (价格, ID) 索引 : 混合商品
      insert_index_counter += internal_add_index_l2(
          *get_global_price_index_by_mode(price_mode, current_price_mode_index.career_rarity_price_index,
                                          fixed_price_mode_index.career_rarity_price_index),
          career, rarity, current_index, order_ticket_ptr);

      // 委托单 - (职业, 稀有度, 装备类型) -> (推荐分, ID) : 混合商品
      if (!order_ticket_ptr->get_label_gear_equip_sub_types().empty()) {
        auto& rarity_gear_equip_sub_type = (*get_global_price_index_by_mode(
            price_mode, current_price_mode_index.career_rarity_gear_equip_sub_type_price_index,
            fixed_price_mode_index.career_rarity_gear_equip_sub_type_price_index))[career];
        if (!rarity_gear_equip_sub_type) {
          rarity_gear_equip_sub_type = atfw::memory::stl::make_strong_rc<order_ticket_label_two_types_price_map_type>();
        }
        if (rarity_gear_equip_sub_type) {
          insert_index_counter += internal_add_index_l2_range(*rarity_gear_equip_sub_type, rarity,
                                                              order_ticket_ptr->get_label_gear_equip_sub_types(),
                                                              current_index, order_ticket_ptr);
        }
      }

      // 委托单 - (职业, 稀有度, 套装ID) -> (推荐分, ID) : 混合商品
      if (!order_ticket_ptr->get_label_affix_gear_sets().empty()) {
        auto& rarity_affix_gear_set = (*get_global_price_index_by_mode(
            price_mode, current_price_mode_index.career_rarity_affix_gear_set_price_index,
            fixed_price_mode_index.career_rarity_affix_gear_set_price_index))[career];
        if (!rarity_affix_gear_set) {
          rarity_affix_gear_set = atfw::memory::stl::make_strong_rc<order_ticket_label_two_types_price_map_type>();
        }
        if (rarity_affix_gear_set) {
          insert_index_counter +=
              internal_add_index_l2_range(*rarity_affix_gear_set, rarity, order_ticket_ptr->get_label_affix_gear_sets(),
                                          current_index, order_ticket_ptr);
        }
      }
    }
  } while (false);

  // 委托单 - (职业, 装备类型) -> (推荐分, ID) : 混合商品
  if (!order_ticket_ptr->get_label_gear_equip_sub_types().empty()) {
    for (auto& career : careers) {
      insert_index_counter += internal_add_index_l2_range(
          *get_global_price_index_by_mode(price_mode, current_price_mode_index.career_gear_equip_sub_type_price_index,
                                          fixed_price_mode_index.career_gear_equip_sub_type_price_index),
          career, order_ticket_ptr->get_label_gear_equip_sub_types(), current_index, order_ticket_ptr);
    }
  }

  // 委托单 - (职业, 套装ID) -> (推荐分, ID) : 混合商品
  if (!order_ticket_ptr->get_label_affix_gear_sets().empty()) {
    for (auto& career : careers) {
      insert_index_counter += internal_add_index_l2_range(
          *get_global_price_index_by_mode(price_mode, current_price_mode_index.career_affix_gear_set_price_index,
                                          fixed_price_mode_index.career_affix_gear_set_price_index),
          career, order_ticket_ptr->get_label_affix_gear_sets(), current_index, order_ticket_ptr);
    }
  }

  // 委托单 - (职业, 穿戴位置) -> (推荐分, ID) : 混合商品
  if (!order_ticket_ptr->get_label_wearing_parts().empty()) {
    for (auto& career : careers) {
      insert_index_counter += internal_add_index_l2_range(
          *get_global_price_index_by_mode(price_mode, current_price_mode_index.career_wearing_part_price_index,
                                          fixed_price_mode_index.career_wearing_part_price_index),
          career, order_ticket_ptr->get_label_wearing_parts(), current_index, order_ticket_ptr);
    }
  }

  return insert_index_counter;
}

int32_t internal_algorithm_for_order_ticket_price::internal_remove_index_l1_career(
    global_market_index_data_type* market_index_ptr, atfw::trade::EnTradePriceMode price_mode, int32_t previous_rarity,
    const trade_order_ticket_price_index_key& current_index,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  int32_t remove_index_counter = 0;

  if (nullptr == market_index_ptr) {
    return 0;
  }

  if (!order_ticket_ptr) {
    return 0;
  }

  auto careers = order_ticket_ptr->get_label_careers();
  if (careers.empty()) {
    return 0;
  }

  auto& market_price_mode_index = market_index_ptr->price_mode_price_index;
  auto& current_price_mode_index = market_price_mode_index[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT];
  auto& fixed_price_mode_index = market_price_mode_index[atfw::trade::EN_TRADE_PRICE_MODE_FIXED];

  // 委托单 - (职业) -> (价格, ID) 索引 : 混合商品
  remove_index_counter += internal_remove_index_l1_range(
      *get_global_price_index_by_mode(price_mode, current_price_mode_index.career_index_type_price_index,
                                      fixed_price_mode_index.career_index_type_price_index),
      careers, current_index);

  do {
    if (previous_rarity <= 0) {
      break;
    }

    for (auto& career : careers) {
      // 委托单 - (职业, 稀有度) -> (价格, ID) 索引 : 混合商品
      remove_index_counter += internal_remove_index_l2(
          *get_global_price_index_by_mode(price_mode, current_price_mode_index.career_rarity_price_index,
                                          fixed_price_mode_index.career_rarity_price_index),
          career, previous_rarity, current_index);

      // 委托单 - (职业, 稀有度, 装备类型) -> (推荐分, ID) 推荐索引
      if (!order_ticket_ptr->get_label_gear_equip_sub_types().empty()) {
        auto& rarity_gear_equip_sub_type = (*get_global_price_index_by_mode(
            price_mode, current_price_mode_index.career_rarity_gear_equip_sub_type_price_index,
            fixed_price_mode_index.career_rarity_gear_equip_sub_type_price_index))[career];
        if (!rarity_gear_equip_sub_type) {
          rarity_gear_equip_sub_type = atfw::memory::stl::make_strong_rc<order_ticket_label_two_types_price_map_type>();
        }
        if (rarity_gear_equip_sub_type) {
          remove_index_counter +=
              internal_remove_index_l2_range(*rarity_gear_equip_sub_type, previous_rarity,
                                             order_ticket_ptr->get_label_gear_equip_sub_types(), current_index);
        }
      }

      // 委托单 - (职业, 稀有度, 套装ID) -> (推荐分, ID) 推荐索引
      if (!order_ticket_ptr->get_label_affix_gear_sets().empty()) {
        auto& rarity_affix_gear_set = (*get_global_price_index_by_mode(
            price_mode, current_price_mode_index.career_rarity_affix_gear_set_price_index,
            fixed_price_mode_index.career_rarity_affix_gear_set_price_index))[career];
        if (!rarity_affix_gear_set) {
          rarity_affix_gear_set = atfw::memory::stl::make_strong_rc<order_ticket_label_two_types_price_map_type>();
        }
        if (rarity_affix_gear_set) {
          remove_index_counter += internal_remove_index_l2_range(
              *rarity_affix_gear_set, previous_rarity, order_ticket_ptr->get_label_affix_gear_sets(), current_index);
        }
      }
    }
  } while (false);

  // 委托单 - (职业, 装备类型) -> (推荐分, ID) 推荐索引
  if (!order_ticket_ptr->get_label_gear_equip_sub_types().empty()) {
    for (auto& career : careers) {
      remove_index_counter += internal_remove_index_l2_range(
          *get_global_price_index_by_mode(price_mode, current_price_mode_index.career_gear_equip_sub_type_price_index,
                                          fixed_price_mode_index.career_gear_equip_sub_type_price_index),
          career, order_ticket_ptr->get_label_gear_equip_sub_types(), current_index);
    }
  }

  // 委托单 - (职业, 套装ID) -> (推荐分, ID) 推荐索引
  if (!order_ticket_ptr->get_label_affix_gear_sets().empty()) {
    for (auto& career : careers) {
      remove_index_counter += internal_remove_index_l2_range(
          *get_global_price_index_by_mode(price_mode, current_price_mode_index.career_affix_gear_set_price_index,
                                          fixed_price_mode_index.career_affix_gear_set_price_index),
          career, order_ticket_ptr->get_label_affix_gear_sets(), current_index);
    }
  }

  // 委托单 - (职业, 穿戴位置) -> (推荐分, ID) 推荐索引
  if (!order_ticket_ptr->get_label_wearing_parts().empty()) {
    for (auto& career : careers) {
      remove_index_counter += internal_remove_index_l2_range(
          *get_global_price_index_by_mode(price_mode, current_price_mode_index.career_wearing_part_price_index,
                                          fixed_price_mode_index.career_wearing_part_price_index),
          career, order_ticket_ptr->get_label_wearing_parts(), current_index);
    }
  }

  return remove_index_counter;
}

bool internal_algorithm_for_order_ticket_price::is_valid_index_price_and_bound(
    const trade_order_ticket_price_index_key& order_index_info,
    const atfw::trade::DTradeOrderTicketSearchBound& search_bound_info,
    const trade_order_ticket_price_index_key& saved_bound_info, atfw::trade::EnTradePriceMode price_mode,
    int32_t min_price, int32_t max_price) {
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
  if (order_index_info < trade_order_ticket_price_index_key{price_mode, bound_price, bound_order_id}) {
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
    atfw::trade::EnTradePriceMode price_mode, int32_t search_min_price, int32_t search_max_price,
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

  time_t now = atfw::util::time::time_utility::get_now();
  auto metric_start_timepoint = std::chrono::steady_clock::now();

  // 记录一下搜索点，减少重复查找
  trade_order_ticket_price_index_key searched_key = {
      price_mode, std::max(view_key.get_search_rule().min_price(), search_min_price), 0};
  if (previous_page_bound.price() > searched_key.price) {
    searched_key.price = previous_page_bound.price();
    searched_key.order_ticket_id = previous_page_bound.trade_order_ticket_id();
  }
  // 优先从视图索引中查找
  do {
    auto index_view_cache = mgr.get_index_view_price_index(global_index, view_key, next_expired_timepoint);
    if (!index_view_cache) {
      break;
    }
    FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from existed view {}", view_key.get_search_rule().ShortDebugString());

    // 从已有视图里搜索要考虑分页，从搜索规则最小价格开始
    auto iter = index_view_cache->view_index.lower_bound(searched_key);
    if (iter != index_view_cache->view_index.end() &&
        iter->first == trade_order_ticket_price_index_key{iter->first.price_type, previous_page_bound.price(),
                                                          previous_page_bound.trade_order_ticket_id()}) {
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
    } else {
      query_has_more_data = true;
    }
  } while (false);

  // 已找到对应数量
  if (output.size() >= count) {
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
  //? FIMXME(owentou): 后续看情况要不要优化双索引补单
  auto price_index = internal_algorithm_for_order_ticket_price::get_global_price_index(mgr, global_index, view_key,
                                                                                       parent_index_view, false);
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
  auto price_iter = price_index->lower_bound(searched_key);
  do {
    int32_t index_count = 0;
    auto new_index_view_cache =
        mgr.mutable_index_view_price_index(global_index, view_key, next_expired_timepoint, metrics_data);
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
    order_ticket_price_map_type::size_type before_cached_order_count = new_index_view_cache.second->view_index.size();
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
      if (!view_key.match(price_iter->second->get_label())) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} not match label:\n{}",
                     price_iter->second->get_order_ticket_id(), price_iter->second->get_label().ShortDebugString());
#endif
        continue;
      }

      if (index_count >= index_view_cache_max_order_count) {
        new_index_view_cache.second->more_data = true;
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
        FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from new view: {} index_count >= index_view_cache_max_order_count",
                     price_iter->second->get_order_ticket_id());
#endif
        break;
      }

      auto use_stored_price_index_key = price_mode == atfw::trade::EN_TRADE_PRICE_MODE_FIXED
                                            ? price_iter->second->get_stored_global_fixed_price_index()
                                            : price_iter->second->get_stored_global_current_price_index();
      new_index_view_cache.second->view_index[use_stored_price_index_key] = price_iter->second;
      ++index_count;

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

      if (output.size() >= count &&
          new_index_view_cache.second->view_index.size() >
              static_cast<order_ticket_price_map_type::size_type>(index_view_cache_max_order_count)) {
        break;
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

  if (output.size() >= count) {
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
  // 按最分页参数调整搜索范围
  if (trade_order_ticket_price_index_key{searched_key.price_type, previous_page_bound.price(),
                                         previous_page_bound.trade_order_ticket_id()} > searched_key) {
    searched_key = {searched_key.price_type, previous_page_bound.price(), previous_page_bound.trade_order_ticket_id()};
  }
  price_iter = price_index->lower_bound(searched_key);
  for (; price_iter != price_index->end(); ++price_iter) {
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
    if (!view_key.match(price_iter->second->get_label())) {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} not match label:\n{}",
                   price_iter->second->get_order_ticket_id(), price_iter->second->get_label().ShortDebugString());
#endif
      continue;
    }

    if (!is_valid_index_price_and_bound(price_iter->first, previous_page_bound, output_bound, price_mode,
                                        search_min_price, search_max_price)) {
      continue;
    } else {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
      FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from global index: {} is_valid_index_price_and_bound",
                   price_iter->second->get_order_ticket_id());
#endif
    }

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
  return;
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

  auto type_index_ptr = mgr.mutable_global_type_index_set(mgr.global_index_, order_ticket_ptr->get_area_code(),
                                                          order_ticket_ptr->get_order_type());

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
      market_index_ptr = mgr.mutable_global_market_index_set(*type_index_ptr, order_ticket_ptr->get_trade_market_id());
    }
    if (!market_index_ptr) {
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

    // 推荐位 - (职业,...)
    do {
      if (global_price_index_mode::kAll != index_mode || order_ticket_ptr->get_label_careers().empty()) {
        break;
      }

      index_count += internal_add_index_l1_career(market_index_ptr, price_mode, order_ticket_ptr->get_label_rarity(),
                                                  price_index_key, order_ticket_ptr);
      if (is_current_price) {
        order_ticket::manager_accessor::set_stored_global_current_price_career_index(
            *order_ticket_ptr, !order_ticket_ptr->get_label_careers().empty());
        break;
      }
      if (is_fixed_price) {
        order_ticket::manager_accessor::set_stored_global_fixed_price_career_index(
            *order_ticket_ptr, !order_ticket_ptr->get_label_careers().empty());
        break;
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

    // (交易行ID) -> (稀有度, 装备位置) -> (价格, ID) 索引 : 混合商品
    do {
      if (global_price_index_mode::kAll != index_mode) {
        break;
      }
      if (order_ticket_ptr->get_label_rarity() <= 0) {
        break;
      }

      bool previous_wearing_part = false;
      do {
        if (is_current_price) {
          previous_wearing_part = order_ticket_ptr->get_stored_global_current_price_wearing_part_index();
          break;
        }
        if (is_fixed_price) {
          previous_wearing_part = order_ticket_ptr->get_stored_global_fixed_price_wearing_part_index();
          break;
        }
      } while (false);

      if (previous_wearing_part != order_ticket_ptr->get_label_wearing_parts().empty()) {
        break;
      }

      index_count += internal_add_index_l2_range(
          price_mode_price_index.rarity_wearing_part_price_index, order_ticket_ptr->get_label_rarity(),
          order_ticket_ptr->get_label_wearing_parts(), price_index_key, order_ticket_ptr);

      if (is_current_price) {
        order_ticket::manager_accessor::set_stored_global_current_price_wearing_part_index(
            *order_ticket_ptr, !order_ticket_ptr->get_label_wearing_parts().empty());
        break;
      }
      if (is_fixed_price) {
        order_ticket::manager_accessor::set_stored_global_fixed_price_wearing_part_index(
            *order_ticket_ptr, !order_ticket_ptr->get_label_wearing_parts().empty());
        break;
      }
    } while (false);

    // 委托单 - (装备类型) -> (价格, ID) 索引 : 混合商品
    // 委托单 - (稀有度, 装备类型) -> (价格, ID) 索引 : 混合商品
    do {
      if (global_price_index_mode::kAll != index_mode) {
        break;
      }
      bool previous_gear_equip_sub_type = false;
      do {
        if (is_current_price) {
          previous_gear_equip_sub_type = order_ticket_ptr->get_stored_global_current_price_gear_equip_sub_type_index();
          break;
        }
        if (is_fixed_price) {
          previous_gear_equip_sub_type = order_ticket_ptr->get_stored_global_fixed_price_gear_equip_sub_type_index();
          break;
        }
      } while (false);
      if (previous_gear_equip_sub_type != order_ticket_ptr->get_label_gear_equip_sub_types().empty()) {
        break;
      }

      int32_t rarity = order_ticket_ptr->get_label_rarity();
      index_count += internal_add_index_l1_range(price_mode_price_index.gear_equip_sub_type_price_index,
                                                 order_ticket_ptr->get_label_gear_equip_sub_types(), price_index_key,
                                                 order_ticket_ptr);
      index_count += internal_add_index_l2_range(price_mode_price_index.rarity_gear_equip_sub_type_price_index, rarity,
                                                 order_ticket_ptr->get_label_gear_equip_sub_types(), price_index_key,
                                                 order_ticket_ptr);

      if (is_current_price) {
        order_ticket::manager_accessor::set_stored_global_current_price_gear_equip_sub_type_index(
            *order_ticket_ptr, !order_ticket_ptr->get_label_gear_equip_sub_types().empty());
        break;
      }
      if (is_fixed_price) {
        order_ticket::manager_accessor::set_stored_global_fixed_price_gear_equip_sub_type_index(
            *order_ticket_ptr, !order_ticket_ptr->get_label_gear_equip_sub_types().empty());
        break;
      }
    } while (false);

    // 委托单 - (套装ID) -> (价格, ID) 索引 : 混合商品
    // 委托单 - (稀有度, 套装ID) -> (价格, ID) 索引 : 混合商品
    do {
      if (global_price_index_mode::kAll != index_mode) {
        break;
      }
      bool previous_affix_gear_set = false;
      do {
        if (is_current_price) {
          previous_affix_gear_set = order_ticket_ptr->get_stored_global_current_price_affix_gear_set_index();
          break;
        }
        if (is_fixed_price) {
          previous_affix_gear_set = order_ticket_ptr->get_stored_global_fixed_price_affix_gear_set_index();
          break;
        }
      } while (false);

      if (previous_affix_gear_set != order_ticket_ptr->get_label_affix_gear_sets().empty()) {
        break;
      }

      int32_t rarity = order_ticket_ptr->get_label_rarity();
      index_count +=
          internal_add_index_l1_range(price_mode_price_index.affix_gear_set_price_index,
                                      order_ticket_ptr->get_label_affix_gear_sets(), price_index_key, order_ticket_ptr);
      index_count +=
          internal_add_index_l2_range(price_mode_price_index.rarity_affix_gear_set_price_index, rarity,
                                      order_ticket_ptr->get_label_affix_gear_sets(), price_index_key, order_ticket_ptr);

      if (is_current_price) {
        order_ticket::manager_accessor::set_stored_global_current_price_affix_gear_set_index(
            *order_ticket_ptr, !order_ticket_ptr->get_label_affix_gear_sets().empty());
        break;
      }
      if (is_fixed_price) {
        order_ticket::manager_accessor::set_stored_global_fixed_price_affix_gear_set_index(
            *order_ticket_ptr, !order_ticket_ptr->get_label_affix_gear_sets().empty());
        break;
      }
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

      if (index_view_cache.first.match(order_ticket_ptr->get_label())) {
        if (index_view_cache.second) {
          index_view_cache.second->view_index[price_index_key] = order_ticket_ptr;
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
    mgr.maybe_gc_global_index(order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type(), *type_index_ptr,
                              metric_data);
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
    atfw::trade_api::trade_order_ticket_price_index_key current_price_index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  add_global_price_index_internal(ctx, mgr, current_price_index_key, order_ticket_ptr,
                                  atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
}

void internal_algorithm_for_order_ticket_price::add_global_fixed_price_index(
    rpc::context& ctx, global_order_manager& mgr,
    atfw::trade_api::trade_order_ticket_price_index_key fixed_price_index_key,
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

  auto type_index_ptr = mgr.get_global_type_index_set(mgr.global_index_, order_ticket_ptr->get_area_code(),
                                                      order_ticket_ptr->get_order_type());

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
    market_index_ptr = mgr.get_global_market_index_set(*type_index_ptr, order_ticket_ptr->get_trade_market_id());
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

    // 推荐位 - (职业,...)
    do {
      if (is_current_price && !order_ticket_ptr->get_stored_global_current_price_career_index()) {
        break;
      }
      if (is_fixed_price && !order_ticket_ptr->get_stored_global_fixed_price_career_index()) {
        break;
      }

      index_count +=
          internal_remove_index_l1_career(market_index_ptr, price_mode, rarity, price_index_key, order_ticket_ptr);

      if (is_current_price) {
        order_ticket::manager_accessor::set_stored_global_current_price_career_index(*order_ticket_ptr, false);
      }
      if (is_fixed_price) {
        order_ticket::manager_accessor::set_stored_global_fixed_price_career_index(*order_ticket_ptr, false);
      }
    } while (false);

    // (交易行ID) -> (稀有度) -> (价格, ID) 索引 : 混合商品
    do {
      index_count +=
          internal_remove_index_l1(price_mode_price_index.rarity_index_type_price_index, rarity, price_index_key);
    } while (false);

    // (交易行ID) -> (稀有度, 穿戴位置) -> (价格, ID) 索引 : 混合商品
    do {
      if (is_current_price && !order_ticket_ptr->get_stored_global_current_price_wearing_part_index()) {
        break;
      }
      if (is_fixed_price && !order_ticket_ptr->get_stored_global_fixed_price_wearing_part_index()) {
        break;
      }

      index_count += internal_remove_index_l2_range(price_mode_price_index.rarity_wearing_part_price_index, rarity,
                                                    order_ticket_ptr->get_label_wearing_parts(), price_index_key);
      if (is_current_price) {
        order_ticket::manager_accessor::set_stored_global_current_price_wearing_part_index(*order_ticket_ptr, false);
        break;
      }
      if (is_fixed_price) {
        order_ticket::manager_accessor::set_stored_global_fixed_price_wearing_part_index(*order_ticket_ptr, false);
        break;
      }
    } while (false);

    // 委托单 - (装备类型) -> (价格, ID) 索引 : 混合商品
    // 委托单 - (稀有度, 装备类型) -> (价格, ID) 索引 : 混合商品
    do {
      if (is_current_price && !order_ticket_ptr->get_stored_global_current_price_gear_equip_sub_type_index()) {
        break;
      }
      if (is_fixed_price && !order_ticket_ptr->get_stored_global_fixed_price_gear_equip_sub_type_index()) {
        break;
      }

      index_count +=
          internal_remove_index_l1_range(price_mode_price_index.gear_equip_sub_type_price_index,
                                         order_ticket_ptr->get_label_gear_equip_sub_types(), price_index_key);

      index_count +=
          internal_remove_index_l2_range(price_mode_price_index.rarity_gear_equip_sub_type_price_index, rarity,
                                         order_ticket_ptr->get_label_gear_equip_sub_types(), price_index_key);

      if (is_current_price) {
        order_ticket::manager_accessor::set_stored_global_current_price_gear_equip_sub_type_index(*order_ticket_ptr,
                                                                                                  false);
        break;
      }
      if (is_fixed_price) {
        order_ticket::manager_accessor::set_stored_global_fixed_price_gear_equip_sub_type_index(*order_ticket_ptr,
                                                                                                false);
        break;
      }
    } while (false);

    // 委托单 - (套装ID) -> (价格, ID) 索引 : 混合商品
    // 委托单 - (稀有度, 套装ID) -> (价格, ID) 索引 : 混合商品
    do {
      if (is_current_price && !order_ticket_ptr->get_stored_global_current_price_affix_gear_set_index()) {
        break;
      }
      if (is_fixed_price && !order_ticket_ptr->get_stored_global_fixed_price_affix_gear_set_index()) {
        break;
      }

      index_count += internal_remove_index_l1_range(price_mode_price_index.affix_gear_set_price_index,
                                                    order_ticket_ptr->get_label_affix_gear_sets(), price_index_key);

      index_count += internal_remove_index_l2_range(price_mode_price_index.rarity_affix_gear_set_price_index, rarity,
                                                    order_ticket_ptr->get_label_affix_gear_sets(), price_index_key);

      if (is_current_price) {
        order_ticket::manager_accessor::set_stored_global_current_price_affix_gear_set_index(*order_ticket_ptr, false);
        break;
      }
      if (is_fixed_price) {
        order_ticket::manager_accessor::set_stored_global_fixed_price_affix_gear_set_index(*order_ticket_ptr, false);
        break;
      }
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

      if (index_view_cache.first.match(order_ticket_ptr->get_label())) {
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
    mgr.maybe_gc_global_index(order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type(), *type_index_ptr,
                              metric_data);

    // market_index_ptr = nullptr;
    mgr.cleanup_global_market_index_set(*type_index_ptr, order_ticket_ptr->get_trade_market_id());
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
    atfw::trade_api::trade_order_ticket_price_index_key current_price_index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  remove_global_price_index_internal(ctx, mgr, current_price_index_key, order_ticket_ptr,
                                     atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
}

void internal_algorithm_for_order_ticket_price::remove_global_fixed_price_index(
    rpc::context& ctx, global_order_manager& mgr,
    atfw::trade_api::trade_order_ticket_price_index_key fixed_price_index_key,
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  remove_global_price_index_internal(ctx, mgr, fixed_price_index_key, order_ticket_ptr,
                                     atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
}
