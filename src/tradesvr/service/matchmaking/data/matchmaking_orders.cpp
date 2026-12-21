// Copyright 2026 atframework

#include "data/matchmaking_orders.h"

#include <utility/protobuf_mini_dumper.h>
#include <utility/random_engine.h>

#include <algorithm>
#include <tuple>
#include <utility>
#include <vector>

#ifdef max
#  undef max
#endif
#ifdef min
#  undef min
#endif

namespace trade_matchmaking {
namespace {
struct purchase_balance {
  int64_t count;
  int64_t price;

  void consume(const order_pair& pair) {
    count -= pair.count;
    price -= pair.price();
  }
};

static auto price_time(const order_meta& order) {
  return std::make_tuple(
      order.has_sales_order() ? order.sales_order().unit_price() : order.purchase_order().current_unit_price(),
      protobuf_to_system_clock(order.valid_begin_timestamp()), order.trade_order_ticket_id());
}

static bool quick_purchase_check_can_packed_matched_sales_orders(const orders& sales, std::vector<int64_t>& remaining,
                                                                 matched_order& match, size_t limit,
                                                                 bool use_unit_price) {
  const auto& buyer = match.main->purchase_order();
  purchase_balance balance{buyer.left_item_count(), buyer.left_price()};
  std::vector<size_t> selected;
  selected.reserve(std::min(sales.size(), limit));
  match.pairs.clear();
  for (size_t index = 0;
       index < sales.size() && index < remaining.size() && balance.count > 0 && selected.size() < limit; ++index) {
    if (remaining[index] <= 0) {
      continue;
    }
    const int64_t count = std::min(balance.count, remaining[index]);
    const int64_t price = sales[index]->sales_order().unit_price();
    if (price > balance.price / (use_unit_price && count > 0 ? balance.count : count)) {
      break;
    }
    selected.push_back(index);
    match.pairs.push_back({sales[index], match.main, count});
    balance.consume(match.pairs.back());
  }
  if (!use_unit_price && balance.count > 0) {
    return false;
  }
  for (size_t index = 0; index < selected.size(); ++index) {
    remaining[selected[index]] -= match.pairs[index].count;
  }
  return !match.pairs.empty();
}

// 优先用总预算整包购买。无法买齐时，逐笔按剩余均价撮合，给未成交数量保留预算。
static matches quick_purchase_matchmaking(const orders& sales, const orders& purchases, size_t limit) {
  matches result;
  std::vector<int64_t> remaining;
  remaining.reserve(sales.size());
  for (const auto* sale : sales) {
    remaining.push_back(sale->sales_order().left_item_count());
  }
  for (const auto* purchase : purchases) {
    matched_order match{purchase, {}};
    if (!quick_purchase_check_can_packed_matched_sales_orders(sales, remaining, match, limit, false)) {
      quick_purchase_check_can_packed_matched_sales_orders(sales, remaining, match, limit, true);
    }
    if (!match.pairs.empty()) {
      result.push_back(std::move(match));
    }
  }
  return result;
}

static matches preorder_matchmaking(const orders& sales, const orders& purchases, size_t limit) {
  matches result;
  std::vector<purchase_balance> remaining;
  for (const auto* purchase : purchases) {
    remaining.push_back({purchase->purchase_order().left_item_count(), purchase->purchase_order().left_price()});
  }
  std::vector<size_t> candidates;
  for (const auto* sale : sales) {
    const int64_t price = sale->sales_order().unit_price();
    int64_t count = sale->sales_order().left_item_count();
    candidates.clear();
    candidates.reserve(purchases.size());
    for (size_t index = 0; index < purchases.size() && index < remaining.size(); ++index) {
      const auto& balance = remaining[index];
      const auto& buyer = purchases[index]->purchase_order();
      // 订单服每次部分成交后都按剩余预算和剩余件数重算均价。
      const bool first_fill = balance.count == buyer.left_item_count();
      if (!buyer.is_fixed() && balance.count > 0 && (!first_fill || buyer.current_unit_price() >= price) &&
          balance.price / balance.count >= price) {
        candidates.push_back(index);
      }
    }
    matched_order match{sale, {}};
    while (count > 0 && !candidates.empty() && match.pairs.size() < limit) {
      const size_t offset = atfw::component::random_engine::random_between<size_t>(0, candidates.size());
      const auto index = candidates[offset];
      candidates[offset] = candidates.back();
      candidates.pop_back();
      match.pairs.push_back({sale, purchases[index], std::min(count, remaining[index].count)});
      remaining[index].consume(match.pairs.back());
      count -= match.pairs.back().count;
    }
    if (!match.pairs.empty()) {
      result.push_back(std::move(match));
    }
  }
  return result;
}
}  // namespace

bool is_trading(const order_meta& order, time_point now, duration sales_timeout) {
  const auto expires = protobuf_to_system_clock(order.valid_end_timestamp());
  if (order.trade_order_ticket_id() <= 0 || order.slot_id() <= 0 ||
      order.ticket_state() != atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING ||
      protobuf_to_system_clock(order.valid_begin_timestamp()) > now || expires <= now) {
    return false;
  }
  if (order.has_sales_order()) {
    return expires - now > sales_timeout && order.sales_order().unit_price() > 0 &&
           order.sales_order().left_item_count() > 0;
  }
  return order.has_purchase_order() && order.purchase_order().left_item_count() > 0 &&
         order.purchase_order().current_unit_price() > 0 && order.purchase_order().left_price() > 0;
}

void sort_orders_by_price_time(orders& input) {
  std::sort(input.begin(), input.end(),
            [](const order_meta* left, const order_meta* right) { return price_time(*left) < price_time(*right); });
}

matches matchmaking_orders(const orders& sales, const orders& purchases, bool quick, size_t max_matched_orders) {
  return quick ? quick_purchase_matchmaking(sales, purchases, max_matched_orders)
               : preorder_matchmaking(sales, purchases, max_matched_orders);
}
}  // namespace trade_matchmaking
