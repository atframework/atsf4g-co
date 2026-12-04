// Copyright 2026 atframework
// Created by owent on 2026-11-30

#include "logic/internal_algorithm_for_leak_checking.h"

#include <config/logic_config.h>
#include <rpc/rpc_common_types.h>
#include <rpc/rpc_context.h>

//clang-format off
#include <config/compiler/protobuf_prefix.h>
//clang-format on

#include <google/protobuf/duration.pb.h>
#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/config/com.const.config.pb.h>
#include <protocol/config/com.struct.trade.config.pb.h>
#include <protocol/config/trade_order.config.pb.h>
#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>
#include <protocol/pbdesc/trade_index_service.pb.h>

//clang-format off
#include <config/compiler/protobuf_suffix.h>
//clang-format on

#include "data/order_utility.h"
#include "logic/internal_algorithm_for_order_ticket_price.h"
#include "logic/internal_algorithm_for_order_ticket_recommend_score.h"

namespace {

static absl::node_hash_map<uintptr_t, size_t>& get_last_id_check_bound() {
  static absl::node_hash_map<uintptr_t, size_t> instance;
  return instance;
}

static absl::node_hash_map<uintptr_t, internal_algorithm_for_leak_checking::price_key>& get_last_price_check_bound() {
  static absl::node_hash_map<uintptr_t, internal_algorithm_for_leak_checking::price_key> instance;
  return instance;
}

static absl::node_hash_map<uintptr_t, internal_algorithm_for_leak_checking::recommend_score_key>&
get_last_recommend_score_check_bound() {
  static absl::node_hash_map<uintptr_t, internal_algorithm_for_leak_checking::recommend_score_key> instance;
  return instance;
}

static absl::node_hash_map<uintptr_t, bool>& get_current_check_status_map() {
  static absl::node_hash_map<uintptr_t, bool> instance;
  return instance;
}

static std::chrono::system_clock::duration& get_cpu_time_per_tick() {
  static std::chrono::system_clock::duration instance;
  return instance;
}

static uint32_t& get_index_leak_checking_round_count() {
  static uint32_t instance = 0;
  return instance;
}

template <class>
struct order_ticket_map_key_getter;

template <class Value, class Less, class Allocator>
struct order_ticket_map_key_getter<
    absl::btree_map<atfw::trade_api::trade_order_ticket_price_index_key, Value, Less, Allocator>> {
  static atfw::trade_api::trade_order_ticket_price_index_key get_stored_key(
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
      atfw::trade::EnTradePriceMode price_mode) {
    if (!order_ticket_ptr) {
      return atfw::trade_api::trade_order_ticket_price_index_key::get_invalid_instance();
    }

    if (price_mode == atfw::trade::EN_TRADE_PRICE_MODE_CURRENT) {
      return order_ticket_ptr->get_stored_global_current_price_index();
    } else {
      // 一口价
      return order_ticket_ptr->get_stored_global_fixed_price_index();
    }
  }
};

template <class Value, class Less, class Allocator>
struct order_ticket_map_key_getter<
    absl::btree_map<atfw::trade_api::trade_order_ticket_recommend_score_index_key, Value, Less, Allocator>> {
  static atfw::trade_api::trade_order_ticket_recommend_score_index_key get_stored_key(
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
    if (!order_ticket_ptr) {
      return atfw::trade_api::trade_order_ticket_recommend_score_index_key::get_invalid_instance();
    }

    return order_ticket_ptr->get_stored_global_recommend_score_index();
  }
};

template <class Key, class Less, class Allocator, class... Args>
static bool index_leak_checking_by_base_internal(
    rpc::context& /*ctx*/,
    absl::btree_map<Key, atfw::util::memory::strong_rc_ptr<order_ticket>, Less, Allocator>& price_score_index,
    internal_algorithm_for_leak_checking::order_ticket_id_map_type& base_id_index, Key& last_key,
    internal_algorithm_for_leak_checking::dimision_info& info, Args&&... args) {
  uint32_t checked_id_count = 0;
  bool need_next_tick = true;
  do {
    auto check_iter = price_score_index.lower_bound(last_key);
    if (check_iter == price_score_index.end()) {
      // 一轮检查完成
      need_next_tick = false;
      break;
    }
    if (check_iter->first == last_key) {
      check_iter++;
    }
    if (check_iter == price_score_index.end()) {
      // 一轮检查完成
      need_next_tick = false;
      break;
    }

    // 最多检查global_index_leak_checking_round_count个
    checked_id_count = 0;
    std::vector<std::tuple<Key, std::string>> leak_keys;
    for (; check_iter != price_score_index.end(); check_iter++) {
      auto order_ticket_ptr = check_iter->second;
      do {
        if (!order_ticket_ptr) {
          // 泄漏
          leak_keys.push_back(std::make_tuple(check_iter->first, "nullptr"));
          break;
        }

        if (base_id_index.find(order_ticket_ptr->get_order_ticket_id()) == base_id_index.end()) {
          // 泄漏
          leak_keys.push_back(std::make_tuple(check_iter->first, "not in base_id_index"));
          break;
        }

        // 比较order_ticket内部数据是否一致
        auto& base_order_ticket = base_id_index[order_ticket_ptr->get_order_ticket_id()];
        auto& check_order_ticket = check_iter->second;

        auto base_price_index =
            order_ticket_map_key_getter<absl::btree_map<Key, atfw::util::memory::strong_rc_ptr<order_ticket>, Less,
                                                        Allocator>>::get_stored_key(base_order_ticket,
                                                                                    std::forward<Args>(args)...);
        auto check_price_index =
            order_ticket_map_key_getter<absl::btree_map<Key, atfw::util::memory::strong_rc_ptr<order_ticket>, Less,
                                                        Allocator>>::get_stored_key(check_order_ticket,
                                                                                    std::forward<Args>(args)...);
        // 价格 id的key不一致
        if (base_price_index != check_price_index || base_price_index != check_iter->first ||
            check_price_index != check_iter->first) {
          // 泄漏
          leak_keys.push_back(std::make_tuple(check_iter->first, "not same price_id"));
          break;
        }
      } while (false);
      last_key = check_iter->first;
      checked_id_count++;
      if (checked_id_count >= info.max_check_count) {
        check_iter++;
        break;
      }
    }
    if (check_iter == price_score_index.end()) {
      // 一轮检查完成
      need_next_tick = false;
    }

    LOCAL_DEBUG_LOG(
        "LEAKCHECKING {} price_score_index size {} checked_id_count {} leak size {} need_next_tick {} end {}",
        info.index_name, price_score_index.size(), checked_id_count, leak_keys.size(), need_next_tick,
        check_iter == price_score_index.end());

    for (auto& leak_key : leak_keys) {
      price_score_index.erase(std::get<0>(leak_key));
      // TODO(any): OSSLOG
    }
  } while (false);
  return need_next_tick;
}

static bool is_current_round_check_finished_internal(uintptr_t key) {
  if (get_current_check_status_map().find(key) == get_current_check_status_map().end()) {
    return false;
  }
  if (get_current_check_status_map()[key]) {
    LOCAL_DEBUG_LOG("LEAKCHECKING key {} return true", key);
  }
  return get_current_check_status_map()[key];
}

static void set_current_round_check_finished_internal(uintptr_t key) {
  LOCAL_DEBUG_LOG("LEAKCHECKING key {} set true", key);
  get_current_check_status_map()[key] = true;
}

template <class IndexType>
static bool is_current_round_check_finished(IndexType& id_index) {
  uintptr_t key = reinterpret_cast<uintptr_t>(&id_index);
  return is_current_round_check_finished_internal(key);
}
template <class IndexType>
static void set_current_round_check_finished(IndexType& id_index) {
  uintptr_t key = reinterpret_cast<uintptr_t>(&id_index);
  set_current_round_check_finished_internal(key);
}

static internal_algorithm_for_leak_checking::price_key& get_index_last_key(
    internal_algorithm_for_leak_checking::order_ticket_price_map_type& price_index) {
  uintptr_t key = reinterpret_cast<uintptr_t>(&price_index);
  if (get_last_price_check_bound().find(key) == get_last_price_check_bound().end()) {
    get_last_price_check_bound()[key] =
        internal_algorithm_for_leak_checking::price_key::min(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
  }
  return get_last_price_check_bound()[key];
}
static internal_algorithm_for_leak_checking::recommend_score_key& get_index_last_key(
    internal_algorithm_for_leak_checking::order_ticket_recommend_score_map_type& recommend_score_index) {
  uintptr_t key = reinterpret_cast<uintptr_t>(&recommend_score_index);
  if (get_last_recommend_score_check_bound().find(key) == get_last_recommend_score_check_bound().end()) {
    get_last_recommend_score_check_bound()[key] = internal_algorithm_for_leak_checking::recommend_score_key::min(
        atfw::trade::EnTradePriceMode::EN_TRADE_PRICE_MODE_CURRENT);
  }
  return get_last_recommend_score_check_bound()[key];
}

template <class IndexType, class... Args>
static bool underlying_index_leak_checking_by_base(
    rpc::context& ctx, IndexType& price_score_index,
    internal_algorithm_for_leak_checking::order_ticket_id_map_type& base_id_index,
    internal_algorithm_for_leak_checking::dimision_info& info, Args&&... args) {
  LOCAL_DEBUG_LOG("LEAKCHECKING key {} price_mode {}", reinterpret_cast<uintptr_t>(&price_score_index),
                  static_cast<int32_t>(info.price_mode));

  if (is_current_round_check_finished(price_score_index)) {
    return false;
  }

  if (price_score_index.empty()) {
    set_current_round_check_finished(price_score_index);
    return false;
  }
  auto& last_key = get_index_last_key(price_score_index);
  if (price_score_index.rbegin()->first <= last_key) {
    set_current_round_check_finished(price_score_index);
    return false;
  }
  if (index_leak_checking_by_base_internal(ctx, price_score_index, base_id_index, last_key, info,
                                           std::forward<Args>(args)...)) {
    return true;
  }
  // 全部检查结束
  set_current_round_check_finished(price_score_index);
  return false;
}

template <class IndexType, class InfoValueType, class... Args>
static bool one_layer_index_leak_checking_by_base(
    rpc::context& ctx, IndexType& one_layer_recommend_score_index,
    internal_algorithm_for_leak_checking::order_ticket_id_map_type& base_id_index,
    internal_algorithm_for_leak_checking::dimision_info& info, InfoValueType& info_val1, Args&&... args) {
  uintptr_t key = reinterpret_cast<uintptr_t>(&one_layer_recommend_score_index);
  if (is_current_round_check_finished_internal(key)) {
    return false;
  }
  bool local_need_next_tick_check = false;
  for (auto& index_data : one_layer_recommend_score_index) {
    if (!index_data.second) {
      continue;
    }
    info_val1 = index_data.first;
    if (underlying_index_leak_checking_by_base(ctx, *index_data.second, base_id_index, info,
                                               std::forward<Args>(args)...)) {
      local_need_next_tick_check = true;
    }
    info_val1 = 0;
  }
  if (!local_need_next_tick_check) {
    set_current_round_check_finished_internal(key);
  }
  return local_need_next_tick_check;
}

template <class IndexType, class InfoValueType1, class InfoValueType2, class... Args>
static bool two_layer_index_leak_checking_by_base(
    rpc::context& ctx, IndexType& two_layer_price_index,
    internal_algorithm_for_leak_checking::order_ticket_id_map_type& base_id_index,
    internal_algorithm_for_leak_checking::dimision_info& info, InfoValueType1& info_val1, InfoValueType2& info_val2,
    Args&&... args) {
  uintptr_t key = reinterpret_cast<uintptr_t>(&two_layer_price_index);
  if (is_current_round_check_finished_internal(key)) {
    return false;
  }
  bool local_need_next_tick_check = false;

  for (auto& two_layer_index_data : two_layer_price_index) {
    if (!two_layer_index_data.second) {
      continue;
    }
    info_val1 = two_layer_index_data.first;
    if (one_layer_index_leak_checking_by_base(ctx, *two_layer_index_data.second, base_id_index, info, info_val2,
                                              std::forward<Args>(args)...)) {
      local_need_next_tick_check = true;
    }
    info_val1 = 0;
  }
  if (!local_need_next_tick_check) {
    set_current_round_check_finished_internal(key);
  }
  return local_need_next_tick_check;
}
template <class IndexType, class... Args>
static bool three_layer_index_leak_checking_by_base(
    rpc::context& ctx, IndexType& three_layer_price_index,
    internal_algorithm_for_leak_checking::order_ticket_id_map_type& base_id_index,
    internal_algorithm_for_leak_checking::dimision_info& info, int32_t& info_val1, int32_t& info_val2,
    int32_t& info_val3, Args&&... args) {
  uintptr_t key = reinterpret_cast<uintptr_t>(&three_layer_price_index);
  if (is_current_round_check_finished_internal(key)) {
    return false;
  }
  bool local_need_next_tick_check = false;

  for (auto& three_layer_index_data : three_layer_price_index) {
    if (!three_layer_index_data.second) {
      continue;
    }
    info_val1 = three_layer_index_data.first;
    if (two_layer_index_leak_checking_by_base(ctx, *three_layer_index_data.second, base_id_index, info, info_val2,
                                              info_val3, std::forward<Args>(args)...)) {
      local_need_next_tick_check = true;
    }
    info_val1 = 0;
  }
  if (!local_need_next_tick_check) {
    set_current_round_check_finished_internal(key);
  }
  return local_need_next_tick_check;
}

}  // namespace

// 商城维度索引泄漏检查
// 新增索引结构也在这个里面添加代码
bool internal_algorithm_for_leak_checking::market_price_index_leak_checking_by_base_internal(
    rpc::context& ctx, global_market_price_index_data_type& market_price_index, order_ticket_id_map_type& base_id_index,
    dimision_info& info) {
  uintptr_t market_key = reinterpret_cast<uintptr_t>(&market_price_index);
  if (is_current_round_check_finished_internal(market_key)) {
    return false;
  }
  bool need_next_tick_check = false;

  // global_market_price_index_data_type::order_ticket_price_map_type price_index;
  auto& price_index = market_price_index.price_index;
  info.index_name = "market price_index";
  if (underlying_index_leak_checking_by_base(ctx, price_index, base_id_index, info, info.price_mode)) {
    need_next_tick_check = true;
  }

  // global_market_price_index_data_type::order_ticket_label_one_type_price_map_type major_index_type_price_index;
  auto& major_index_type_price_index = market_price_index.major_index_type_price_index;
  info.index_name = "market major_index_type_price_index";
  if (one_layer_index_leak_checking_by_base(ctx, major_index_type_price_index, base_id_index, info, info.major_val,
                                            info.price_mode)) {
    need_next_tick_check = true;
  }

  // global_market_price_index_data_type::order_ticket_label_one_type_price_map_type minor_index_type_price_index;
  auto& minor_index_type_price_index = market_price_index.minor_index_type_price_index;
  info.index_name = "market minor_index_type_price_index";
  if (one_layer_index_leak_checking_by_base(ctx, minor_index_type_price_index, base_id_index, info, info.minor_val,
                                            info.price_mode)) {
    need_next_tick_check = true;
  }

  // global_market_price_index_data_type::order_ticket_label_one_type_price_map_type rarity_index_type_price_index;
  auto& rarity_index_type_price_index = market_price_index.rarity_index_type_price_index;
  info.index_name = "market rarity_index_type_price_index";
  if (one_layer_index_leak_checking_by_base(ctx, rarity_index_type_price_index, base_id_index, info, info.rarity,
                                            info.price_mode)) {
    need_next_tick_check = true;
  }

  // custom_price_index;
  auto& custom_price_index = market_price_index.custom_price_index;
  for (auto& custom_index_data : custom_price_index) {
    info.custom_index_type = custom_index_data.first;
    info.index_name = "market custom_price_index";
    if (one_layer_index_leak_checking_by_base(ctx, custom_index_data.second, base_id_index, info,
                                              info.custom_index_value, info.price_mode)) {
      need_next_tick_check = true;
    }
    info.custom_index_type = 0;
  }

  // rarity_custom_price_index;
  auto& rarity_custom_price_index = market_price_index.rarity_custom_price_index;
  for (auto& custom_index_data : rarity_custom_price_index) {
    info.custom_index_type = custom_index_data.first;
    info.index_name = "market rarity_custom_price_index";
    if (two_layer_index_leak_checking_by_base(ctx, custom_index_data.second, base_id_index, info, info.rarity,
                                              info.custom_index_value, info.price_mode)) {
      need_next_tick_check = true;
    }
    info.custom_index_type = 0;
  }

  // 添加新索引可以在此添加，类似上面的索引，一层索引，二层索引的方式

  if (!need_next_tick_check) {
    set_current_round_check_finished_internal(market_key);
    return false;
  }
  return need_next_tick_check;
}

// 商城维度推荐泄漏检查
// 新增推荐也在这个里面添加代码
bool internal_algorithm_for_leak_checking::market_recommend_score_index_leak_checking_by_base_internal(
    rpc::context& ctx, global_market_index_data_type& market_index_data, order_ticket_id_map_type& base_id_index,
    dimision_info& info) {
  uintptr_t market_key = reinterpret_cast<uintptr_t>(&market_index_data);
  if (is_current_round_check_finished_internal(market_key)) {
    return false;
  }
  bool need_next_tick_check = false;
  LOCAL_DEBUG_LOG("LEAKCHECKING check market_recommend_score_index");
  // 20240723
  // global_market_index_data_type::order_ticket_recommend_score_map_type recommend_score_index;;
  auto& recommend_score_index = market_index_data.recommend_score_index;
  info.index_name = "market recommend_score_index";
  if (underlying_index_leak_checking_by_base(ctx, recommend_score_index, base_id_index, info)) {
    need_next_tick_check = true;
  }

  // global_market_index_data_type::order_ticket_label_one_type_recommend_score_map_type
  // recommend_major_index_type_recommend_score_index;
  auto& recommend_major_index_type_recommend_score_index =
      market_index_data.recommend_major_index_type_recommend_score_index;
  info.index_name = "market recommend_major_index_type_recommend_score_index";
  if (one_layer_index_leak_checking_by_base(ctx, recommend_major_index_type_recommend_score_index, base_id_index, info,
                                            info.major_val)) {
    need_next_tick_check = true;
  }

  // global_market_index_data_type::order_ticket_label_one_type_recommend_score_map_type
  // recommend_minor_index_type_recommend_score_index;
  auto& recommend_minor_index_type_recommend_score_index =
      market_index_data.recommend_minor_index_type_recommend_score_index;
  info.index_name = "market recommend_minor_index_type_recommend_score_index";
  if (one_layer_index_leak_checking_by_base(ctx, recommend_minor_index_type_recommend_score_index, base_id_index, info,
                                            info.minor_val)) {
    need_next_tick_check = true;
  }

  // global_market_index_data_type::order_ticket_label_one_type_recommend_score_map_type
  // recommend_rarity_recommend_score_index;
  auto& recommend_rarity_recommend_score_index = market_index_data.recommend_rarity_recommend_score_index;
  info.index_name = "market recommend_rarity_recommend_score_index";
  if (one_layer_index_leak_checking_by_base(ctx, recommend_rarity_recommend_score_index, base_id_index, info,
                                            info.rarity)) {
    need_next_tick_check = true;
  }

  auto& recommend_custom_recommend_score_index = market_index_data.recommend_custom_recommend_score_index;
  for (auto& custom_index_data : recommend_custom_recommend_score_index) {
    info.custom_index_type = custom_index_data.first;
    info.index_name = "market recommend_custom_recommend_score_index";
    if (one_layer_index_leak_checking_by_base(ctx, custom_index_data.second, base_id_index, info,
                                              info.custom_index_value)) {
      need_next_tick_check = true;
    }
    info.custom_index_type = 0;
  }

  auto& recommend_rarity_custom_recommend_score_index = market_index_data.recommend_rarity_custom_recommend_score_index;
  for (auto& custom_index_data : recommend_rarity_custom_recommend_score_index) {
    info.custom_index_type = custom_index_data.first;
    info.index_name = "market recommend_rarity_custom_recommend_score_index";
    if (two_layer_index_leak_checking_by_base(ctx, custom_index_data.second, base_id_index, info, info.rarity,
                                              info.custom_index_value)) {
      need_next_tick_check = true;
    }
    info.custom_index_type = 0;
  }

  // global_market_index_data_type::order_ticket_recommend_publish_new_map_type recommend_publish_new_index;
  auto& recommend_publish_new_index = market_index_data.recommend_publish_new_index;
  do {
    uintptr_t key = reinterpret_cast<uintptr_t>(&recommend_publish_new_index);
    if (is_current_round_check_finished_internal(key)) {
      break;
    }
    bool local_need_next_tick_check = false;
    info.index_name = "market recommend_publish_new_index";
    for (auto& publish_rarity : recommend_publish_new_index) {
      info.publish_time = publish_rarity.first;
      for (auto& rarity_data : publish_rarity.second) {
        info.rarity = rarity_data.first;
        if (underlying_index_leak_checking_by_base(ctx, rarity_data.second, base_id_index, info)) {
          need_next_tick_check = true;
          local_need_next_tick_check = true;
        }
        info.rarity = 0;
      }
      info.publish_time = 0;
    }
    if (!local_need_next_tick_check) {
      set_current_round_check_finished_internal(key);
    }
  } while (false);

  // 添加新推荐可以在此添加，类似上面的推荐，一层推荐，二层推荐的方式

  if (!need_next_tick_check) {
    set_current_round_check_finished_internal(market_key);
    return false;
  }
  return need_next_tick_check;
}

internal_algorithm_for_leak_checking::internal_algorithm_for_leak_checking() : new_check_leaking_(false) {}

internal_algorithm_for_leak_checking::~internal_algorithm_for_leak_checking() {}

void internal_algorithm_for_leak_checking::start_new_leak_checking() {
  const auto& order_server_cfg = tradesvr_order_get_service_cfg();

  get_index_leak_checking_round_count() = order_server_cfg.global_index_leak_checking_round_count();

  get_cpu_time_per_tick() = std::chrono::duration_cast<std::chrono::system_clock::duration>(
      std::chrono::seconds{order_server_cfg.cpu_time_per_tick().seconds()} +
      std::chrono::nanoseconds{order_server_cfg.cpu_time_per_tick().nanos()});

  if (get_cpu_time_per_tick() < std::chrono::milliseconds{4}) {
    get_cpu_time_per_tick() =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds{4});
  }
  if (get_index_leak_checking_round_count() < 500) {
    get_index_leak_checking_round_count() = 500;
  }

