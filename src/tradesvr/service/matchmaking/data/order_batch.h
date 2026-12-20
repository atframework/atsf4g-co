// Copyright 2026 atframework

#pragma once

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/trade_order_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <unordered_map>
#include <utility>

#include "data/order_transaction_client_handle.h"

namespace trade_matchmaking {
using price_bound = std::pair<int64_t, int64_t>;
enum class lock_type : uint32_t { quick_sales = 1, preorder_sales = 2, preorder_purchase = 3 };

struct order_page {
  orders tickets;
  bool has_more = false;
  price_bound next;
};

rpc::result_code_type fetch_orders_meta(rpc::context& ctx, const product_key& key, lock_type type, int64_t count,
                                        price_bound lower, price_bound upper, duration sales_timeout, order_page& page);

// 记录本轮实际取得的锁，即使部分节点请求失败也能走统一的释放路径。
class order_batch {
 public:
  order_batch(product_key key, lock_type type) : key_(std::move(key)), type_(type) {}
  order_batch(const order_batch&) = delete;
  order_batch& operator=(const order_batch&) = delete;
  rpc::result_code_type try_lock(rpc::context& ctx, const orders& candidates, duration timeout, duration sales_timeout);
  rpc::result_code_type unlock(rpc::context& ctx);
  const orders& locked() const { return locked_; }
  time_point deadline() const { return deadline_; }

 private:
  product_key key_;
  lock_type type_;
  time_point deadline_;
  orders locked_;
  std::unordered_map<uint64_t, atfw::trade::SSTradeOrderFetchUnlockOrderReq*> unlock_requests_;
};

rpc::result_code_type fetch_all_orders_detail_map(rpc::context& ctx, const matches& matched, order_details& details,
                                                  int32_t item_type, duration sales_timeout);
}  // namespace trade_matchmaking
