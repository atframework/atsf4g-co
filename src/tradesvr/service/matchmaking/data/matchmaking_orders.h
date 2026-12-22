// Copyright 2026 atframework

#pragma once

#include <trade/trade_algorithm.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <vector>

namespace trade_matchmaking {
using time_point = std::chrono::system_clock::time_point;
using duration = std::chrono::system_clock::duration;
using order_meta = atfw::trade::DTradeOrderTicketMeta;
using product_key = atfw::trade::DTradeMarketProductKey;
// 指针只在本轮撮合中使用，来自请求副本或当前任务的订单服回包。
using orders = std::vector<const order_meta*>;

struct order_pair {
  const order_meta* sales;
  const order_meta* purchase;
  int64_t count;
  // 成交金额必须为正，无法用 int64 表示的金额禁止进入结算。
  int64_t price() const {
    const int64_t unit_price = sales->sales_order().unit_price();
    if (count <= 0 || unit_price <= 0 || unit_price > std::numeric_limits<int64_t>::max() / count) {
      return 0;
    }
    return unit_price * count;
  }
};

struct matched_order {
  const order_meta* main = nullptr;
  std::vector<order_pair> pairs;
};
using matches = std::vector<matched_order>;

bool is_trading(const order_meta& order, time_point now, duration sales_timeout = duration::zero());
void sort_orders_by_price_time(orders& input);
// sales 必须按卖价升序排列，同价按时间和订单 ID 排序。
matches matchmaking_orders(const orders& sales, const orders& purchases, bool quick, size_t max_matched_orders);
}  // namespace trade_matchmaking