  get_last_id_check_bound().clear();
  get_last_price_check_bound().clear();
  get_last_recommend_score_check_bound().clear();
  get_current_check_status_map().clear();
  new_check_leaking_ = true;
}

// 在tick内检查索引泄漏
void internal_algorithm_for_leak_checking::tick(rpc::context& ctx) {
  if (global_order_manager::me()->is_instance_destroyed() || global_order_manager::me()->closing_) {
    return;
  }
  if (!new_check_leaking_) {
    return;
  }
  LOCAL_DEBUG_LOG("LEAKCHECKING new tick!!!!");

  auto& global_index = global_order_manager::me()->global_index_;
  bool need_next_tick_check = false;

  // global_area_index_data_type::order_ticket_id_map_type id_index;
  need_next_tick_check = need_next_tick_check || id_index_leak_checking_by_slot(ctx, global_index.id_index);
  LOCAL_DEBUG_LOG("LEAKCHECKING need_next_tick_check {}", need_next_tick_check);

  // global_area_index_data_type::absl::node_hash_map<int32_t, std::unique_ptr<global_market_index_map_type>> area_index
  for (auto area_iter = global_index.area_index.begin(); area_iter != global_index.area_index.end(); area_iter++) {
    if (!area_iter->second) {
      continue;
    }
    dimision_info info;
    info.area_code = area_iter->first;
    info.max_check_count = get_index_leak_checking_round_count();

    auto& order_type_index_map = area_iter->second;
    for (auto order_type_index_iter = order_type_index_map->begin();
         order_type_index_iter != order_type_index_map->end(); order_type_index_iter++) {
      info.order_type = order_type_index_iter->first;
      auto& type_index_data = order_type_index_iter->second;

      // global_type_index_data_type::order_ticket_id_map_type id_index
      do {
        uintptr_t key = reinterpret_cast<uintptr_t>(&type_index_data.id_index);
        if (is_current_round_check_finished_internal(key)) {
          break;
        }
        if (type_index_data.id_index.empty()) {
          LOCAL_DEBUG_LOG("LEAKCHECKING order_type {} type_index_data.id_index empty!!!", info.order_type);
          break;
        }
        LOCAL_DEBUG_LOG("LEAKCHECKING check type_index_data.id_index");
        if (id_index_leak_checking_by_slot(ctx, type_index_data.id_index)) {
          need_next_tick_check = true;
        }
        LOCAL_DEBUG_LOG("LEAKCHECKING need_next_tick_check {}", need_next_tick_check);
      } while (false);

      // global_type_index_data_type::atfw::memory::stl::unordered_map<int32_t, order_ticket_product_price_map_type>
      // price_mode_price_index;
      do {
        uintptr_t key = reinterpret_cast<uintptr_t>(&type_index_data.price_mode_price_index);
        if (is_current_round_check_finished_internal(key)) {
          break;
        }
        if (type_index_data.price_mode_price_index.empty()) {
          LOCAL_DEBUG_LOG("LEAKCHECKING order_type {} type_index_data.price_mode_price_index empty!!!",
                          info.order_type);
          break;
        }
        bool local_need_next_tick = false;
        for (auto& price_mode_data : type_index_data.price_mode_price_index) {
          info.price_mode = static_cast<atfw::trade::EnTradePriceMode>(price_mode_data.first);
          auto& price_mode_index = price_mode_data.second;
          LOCAL_DEBUG_LOG("LEAKCHECKING order_type {} check type_index_data.price_mode_price_index price_mode {}",
                          info.order_type, static_cast<int32_t>(info.price_mode));
          for (auto& product_price_index : price_mode_index) {
            if (!product_price_index.second) {
              continue;
            }
            auto& product_key = product_price_index.first;
            info.market_id = product_key.trade_market_id();
            info.product_id = product_key.trade_product_id();
            info.index_name = "global_type_index_data_type price_mode_price_index";

            auto& price_index = *product_price_index.second;
            if (price_index.empty()) {
              LOCAL_DEBUG_LOG("LEAKCHECKING order_type {} {} price_mode {} price_index empty!!!", info.order_type,
                              info.index_name, static_cast<int32_t>(info.price_mode));
              continue;
            }
            LOCAL_DEBUG_LOG("LEAKCHECKING order_type {} price_mode {} product_id {} price_index_leak_checking_by_base",
                            info.order_type, static_cast<int32_t>(info.price_mode), info.product_id);
            if (underlying_index_leak_checking_by_base(ctx, price_index, type_index_data.id_index, info,
                                                       info.price_mode)) {
              need_next_tick_check = true;
              local_need_next_tick = true;
            }
            LOCAL_DEBUG_LOG("LEAKCHECKING need_next_tick_check {}", need_next_tick_check);
          }
        }
        if (!local_need_next_tick) {
          set_current_round_check_finished_internal(key);
        }
      } while (false);

      // global_type_index_data_type::absl::node_hash_map<int32_t, std::unique_ptr<global_market_index_data_type>>
      // market_index;
      do {
        uintptr_t key = reinterpret_cast<uintptr_t>(&type_index_data.market_index);
        if (is_current_round_check_finished_internal(key)) {
          break;
        }
        if (type_index_data.market_index.empty()) {
          LOCAL_DEBUG_LOG("LEAKCHECKING order_type {} type_index_data.market_index empty!!!", info.order_type);
          break;
        }
        bool local_need_next_tick = false;
        for (auto& market_data : type_index_data.market_index) {
          if (!market_data.second) {
            continue;
          }
          info.market_id = market_data.first;
          LOCAL_DEBUG_LOG("LEAKCHECKING order_type {} check type_index_data.market_index market_id {}", info.order_type,
                          info.market_id);

          // 索引数据
          // global_market_index_data_type::atfw::memory::stl::unordered_map<int32_t,
          // global_market_price_index_data_type> price_mode_price_index;
          auto& market_price_index = market_data.second->price_mode_price_index;
          if (market_price_index_leak_checking_by_base(ctx, market_price_index, type_index_data.id_index, info)) {
            need_next_tick_check = true;
            local_need_next_tick = true;
          }
          // 推荐数据
          if (market_recommend_score_index_leak_checking_by_base_internal(ctx, *market_data.second,
                                                                          type_index_data.id_index, info)) {
            need_next_tick_check = true;
            local_need_next_tick = true;
          }

          LOCAL_DEBUG_LOG("LEAKCHECKING need_next_tick_check {}", need_next_tick_check);
        }
        if (!local_need_next_tick) {
          set_current_round_check_finished_internal(key);
        }
      } while (false);

      // global_type_index_data_type::order_ticket_product_recommend_score_map_type product_recommend_score_index;
      do {
        uintptr_t key = reinterpret_cast<uintptr_t>(&type_index_data.product_recommend_score_index);
        if (is_current_round_check_finished_internal(key)) {
          break;
        }
        if (type_index_data.product_recommend_score_index.empty()) {
          LOCAL_DEBUG_LOG("LEAKCHECKING order_type {} type_index_data.product_recommend_score_index empty!!!",
                          info.order_type);
          break;
        }
        LOCAL_DEBUG_LOG("LEAKCHECKING order_type {} check type_index_data.product_recommend_score_index",
                        info.order_type);
        bool local_need_next_tick = false;
        for (auto& product_price_index : type_index_data.product_recommend_score_index) {
          if (!product_price_index.second) {
            continue;
          }
          auto& product_key = product_price_index.first;
          info.market_id = product_key.trade_market_id();
          info.product_id = product_key.trade_product_id();
          info.index_name = "product_recommend_score_index";

          if (underlying_index_leak_checking_by_base(ctx, *product_price_index.second.get(), type_index_data.id_index,
                                                     info)) {
            need_next_tick_check = true;
            local_need_next_tick = true;
          }
          LOCAL_DEBUG_LOG("LEAKCHECKING need_next_tick_check {}", need_next_tick_check);
        }
        if (!local_need_next_tick) {
          set_current_round_check_finished_internal(key);
        }
      } while (false);
    }
  }
  if (!need_next_tick_check) {
    new_check_leaking_ = false;
    LOCAL_DEBUG_LOG("LEAKCHECKING new_check_leaking_ = false");
  }
}

