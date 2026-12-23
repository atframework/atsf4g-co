// Copyright 2026 atframework
// Create by owent on 2026-12-09

#pragma once

#include <config/server_frame_build_feature.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/pbdesc/svr.struct.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <memory/rc_ptr.h>

#include <list>
#include <unordered_map>

class product_distribution;
class product_price_pool;

class product_price_pool_access {
 public:
  static void bind(product_distribution& pd, const atfw::util::memory::strong_rc_ptr<product_price_pool>& ppp);
  static void unbind(product_distribution& pd);
  static void notify_price_pool_changed(product_distribution& pd);
};

class product_price_pool {
 public:
  using ptr_type = atfw::util::memory::strong_rc_ptr<product_price_pool>;

 public:
  explicit product_price_pool(atfw::trade::DTradeStandardPriceKey product_price_key);

  ~product_price_pool();

  inline bool has_data() const noexcept { return !data_.empty(); }

  // 订单服的版本 0 表示冷启动默认价。索引副本同步没有价格版本。
  bool merge(const atfw::trade::trade_product_standard_price_info& input, int64_t version = -1);

  bool is_cycle_ready(int64_t cycle_id) const noexcept;

  int64_t get_latest_cycle_id() const noexcept;

  /**
   * @brief Get the standard price for the requested cycle
   *
   * @param cycle_id 0表示最新cycle，否则为指定的cycle
   * @return const atfw::trade::trade_product_standard_price_info*
   */
  const atfw::trade::trade_product_standard_price_info* get_standard_price_info(int64_t cycle_id) const noexcept;

 private:
  void notify_data_changes();

 private:
  friend class product_price_pool_access;

  atfw::trade::DTradeStandardPriceKey price_pool_key_;

  // 价格池周期，保留3个周期即可
  struct price_snapshot {
    atfw::trade::trade_product_standard_price_info info;
    int64_t version;
  };
  std::list<price_snapshot> data_;

  // refered product_distribution
  std::unordered_map<const product_distribution*, atfw::util::memory::weak_rc_ptr<product_distribution> >
      refer_products_;
};
