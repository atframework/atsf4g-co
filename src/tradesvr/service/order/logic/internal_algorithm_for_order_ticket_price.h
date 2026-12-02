// Copyright 2026 atframework
// Created by owent on 2026-11-30

#pragma once

#include "logic/global_order_manager.h"

class internal_algorithm_for_order_ticket_price {
 private:
  friend class global_order_manager;
  using global_type_index_data_type = global_order_manager::global_type_index_data_type;
  using index_view_price_cache_type = global_order_manager::index_view_price_cache_type;
  using metrics_market_data = global_order_manager::metrics_market_data;
  using order_ticket_price_map_type = global_order_manager::order_ticket_price_map_type;
  using trade_order_ticket_price_index_key = global_order_manager::trade_order_ticket_price_index_key;
  using global_market_index_data_type = global_order_manager::global_market_index_data_type;
  using order_ticket_product_price_map_type = global_order_manager::order_ticket_product_price_map_type;
  using order_ticket_label_one_type_price_map_type = global_order_manager::order_ticket_label_one_type_price_map_type;
  using order_ticket_label_two_types_price_map_type = global_order_manager::order_ticket_label_two_types_price_map_type;
  using order_ticket_label_three_types_price_map_type =
      global_order_manager::order_ticket_label_three_types_price_map_type;

  static const order_ticket_price_map_type* internal_find_index_l1(
      const order_ticket_label_one_type_price_map_type& source, int32_t l1_key);

  static const order_ticket_price_map_type* internal_find_index_l2(
      const order_ticket_label_two_types_price_map_type& source, int32_t l1_key, int32_t l2_key);

  static const order_ticket_price_map_type* internal_find_index_l3(
      const order_ticket_label_three_types_price_map_type& source, int32_t l1_key, int32_t l2_key, int32_t l3_key);

  static const global_order_manager::order_ticket_price_map_type* get_global_price_index(
      global_order_manager& mgr, global_type_index_data_type& global_index,
      const atfw::trade_api::product_label_view_key& view_key,
      atfw::util::memory::strong_rc_ptr<index_view_price_cache_type>& parent_index_view_lifetime,
      bool allow_from_index_view);

  static int32_t internal_remove_index_l1(order_ticket_label_one_type_price_map_type& source, int32_t l1_key,
                                          const trade_order_ticket_price_index_key& index_key);

  template <class T>
  static int32_t internal_remove_index_l1_range(order_ticket_label_one_type_price_map_type& source,
                                                gsl::span<T> l1_keys,
                                                const trade_order_ticket_price_index_key& index_key) {
    int32_t ret = 0;
    for (auto& l1_key : l1_keys) {
      ret += internal_remove_index_l1(source, l1_key, index_key);
    }
    return ret;
  }

  static int32_t internal_remove_index_l2(order_ticket_label_two_types_price_map_type& source, int32_t l1_key,
                                          int32_t l2_key, const trade_order_ticket_price_index_key& index_key);

  template <class T>
  static int32_t internal_remove_index_l2_range(order_ticket_label_two_types_price_map_type& source, int32_t l1_key,
                                                gsl::span<T> l2_keys,
                                                const trade_order_ticket_price_index_key& index_key) {
    int32_t ret = 0;
    auto iter = source.find(l1_key);
    if (iter == source.end()) {
      return ret;
    }
    if (!iter->second) {
      source.erase(l1_key);
      return ret;
    }

    for (auto& l2_key : l2_keys) {
      if (internal_remove_index_l1(*iter->second, l2_key, index_key)) {
        ++ret;
      }
    }

    if (iter->second->empty()) {
      source.erase(l1_key);
    }
    return ret;
  }