bool internal_algorithm_for_leak_checking::market_price_index_leak_checking_by_base(
    rpc::context& ctx,
    atfw::memory::stl::unordered_map<int32_t, global_market_price_index_data_type>& market_price_index,
    order_ticket_id_map_type& base_id_index, dimision_info& info) {
  bool need_next_tick_check = false;
  for (auto& price_mode_data : market_price_index) {
    info.price_mode = static_cast<atfw::trade::EnTradePriceMode>(price_mode_data.first);
    LOCAL_DEBUG_LOG("LEAKCHECKING check market_price_index price_mode {}", static_cast<int32_t>(info.price_mode));
    if (market_price_index_leak_checking_by_base_internal(ctx, price_mode_data.second, base_id_index, info)) {
      need_next_tick_check = true;
    }
  }
  return need_next_tick_check;
}

bool internal_algorithm_for_leak_checking::id_index_leak_checking_by_slot(rpc::context& ctx,
                                                                          order_ticket_id_map_type& id_index) {
  if (is_current_round_check_finished(id_index)) {
    return false;
  }
  if (id_index.empty()) {
    LOCAL_DEBUG_LOG("LEAKCHECKING id_index empty!!!");
    set_current_round_check_finished(id_index);
    return false;
  }
  auto& last_key = get_id_index_last_key(id_index);
  LOCAL_DEBUG_LOG("LEAKCHECKING id_index last_key {}", last_key);
  if (last_key >= id_index.size()) {
    set_current_round_check_finished(id_index);
    return false;
  }

  std::vector<std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>> leak_global_index_orders;
  auto id_index_iter = std::next(id_index.begin(), static_cast<int64_t>(last_key));
  if (id_index_iter == id_index.end()) {
    set_current_round_check_finished(id_index);
    return false;
  }

  // 分帧执行，使用cpu_time_per_tick来限制
  auto now = ctx.logical_now();
  auto tick_start = now;
  size_t triggered_count = 0;
  // 检查global_index_.id_index泄漏
  for (; last_key < id_index.size() && id_index_iter != id_index.end(); last_key++, id_index_iter++) {
    ++triggered_count;
    if ((triggered_count & 7) == 0) {
      atfw::util::time::time_utility::update();
      now = ctx.logical_now();
      if ((now - tick_start) > get_cpu_time_per_tick()) {
        break;
      }
    }

    id_index_leak_checking_by_slot_internal(ctx, id_index_iter, leak_global_index_orders);
  }

  LOCAL_DEBUG_LOG("LEAKCHECKING id_index last_key {} id_index.size {} check count {}", last_key, id_index.size(),
                  triggered_count);

  for (auto& leak_global_index_order : leak_global_index_orders) {
    global_order_manager::me()->process_global_index_leak_recycle(ctx, leak_global_index_order);
  }
  if (id_index_iter != id_index.end()) {
    return true;
  }
  // 全部检查结束
  set_current_round_check_finished(id_index);
  return false;
}

