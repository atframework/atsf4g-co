// Copyright 2026 atframework

#pragma once

#include <atframe/etcdcli/etcd_discovery.h>
#include <design_pattern/singleton.h>
#include <rpc/rpc_context.h>
#include <trade/trade_algorithm.h>

#include <cstdint>
#include <map>
#include <unordered_map>
#include <unordered_set>

class global_price_manager : public atfw::util::design_pattern::singleton<global_price_manager> {
 public:
  void ready();
  void reload();
  void tick();
  void stop();
  bool is_stopped() const;

  rpc::result_code_type update_standard_price(rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& product,
                                              int32_t ttl);

 private:
  using price_key = atfw::trade::DTradeStandardPriceKey;
  using hash = atfw::trade_api::standard_price_key_hash_type;
  using equal = atfw::trade_api::standard_price_key_equal_type;

  rpc::result_code_type settle(rpc::context& ctx, const price_key& key, int64_t& next_cycle);

  std::multimap<int64_t, price_key> pending_;
  std::unordered_set<price_key, hash, equal> running_;
  std::unordered_map<price_key, int64_t, hash, equal> notified_until_;
  atfw::atapp::etcd_discovery_set::ptr_t price_nodes_;
  atfw::atapp::etcd_discovery_set::ptr_t order_nodes_;
  int64_t price_discovery_version_ = 0;
  int64_t order_discovery_version_ = 0;
  int64_t next_check_ = 0;
  uint64_t generation_ = 0;
  size_t tasks_ = 0;
  bool ready_ = false;
};