  static int32_t internal_add_index_l1(order_ticket_label_one_type_price_map_type& source, int32_t l1_key,
                                       const trade_order_ticket_price_index_key& index_key,
                                       const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  template <class T>
  static int32_t internal_add_index_l1_range(order_ticket_label_one_type_price_map_type& source, gsl::span<T> l1_keys,
                                             const trade_order_ticket_price_index_key& index_key,
                                             const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
    int32_t ret = 0;
    for (auto& l1_key : l1_keys) {
      ret += internal_add_index_l1(source, l1_key, index_key, order_ticket_ptr);
    }
    return ret;
  }

  static int32_t internal_add_index_l2(order_ticket_label_two_types_price_map_type& source, int32_t l1_key,
                                       int32_t l2_key, const trade_order_ticket_price_index_key& index_key,
                                       const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  template <class T>
  static int32_t internal_add_index_l2_range(order_ticket_label_two_types_price_map_type& source, int32_t l1_key,
                                             gsl::span<T> l2_keys, const trade_order_ticket_price_index_key& index_key,
                                             const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
    int32_t ret = 0;
    auto& l1_index = source[l1_key];
    if (!l1_index) {
      l1_index.reset(new order_ticket_label_one_type_price_map_type());
    }
    if (!l1_index) {
      return ret;
    }

    for (auto& l2_key : l2_keys) {
      ret += internal_add_index_l1(*l1_index, l2_key, index_key, order_ticket_ptr);
    }
    return ret;
  }

  static int32_t internal_add_index_l1_career(global_market_index_data_type* market_index_ptr,
                                              atfw::trade::EnTradePriceMode price_mode, int32_t rarity,
                                              const trade_order_ticket_price_index_key& index_key,
                                              const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  static int32_t internal_remove_index_l1_career(
      global_market_index_data_type* market_index_ptr, atfw::trade::EnTradePriceMode price_mode,
      int32_t previous_rarity, const trade_order_ticket_price_index_key& index_key,
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  // 统一判断获取的数据是否满足价格和bound
  static bool is_valid_index_price_and_bound(const trade_order_ticket_price_index_key& order_index_info,
                                             const atfw::trade::DTradeOrderTicketSearchBound& search_bound_info,
                                             const trade_order_ticket_price_index_key& saved_bound_info,
                                             atfw::trade::EnTradePriceMode price_mode, int32_t min_price,
                                             int32_t max_price);

  /**
   * @brief 执行带视图索引的搜索(基于价格)
   *
   * @param ctx 上下文
   * @param global_index 全局索引数据集
   * @param area_code 区域码
   * @param order_type 委托单类型
   * @param view_key 视图索引Key
   * @param price_mode 价格类型
   * @param search_min_price 搜索价格下限
   * @param search_max_price 搜索价格上限
   * @param previous_page_bound 搜索翻页边界（上一次搜索分页的最后一个商品）
   * @param count 搜索数量
   * @param next_expired_timepoint 更新视图过期时间
   * @param allow_out_of_index_view 允许视图外搜索（最后一个视图也要搜索视图外数据）
   * @param output 输出数据
   * @param output_bound 输出数据已搜索边界
   * @param query_has_more_data 该请求是否还有后续数据
   * @param metrics_data 指标统计
   * @return 已经完成搜索（没有后续数据了）返回true，可能需要下一个索引搜索返回false
   */
  static bool search_price_with_index_view(
      rpc::context& ctx, global_order_manager& mgr, global_type_index_data_type& global_index, int32_t area_code,
      int32_t order_type, const atfw::trade_api::product_label_view_key& view_key,
      atfw::trade::EnTradePriceMode price_mode, int32_t search_min_price, int32_t search_max_price,
      const atfw::trade::DTradeOrderTicketSearchBound& previous_page_bound, int32_t count,
      std::chrono::system_clock::time_point next_expired_timepoint, bool allow_out_of_index_view,
      ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderTicketMeta>& output,
      atfw::trade_api::trade_order_ticket_price_index_key& output_bound, bool& query_has_more_data,
      const std::shared_ptr<metrics_market_data>& metrics_data);

  static bool is_valid_pirce_mode(atfw::trade::EnTradePriceMode price_mode);

  static void put_into_index(atfw::util::memory::strong_rc_ptr<order_ticket_price_map_type>& index_ptr,
                             atfw::trade_api::trade_order_ticket_price_index_key& price_index_key,
                             const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
                             int32_t& index_count);

  static void add_global_price_index_internal(rpc::context& ctx, global_order_manager& mgr,
                                              atfw::trade_api::trade_order_ticket_price_index_key price_index_key,
                                              const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
                                              atfw::trade::EnTradePriceMode price_mode);

  static void remove_global_price_index_internal(
      rpc::context& ctx, global_order_manager& mgr, atfw::trade_api::trade_order_ticket_price_index_key price_index_key,
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
      atfw::trade::EnTradePriceMode price_mode);

  static void add_global_current_price_index(
      rpc::context& ctx, global_order_manager& mgr,
      atfw::trade_api::trade_order_ticket_price_index_key current_price_index_key,
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);
  static void remove_global_current_price_index(
      rpc::context& ctx, global_order_manager& mgr,
      atfw::trade_api::trade_order_ticket_price_index_key current_price_index_key,
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  static void add_global_fixed_price_index(rpc::context& ctx, global_order_manager& mgr,
                                           atfw::trade_api::trade_order_ticket_price_index_key fixed_price_index_key,
                                           const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);
  static void remove_global_fixed_price_index(rpc::context& ctx, global_order_manager& mgr,
                                              atfw::trade_api::trade_order_ticket_price_index_key fixed_price_index_key,
                                              const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);
};