void internal_algorithm_for_leak_checking::id_index_leak_checking_by_slot_internal(
    rpc::context& ctx, order_ticket_id_map_type::iterator& id_index_iter,
    std::vector<std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>>& leak_global_index_orders) {
  auto trade_order_ticket_id = id_index_iter->first;
  auto order_ticket_ptr = id_index_iter->second;
  if (!order_ticket_ptr) {
    FWLOGWARNING("LEAKCHECKING order id {} nullptr", trade_order_ticket_id);
    return;
  }
  auto area_code = order_ticket_ptr->get_area_code();
  auto order_type = order_ticket_ptr->get_order_type();

  // slot_id从1开始
  int32_t slot_id = order_ticket_ptr->get_slot_id();
  if (slot_id <= 0 || slot_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
    // 索引发生泄漏
    leak_global_index_orders.push_back(std::make_pair(order_ticket_ptr, "Invalid_SlotId"));
    return;
  }

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data_ptr = nullptr;
  global_order_manager::me()->mutable_slot_data(ctx, area_code, slot_id, false, slot_group, slot_data_ptr);
  if (!slot_group || !slot_data_ptr) {
    // 索引发生泄漏
    leak_global_index_orders.push_back(std::make_pair(order_ticket_ptr, "MutableSlotData_Fail"));
    return;
  }
  slot_data_set_type& slot_data = *slot_data_ptr;

  // slot可删除
  if (global_order_manager::me()->is_slot_removable(slot_data)) {
    // 索引发生泄漏
    leak_global_index_orders.push_back(std::make_pair(order_ticket_ptr, "Slot_Removable"));
    return;
  }
  auto is_slot_running = global_order_manager::me()->is_slot_order_type_running(slot_data, order_type);
  // slot未运行
  if (!is_slot_running) {
    // 索引发生泄漏
    leak_global_index_orders.push_back(std::make_pair(order_ticket_ptr, "Slot_Not_Running"));
    return;
  }

  // 获取slot内订单
  auto slot_order_ticket_iter = slot_data.slot_order_ticket_id_index.find(trade_order_ticket_id);
  if (slot_order_ticket_iter == slot_data.slot_order_ticket_id_index.end()) {
    // 索引发生泄漏
    leak_global_index_orders.push_back(std::make_pair(order_ticket_ptr, "No_Slot_OrderTicket"));
    return;
  }
  auto slot_order_ticket = slot_order_ticket_iter->second;
  if (!slot_order_ticket) {
    // 索引发生泄漏
    leak_global_index_orders.push_back(std::make_pair(order_ticket_ptr, "OrderTicket_Nullptr"));
    return;
  }
}

size_t& internal_algorithm_for_leak_checking::get_id_index_last_key(order_ticket_id_map_type& id_index) {
  uintptr_t key = reinterpret_cast<uintptr_t>(&id_index);
  if (get_last_id_check_bound().find(key) == get_last_id_check_bound().end()) {
    get_last_id_check_bound()[key] = 0;
  }
  return get_last_id_check_bound()[key];
}
