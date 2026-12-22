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
struct ATFW_UTIL_SYMBOL_LOCAL purchase_balance {
  const order_meta* order;
  int64_t count;
  int64_t price;

  explicit purchase_balance(const order_meta* purchase)
      : order(purchase),
        count(purchase->purchase_order().left_item_count()),
        price(purchase->purchase_order().left_price()) {}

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

struct ATFW_UTIL_SYMBOL_LOCAL sales_cursor {
  size_t index = 0;
  int64_t consumed = 0;
};

static bool quick_purchase_check_can_packed_matched_sales_orders(const orders& sales, sales_cursor& cursor,
                                                                 matched_order& match, size_t limit,
                                                                 bool use_unit_price) {
  purchase_balance balance{match.main};
  // 整包试算失败时不推进游标，按均价重试仍从同一张卖单的剩余数量开始。
  auto trial = cursor;
  match.pairs.clear();
  while (trial.index < sales.size() && balance.count > 0 && match.pairs.size() < limit) {
    const auto* sale = sales[trial.index];
    const auto remaining = sale->sales_order().left_item_count() - trial.consumed;
    if (remaining > 0) {
      const int64_t count = std::min(balance.count, remaining);
      if (sale->sales_order().unit_price() > balance.price / (use_unit_price ? balance.count : count)) {
        break;
      }
      match.pairs.push_back({sale, match.main, count});
      balance.consume(match.pairs.back());
      if (count < remaining) {
        trial.consumed += count;
        break;
      }
    }
    ++trial.index;
    trial.consumed = 0;
  }
  if (!use_unit_price && balance.count > 0) {
    return false;
  }
  cursor = trial;
  return !match.pairs.empty();
}

// 优先用总预算整包购买。无法买齐时，逐笔按剩余均价撮合，给未成交数量保留预算。
static matches quick_purchase_matchmaking(const orders& sales, const orders& purchases, size_t limit) {
  matches result;
  result.reserve(purchases.size());
  sales_cursor cursor;
  for (const auto* purchase : purchases) {
    if (cursor.index == sales.size()) {
      break;
    }
    matched_order match{purchase, {}};
    match.pairs.reserve(std::min(
        {sales.size() - cursor.index, limit, static_cast<size_t>(purchase->purchase_order().left_item_count())}));
    if (!quick_purchase_check_can_packed_matched_sales_orders(sales, cursor, match, limit, false)) {
      quick_purchase_check_can_packed_matched_sales_orders(sales, cursor, match, limit, true);
    }
    if (!match.pairs.empty()) {
      result.push_back(std::move(match));
    }
  }
  return result;
}

static matches preorder_matchmaking(const orders& sales, const orders& purchases, size_t limit) {
  matches result;
  result.reserve(sales.size());
  std::vector<purchase_balance> candidates;
  candidates.reserve(purchases.size());
  for (const auto* purchase : purchases) {
    if (!purchase->purchase_order().is_fixed()) {
      candidates.emplace_back(purchase);
    }
  }
  for (const auto* sale : sales) {
    if (candidates.empty()) {
      break;
    }
    const int64_t price = sale->sales_order().unit_price();
    int64_t count = sale->sales_order().left_item_count();
    matched_order match{sale, {}};
    match.pairs.reserve(std::min({candidates.size(), limit, static_cast<size_t>(count)}));
    while (count > 0 && !candidates.empty() && match.pairs.size() < limit) {
      const size_t offset = atfw::component::random_engine::random_between<size_t>(0, candidates.size());
      auto& balance = candidates[offset];
      const auto& buyer = balance.order->purchase_order();
      // 首次成交检查挂牌价，部分成交后按剩余预算重算均价。
      const bool first_fill = balance.count == buyer.left_item_count();
      if (balance.count > 0 && (!first_fill || buyer.current_unit_price() >= price) &&
          balance.price / balance.count >= price) {
        match.pairs.push_back({sale, balance.order, std::min(count, balance.count)});
        balance.consume(match.pairs.back());
        count -= match.pairs.back().count;
        if (balance.count > 0) {
          // 本张卖单已售罄，保留买单参与下一轮。
          break;
        }
      }
      // 卖价单调不降，买满或已无法出价的买单无需再次参与抽取。
      candidates[offset] = candidates.back();
      candidates.pop_back();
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
  if (sales.empty() || purchases.empty() || max_matched_orders == 0) {
    return {};
  }
  return quick ? quick_purchase_matchmaking(sales, purchases, max_matched_orders)
               : preorder_matchmaking(sales, purchases, max_matched_orders);
}
}  // namespace trade_matchmaking
