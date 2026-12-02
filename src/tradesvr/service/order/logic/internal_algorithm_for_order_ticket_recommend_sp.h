// Copyright 2026 atframework
// Created by owent on 2026-11-30

#pragma once

#include <gsl/select-gsl.h>

#include "logic/global_order_manager.h"

class internal_algorithm_for_order_ticket_recommend_score {
 private:
  friend class global_order_manager;
  using global_market_index_data_type = global_order_manager::global_market_index_data_type;
  using trade_order_ticket_recommend_score_index_key =
      global_order_manager::trade_order_ticket_recommend_score_index_key;
  using metrics_market_data = global_order_manager::metrics_market_data;
  using order_ticket_recommend_score_map_type = global_order_manager::order_ticket_recommend_score_map_type;
  using global_type_index_data_type = global_order_manager::global_type_index_data_type;
  using index_view_recommend_score_cache_type = global_order_manager::index_view_recommend_score_cache_type;
  using order_ticket_label_one_type_recommend_score_map_type =
      global_order_manager::order_ticket_label_one_type_recommend_score_map_type;
  using order_ticket_label_two_types_recommend_score_map_type =
      global_order_manager::order_ticket_label_two_types_recommend_score_map_type;
  using order_ticket_label_three_types_recommend_score_map_type =
      global_order_manager::order_ticket_label_three_types_recommend_score_map_type;

  /**
   * @brief 执行带视图索引的搜索(基于推荐分)
   *
   * @param ctx 上下文
   * @param index_set 索引数据集
   * @param view_key 视图索引Key(可选)
   * @param count 搜索数量
   * @param output 输出数据
   * @param output_bound 输出数据已搜索边界
   * @param more_data 索引集合是否还有新数据
   * @param metrics_data 指标统计
   * @return 已经完成搜索（没有后续数据了）返回true，可能需要下一个索引搜索返回false
   */
  static bool search_recommend_with_index_view(
      rpc::context& ctx, const order_ticket_recommend_score_map_type& index_set,
      const atfw::trade_api::product_label_view_key* view_key, int32_t count,
      ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderTicketMeta>& output,
      trade_order_ticket_recommend_score_index_key& output_bound, bool& more_data,
      const std::shared_ptr<metrics_market_data>& metrics_data);

  /**
   * @brief 推荐分推荐
   *
   * @param ctx 上下文
   * @param market_index_set 交易行索引数据集
   * @param rule 推荐规则
   * @param output 输出数据
   * @param metrics_data 指标统计
   */
  static void recommend_by_sp_score(rpc::context& ctx, global_order_manager& mgr, int32_t area_code, int32_t order_type,
                                    int32_t trade_market_id, global_type_index_data_type& global_index,
                                    const global_market_index_data_type& market_index_set,
                                    const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
                                    std::chrono::system_clock::time_point next_expired_timepoint,
                                    atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
                                    const std::shared_ptr<metrics_market_data>& metrics_data);

  static bool internal_recommend_by_sp_score(
      rpc::context& ctx, global_order_manager& mgr, global_type_index_data_type& global_index, int32_t area_code,
      int32_t order_type, const global_market_index_data_type& market_index_set,
      const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
      std::chrono::system_clock::time_point next_expired_timepoint, bool allow_out_of_index_view,
      const atfw::trade_api::product_label_view_key* view_key, atfw::trade::EnTradePriceMode price_mode,
      int32_t search_min_price, int32_t search_max_price, atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
      trade_order_ticket_recommend_score_index_key& searched_key,
      const std::shared_ptr<metrics_market_data>& metrics_data);

  /**
   * @brief 新上架推荐
   *
   * @param ctx 上下文
   * @param market_index_set 交易行索引数据集
   * @param rule 推荐规则
   * @param output 输出数据
   * @param metrics_data 指标统计
   */
  static void recommend_by_publish_new(rpc::context& ctx, global_order_manager& mgr,
                                       const global_market_index_data_type& market_index_set, int32_t trade_market_id,
                                       const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
                                       atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
                                       const std::shared_ptr<metrics_market_data>& metrics_data);

  /**
   * @brief 热销（销量）推荐
   *
   * @param ctx 上下文
   * @param market_index_set 交易行索引数据集
   * @param type_index_set 外层类型索引数据集
   * @param rule 推荐规则
   * @param output 输出数据
   * @param metrics_data 指标统计
   */
  static void recommend_by_best_selling_amount(
      rpc::context& ctx, global_order_manager& mgr,
      const ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>& best_selling_set,
      const global_market_index_data_type& market_index_set, int32_t trade_market_id,
      const global_type_index_data_type& type_index_set, const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
      atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
      const std::shared_ptr<metrics_market_data>& metrics_data);

  /**
   * @brief 热销（提价）推荐
   *
   * @param ctx 上下文
   * @param market_index_set 交易行索引数据集
   * @param type_index_set 外层类型索引数据集
   * @param rule 推荐规则
   * @param output 输出数据
   * @param metrics_data 指标统计
   */
  static void recommend_by_best_selling_price_increase(
      rpc::context& ctx, global_order_manager& mgr,
      const ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>& best_selling_set,
      const global_market_index_data_type& market_index_set, int32_t trade_market_id,
      const global_type_index_data_type& type_index_set, const atfw::trade::DTradeRecommendOrderTicketBasicRule& rule,
      atfw::trade::DTradeRecommendOrderTicketBasicResult& output,
      const std::shared_ptr<metrics_market_data>& metrics_data);

