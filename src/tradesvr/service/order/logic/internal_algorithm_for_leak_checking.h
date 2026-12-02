// Copyright 2026 atframework
// Created by owent on 2026-11-30

#pragma once

#include <absl/container/node_hash_map.h>

#include "logic/global_order_manager.h"

#define ENABLE_LOCAL_DEBUG_LOG false

#if defined(ENABLE_LOCAL_DEBUG_LOG) && ENABLE_LOCAL_DEBUG_LOG
#  define LOCAL_DEBUG_LOG(...) FWLOGDEBUG(__VA_ARGS__)
#else
#  define LOCAL_DEBUG_LOG(...) \
    do {                       \
    } while (false)
#endif

class internal_algorithm_for_leak_checking {
 public:
  friend class global_order_manager;
  using global_area_index_data_type = global_order_manager::global_area_index_data_type;
  using order_ticket_id_map_type = global_order_manager::order_ticket_id_map_type;
  using order_ticket_price_map_type = global_order_manager::order_ticket_price_map_type;
  using order_ticket_recommend_score_map_type = global_order_manager::order_ticket_recommend_score_map_type;
  using price_key = atfw::trade_api::trade_order_ticket_price_index_key;
  using sp_key = atfw::trade_api::trade_order_ticket_recommend_score_index_key;
  using slot_data_group_type = global_order_manager::slot_data_group_type;
  using slot_data_set_type = global_order_manager::slot_data_set_type;
  using global_market_price_index_data_type = global_order_manager::global_market_price_index_data_type;
  using global_market_index_data_type = global_order_manager::global_market_index_data_type;
  using order_ticket_label_one_type_price_map_type = global_order_manager::order_ticket_label_one_type_price_map_type;
  using order_ticket_label_two_types_price_map_type = global_order_manager::order_ticket_label_two_types_price_map_type;
  using order_ticket_label_three_types_price_map_type =
      global_order_manager::order_ticket_label_three_types_price_map_type;
  using order_ticket_label_one_type_recommend_score_map_type =
      global_order_manager::order_ticket_label_one_type_recommend_score_map_type;
  using order_ticket_label_two_types_recommend_score_map_type =
      global_order_manager::order_ticket_label_two_types_recommend_score_map_type;
  using order_ticket_label_three_types_recommend_score_map_type =
      global_order_manager::order_ticket_label_three_types_recommend_score_map_type;

  struct dimision_info {
    int32_t area_code = 0;
    int32_t order_type = 0;
    int32_t market_id = 0;
    int32_t product_id = 0;
    int32_t major_val = 0;
    int32_t minor_val = 0;
    int32_t rarity = 0;
    int32_t wearing_type = 0;
    time_t publish_time = 0;
    int32_t gear_sub_type = 0;
    int32_t affix_gear = 0;
    int32_t career = 0;
    atfw::trade::EnTradePriceMode price_mode;
    uint32_t max_check_count = 0;
    std::string index_name = "";
    dimision_info() {}
    std::string get_oss_info() {
      // TODO(supercwang) 补全泄漏的oss信息
      return "";
    }
  };

  internal_algorithm_for_leak_checking();

  ~internal_algorithm_for_leak_checking();

  // 开始新一轮泄漏检查
  void start_new_leak_checking();

  // 检查对应index是否泄漏
  void tick(rpc::context& ctx);

 private:
  // 商城维度索引泄漏检查
  // 新增结构也在这个里面添加代码
  static bool market_price_index_leak_checking_by_base_internal(rpc::context& ctx,
                                                                global_market_price_index_data_type& market_price_index,
                                                                order_ticket_id_map_type& base_id_index,
                                                                dimision_info& info);

  // 商城维度推荐泄漏检查
  // 新增推荐也在这个里面添加代码
  static bool market_sp_index_leak_checking_by_base_internal(rpc::context& ctx,
                                                             global_market_index_data_type& market_index_data,
                                                             order_ticket_id_map_type& base_id_index,
                                                             dimision_info& info);

  // 缓存分为三种，分为id_index和price_index和sp_index
  // 用缓存的地址作为key，存储对应分帧的检查位置，每一轮检查完成，都会清空leak_cheking的对应信息
  static size_t& get_id_index_last_key(order_ticket_id_map_type& id_index);
  // 最上层id_index，需要和slot内数据进行比对
  static bool id_index_leak_checking_by_slot(rpc::context& ctx, order_ticket_id_map_type& id_index);

  static void id_index_leak_checking_by_slot_internal(
      rpc::context& ctx, order_ticket_id_map_type::iterator& id_index_iter,
      std::vector<std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>>& leak_global_index_orders);

  static bool market_price_index_leak_checking_by_base(
      rpc::context& ctx,
      atfw::memory::stl::unordered_map<int32_t, global_market_price_index_data_type>& market_price_index,
      order_ticket_id_map_type& base_id_index, dimision_info& info);

 private:
  bool new_check_leaking_;
};
