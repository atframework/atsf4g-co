// Copyright 2026 atframework
//

#pragma once

#include <config/compiler_features.h>
#include <memory/rc_ptr.h>

#include <design_pattern/singleton.h>

#include <rpc/rpc_common_types.h>

#include <config/compiler/protobuf_prefix.h>

#include <protocol/pbdesc/com.struct.trade.pb.h>

#include <config/compiler/protobuf_suffix.h>

#include <memory/object_atfw_memory_lru_map.h>
#include <memory/object_stl_unordered_map.h>

#include <dispatcher/task_type_traits.h>

#include <queue>
#include <unordered_map>
#include <map>

#include "trade/trade_algorithm.h"

namespace rpc {
class context;
}

class global_trade_cache_manager : public util::design_pattern::singleton<global_trade_cache_manager> {
  struct trade_market_product_basic_index_t {
    atframework::trade::DTradeMarketProductBasicIndexInfo basic_info;
    time_t basic_info_timestamp = 0;
  };

  struct trade_market_product_index_t {
    atframework::trade::DTradeMarketProductIndexInfo detail_info;
    time_t detail_info_timestamp = 0;
  };

  struct trade_market_product_price_permille_index_t {
    atframework::trade::DTradeMarketProductPermilleInfo permille_info;
    time_t permille_info_timestamp = 0;
  };

  struct trade_market_gear_standard_price_index_t {
    mutable task_type_trait::task_type gear_standard_price_task_;
    int32_t gear_standard_price = 0;
    time_t next_update_standard_price_time = 0;
  };

 public:
  static const int32_t TRADE_SYSTEM_MAX_PRICE = 1 * 1000 * 1000 * 1000;

  int32_t init();
  void tick();

 public:
  // 拉取SP 缓存机制
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type fetch_standard_price(
      rpc::context& ctx, int32_t order_type, const atframework::trade::DTradeMarketProductKey& product,
      int32_t& standard_price);
  // 批量信息 缓存机制
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type fetch_basic_index_info(
      rpc::context& ctx, int32_t order_type,
      const google::protobuf::RepeatedPtrField<atframework::trade::DTradeMarketProductKey>& products,
      google::protobuf::RepeatedPtrField<atframework::trade::DTradeMarketProductBasicIndexInfo>& info);
  // 拉取详细信息 缓存机制
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type fetch_index_info(
      rpc::context& ctx, int32_t order_type, const atframework::trade::DTradeMarketProductKey& products,
      atframework::trade::DTradeMarketProductIndexInfo& info);
  // 拉取价格千分比
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type fetch_permille_info(
      rpc::context& ctx, const atframework::trade::DTradeMarketProductKey& product,
      atframework::trade::DTradeMarketProductPermilleInfo& info);

  // 拉取投保使用的SP
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type fetch_gear_standard_price(rpc::context& ctx, int32_t trade_market_id,
                                                                          PROJECT_NAMESPACE_ID::EnItemRarity rarity,
                                                                          int32_t& standard_price);
  // 拉取简单物品SP
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type fetch_item_standard_price(rpc::context& ctx, int32_t item_id,
                                                                          int32_t& standard_price);
  // 同质化（现货）市场 ID，全局唯一
  EXPLICIT_NODISCARD_ATTR int32_t fetch_market_id();
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type fetch_item_standard_price(rpc::context& ctx, int32_t trade_market_id,
                                                                          int32_t item_id, int32_t& standard_price);

  uint64_t allocate_sequence() { return ++sequence_allocator_; }
  void insert_timer(uint64_t task_id, uint64_t sequence, std::chrono::system_clock::duration timeout);

 private:
  // RPC 包装
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type get_index(rpc::context& ctx, int32_t order_type,
                                                          const atframework::trade::DTradeMarketProductKey& product,
                                                          atframework::trade::DTradeMarketProductIndexInfo& info);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type batch_get_basic_index(
      rpc::context& ctx, int32_t order_type,
      gsl::span<const atframework::trade::DTradeMarketProductKey>& products);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type get_price_permille(
      rpc::context& ctx, const atframework::trade::DTradeMarketProductKey& product);

  bool is_expired(util::memory::strong_rc_ptr<trade_market_product_basic_index_t>& info);
  bool is_expired(util::memory::strong_rc_ptr<trade_market_product_index_t>& info);
  bool is_expired(util::memory::strong_rc_ptr<trade_market_product_price_permille_index_t>& info);

  bool is_product_valid(const atframework::trade::DTradeMarketProductKey& product);

 private:
  std::unordered_map<int32_t, atfw::memory::util::lru_map_st<atframework::trade::DTradeMarketProductKey,
                                                             trade_market_product_basic_index_t,
                                                             atframework::trade_api::product_key_hash_type,
                                                             atframework::trade_api::product_key_equal_type>>
      trade_basic_index_;
  std::unordered_map<int32_t, atfw::memory::util::lru_map_st<atframework::trade::DTradeMarketProductKey,
                                                             trade_market_product_index_t,
                                                             atframework::trade_api::product_key_hash_type,
                                                             atframework::trade_api::product_key_equal_type>>
      trade_index_;
  atfw::memory::util::lru_map_st<atframework::trade::DTradeMarketProductKey,
                                 trade_market_product_price_permille_index_t,
                                 atframework::trade_api::product_key_hash_type,
                                 atframework::trade_api::product_key_equal_type>
      trade_price_permille_;
  atfw::memory::stl::unordered_map<atframework::trade::DTradeMarketProductKey, task_type_trait::task_type,
                                   atframework::trade_api::product_key_hash_type,
                                   atframework::trade_api::product_key_equal_type>
      trade_get_index_task_;

  std::map<std::pair<int32_t, int32_t>, trade_market_gear_standard_price_index_t>
      trade_market_gear_standard_price_index_;

  uint64_t sequence_allocator_ = 0;
  struct trade_logic_server_timer {
    std::chrono::system_clock::time_point timeout;
    uint64_t task_id;
    uintptr_t message_type;
    uint64_t sequence;

    friend inline bool operator<(const trade_logic_server_timer& lhs, const trade_logic_server_timer& rhs) noexcept {
      if (lhs.timeout != rhs.timeout) {
        return lhs.timeout < rhs.timeout;
      }
      return lhs.task_id < rhs.task_id;
    }
  };
  std::priority_queue<trade_logic_server_timer> task_timer_;
};