  /**
   * @brief 指定稀有度和二级大类推荐
   *
   * @param ctx 上下文
   * @param market_index_set 交易行索引数据集
   * @param rule 推荐规则
   * @param output 输出数据
   * @param metrics_data 指标统计
   */
  static void recommend_by_rarity_wearing_part(
      rpc::context& ctx, global_order_manager& mgr, const global_market_index_data_type& market_index_set,
      int32_t trade_market_id, const atfw::trade::DTradeRecommendOrderTicketRarityWearingPartRule& rule,
      ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeRecommendOrderTicketRarityWearingPartResult>& output,
      const std::shared_ptr<metrics_market_data>& metrics_data);

  static const order_ticket_recommend_score_map_type* internal_find_index_l1(
      const order_ticket_label_one_type_recommend_score_map_type& source, int32_t l1_key);

  static const order_ticket_recommend_score_map_type* internal_find_index_l2(
      const order_ticket_label_two_types_recommend_score_map_type& source, int32_t l1_key, int32_t l2_key);

  static const order_ticket_recommend_score_map_type* internal_find_index_l3(
      const order_ticket_label_three_types_recommend_score_map_type& source, int32_t l1_key, int32_t l2_key,
      int32_t l3_key);

  static const order_ticket_recommend_score_map_type* get_global_recommend_score_index(
      global_order_manager& mgr, global_type_index_data_type& global_index,
      const global_market_index_data_type& market_index_set, const atfw::trade_api::product_label_view_key& view_key,
      atfw::util::memory::strong_rc_ptr<index_view_recommend_score_cache_type>& parent_index_view_lifetime,
      bool allow_from_index_view);

  static int32_t internal_remove_index_l1(order_ticket_label_one_type_recommend_score_map_type& source, int32_t l1_key,
                                          const trade_order_ticket_recommend_score_index_key& index_key);

  template <class T>
  static int32_t internal_remove_index_l1_range(order_ticket_label_one_type_recommend_score_map_type& source,
                                                gsl::span<T> l1_keys,
                                                const trade_order_ticket_recommend_score_index_key& index_key) {
    int32_t ret = 0;
    for (auto& l1_key : l1_keys) {
      ret += internal_remove_index_l1(source, l1_key, index_key);
    }
    return ret;
  }

  static int32_t internal_remove_index_l2(order_ticket_label_two_types_recommend_score_map_type& source, int32_t l1_key,
                                          int32_t l2_key,
                                          const trade_order_ticket_recommend_score_index_key& index_key);

  template <class T>
  static int32_t internal_remove_index_l2_range(order_ticket_label_two_types_recommend_score_map_type& source,
                                                int32_t l1_key, gsl::span<T> l2_keys,
                                                const trade_order_ticket_recommend_score_index_key& index_key) {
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

  static int32_t internal_add_index_l1(order_ticket_label_one_type_recommend_score_map_type& source, int32_t l1_key,
                                       const trade_order_ticket_recommend_score_index_key& index_key,
                                       const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  template <class T>
  static int32_t internal_add_index_l1_range(order_ticket_label_one_type_recommend_score_map_type& source,
                                             gsl::span<T> l1_keys,
                                             const trade_order_ticket_recommend_score_index_key& index_key,
                                             const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
    int32_t ret = 0;
    for (auto& l1_key : l1_keys) {
      ret += internal_add_index_l1(source, l1_key, index_key, order_ticket_ptr);
    }
    return ret;
  }

  static int32_t internal_add_index_l2(order_ticket_label_two_types_recommend_score_map_type& source, int32_t l1_key,
                                       int32_t l2_key, const trade_order_ticket_recommend_score_index_key& index_key,
                                       const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  template <class T>
  static int32_t internal_add_index_l2_range(order_ticket_label_two_types_recommend_score_map_type& source,
                                             int32_t l1_key, gsl::span<T> l2_keys,
                                             const trade_order_ticket_recommend_score_index_key& index_key,
                                             const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
    int32_t ret = 0;
    auto& l1_index = source[l1_key];
    if (!l1_index) {
      l1_index.reset(new order_ticket_label_one_type_recommend_score_map_type());
    }
    if (!l1_index) {
      return ret;
    }

    for (auto& l2_key : l2_keys) {
      ret += internal_add_index_l1(*l1_index, l2_key, index_key, order_ticket_ptr);
    }
    return ret;
  }

  static int32_t internal_add_index_l1_career(global_market_index_data_type* market_index_ptr, int32_t rarity,
                                              const trade_order_ticket_recommend_score_index_key& index_key,
                                              const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  static int32_t internal_remove_index_l1_career(
      global_market_index_data_type* market_index_ptr, int32_t previous_rarity,
      const trade_order_ticket_recommend_score_index_key& index_key,
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  static std::pair<int32_t, int32_t> remove_order_ticket_global_recommend_index(
      rpc::context& ctx, global_order_manager& mgr,
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr, bool allow_recommend_index,
      global_market_index_data_type* market_index_ptr, global_type_index_data_type* type_index_set);

  static std::pair<int32_t, int32_t> add_order_ticket_global_recommend_index(
      rpc::context& ctx, global_order_manager& mgr,
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr, bool allow_recommend_index,
      global_market_index_data_type* market_index_ptr, global_type_index_data_type* type_index_set);

  static void update_order_ticket_global_recommend_index(
      rpc::context& ctx, global_order_manager& mgr,
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  static int32_t add_recommend_publish_new_index(
      global_market_index_data_type& target, const order_ticket::recommend_publish_new_info& key,
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  static int32_t remove_recommend_publish_new_index(
      global_market_index_data_type& target, const order_ticket::recommend_publish_new_info& key,
      const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);
};
