// Copyright 2026 atframework

#include "logic/order_onsale_price_statistics.h"

#include <frame/test_macros.h>

#include <limits>

namespace {
auto lookup_in(const order_onsale_price_statistics::price_rules& rules) {
  return [&rules](int64_t price) { return order_onsale_price_statistics::price_bounds(rules, price); };
}
}  // namespace

CASE_TEST(trade_order, onsale_ticket_lifecycle) {
  const auto levels = order_onsale_price_statistics::make_price_rules({{100, 140, 20}});
  order_onsale_price_statistics stats;
  CASE_EXPECT_TRUE(stats.update_ticket(lookup_in(levels), 1, 100, 8));
  CASE_EXPECT_TRUE(stats.update_ticket(lookup_in(levels), 2, 119, 5));
  CASE_EXPECT_FALSE(stats.update_ticket(lookup_in(levels), 1, 105, 8));
  CASE_EXPECT_TRUE(stats.update_ticket(lookup_in(levels), 1, 105, 3));

  atfw::trade::trade_product_order_price_statistics_info snapshot;
  stats.write_ranges(*snapshot.mutable_price_ranges());
  CASE_EXPECT_EQ(1, snapshot.price_ranges_size());
  if (snapshot.price_ranges_size() != 1) return;
  const auto& first = snapshot.price_ranges(0);
  CASE_EXPECT_EQ(100, first.lowest_price());
  CASE_EXPECT_EQ(119, first.highest_price());
  CASE_EXPECT_EQ(2, first.order_ticket_count());
  CASE_EXPECT_EQ(8, first.item_count());

  CASE_EXPECT_TRUE(stats.update_ticket(lookup_in(levels), 1, 120, 2));
  stats.write_ranges(*snapshot.mutable_price_ranges());
  CASE_EXPECT_EQ(2, snapshot.price_ranges_size());
  if (snapshot.price_ranges_size() != 2) return;
  CASE_EXPECT_EQ(5, snapshot.price_ranges(0).item_count());
  CASE_EXPECT_EQ(1, snapshot.price_ranges(0).order_ticket_count());
  CASE_EXPECT_EQ(120, snapshot.price_ranges(1).lowest_price());
  CASE_EXPECT_EQ(139, snapshot.price_ranges(1).highest_price());
  CASE_EXPECT_EQ(2, snapshot.price_ranges(1).item_count());

  CASE_EXPECT_TRUE(stats.update_ticket(lookup_in(levels), 1, 120, 0));
  CASE_EXPECT_FALSE(stats.update_ticket(lookup_in(levels), 1, 0, 0));
  CASE_EXPECT_TRUE(stats.update_ticket(lookup_in(levels), 2, 0, 0));
  stats.write_ranges(*snapshot.mutable_price_ranges());
  CASE_EXPECT_EQ(0, snapshot.price_ranges_size());
  CASE_EXPECT_EQ(0U, stats.ticket_count());
}

CASE_TEST(trade_order, onsale_price_boundaries) {
  const auto levels = order_onsale_price_statistics::make_price_rules({{10, 12, 2}, {98, 100, 2}});
  order_onsale_price_statistics stats;
  const int64_t limit = std::numeric_limits<int64_t>::max();
  CASE_EXPECT_FALSE(stats.update_ticket(lookup_in(levels), 1, 0, 1));
  stats.update_ticket(lookup_in(levels), 1, 1, 1);
  stats.update_ticket(lookup_in(levels), 2, 9, 1);
  stats.update_ticket(lookup_in(levels), 3, 10, 1);
  stats.update_ticket(lookup_in(levels), 4, 99, 1);
  stats.update_ticket(lookup_in(levels), 5, limit, limit);
  stats.update_ticket(lookup_in(levels), 6, limit - 1, 3);

  atfw::trade::trade_product_order_price_statistics_info snapshot;
  stats.write_ranges(*snapshot.mutable_price_ranges());
  CASE_EXPECT_EQ(4, snapshot.price_ranges_size());
  if (snapshot.price_ranges_size() != 4) return;
  CASE_EXPECT_EQ(1, snapshot.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(9, snapshot.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(2, snapshot.price_ranges(0).item_count());
  CASE_EXPECT_EQ(10, snapshot.price_ranges(1).lowest_price());
  CASE_EXPECT_EQ(11, snapshot.price_ranges(1).highest_price());
  CASE_EXPECT_EQ(98, snapshot.price_ranges(2).lowest_price());
  CASE_EXPECT_EQ(99, snapshot.price_ranges(2).highest_price());
  CASE_EXPECT_EQ(limit, snapshot.price_ranges(3).highest_price());
  CASE_EXPECT_EQ(limit, snapshot.price_ranges(3).item_count());
  stats.update_ticket(lookup_in(levels), 5, 0, 0);
  stats.write_ranges(*snapshot.mutable_price_ranges());
  CASE_EXPECT_EQ(3, snapshot.price_ranges(3).item_count());
}

CASE_TEST(trade_order, onsale_repair_resumes_after_erasing_and_repricing_tickets) {
  const auto levels = order_onsale_price_statistics::make_price_rules({{100, 160, 20}});
  const auto lookup = lookup_in(levels);
  order_onsale_price_statistics stats;
  CASE_EXPECT_TRUE(stats.update_ticket(lookup, 11, 100, 4));
  CASE_EXPECT_TRUE(stats.update_ticket(lookup, 12, 119, 3));
  CASE_EXPECT_TRUE(stats.update_ticket(lookup, 13, 120, 2));

  const auto quote = [](int64_t id) -> std::pair<int64_t, int64_t> {
    if (id == 12) return {141, 6};
    if (id == 13) return {120, 2};
    return {0, 0};
  };
  auto cursor = std::numeric_limits<int64_t>::min();
  size_t budget = 1;
  bool changed = false;
  CASE_EXPECT_FALSE(stats.repair_tickets(cursor, budget, lookup, quote, changed));
  CASE_EXPECT_TRUE(changed);
  CASE_EXPECT_EQ(0U, budget);
  CASE_EXPECT_EQ(2U, stats.ticket_count());

  budget = 1;
  changed = false;
  CASE_EXPECT_FALSE(stats.repair_tickets(cursor, budget, lookup, quote, changed));
  CASE_EXPECT_TRUE(changed);
  CASE_EXPECT_EQ(0U, budget);

  budget = 1;
  changed = false;
  CASE_EXPECT_TRUE(stats.repair_tickets(cursor, budget, lookup, quote, changed));
  CASE_EXPECT_FALSE(changed);
  CASE_EXPECT_EQ(0U, budget);

  atfw::trade::trade_product_order_price_statistics_info snapshot;
  stats.write_ranges(*snapshot.mutable_price_ranges());
  CASE_EXPECT_EQ(2, snapshot.price_ranges_size());
  if (snapshot.price_ranges_size() == 2) {
    CASE_EXPECT_EQ(120, snapshot.price_ranges(0).lowest_price());
    CASE_EXPECT_EQ(1, snapshot.price_ranges(0).order_ticket_count());
    CASE_EXPECT_EQ(2, snapshot.price_ranges(0).item_count());
    CASE_EXPECT_EQ(140, snapshot.price_ranges(1).lowest_price());
    CASE_EXPECT_EQ(1, snapshot.price_ranges(1).order_ticket_count());
    CASE_EXPECT_EQ(6, snapshot.price_ranges(1).item_count());
  }
}

CASE_TEST(trade_order, onsale_saturated_quantity_changes) {
  const auto rules = order_onsale_price_statistics::make_price_rules({{100, 140, 20}});
  const auto lookup = lookup_in(rules);
  const auto limit = std::numeric_limits<int64_t>::max();
  order_onsale_price_statistics stats;
  stats.update_ticket(lookup, 1, 100, limit);
  stats.update_ticket(lookup, 2, 105, limit);
  stats.update_ticket(lookup, 3, 119, 5);
  stats.update_ticket(lookup, 1, 109, 1);
  CASE_EXPECT_EQ(1U, stats.ranges().size());
  if (stats.ranges().size() != 1) return;
  CASE_EXPECT_EQ(limit, stats.ranges().begin()->second.item_count);

  stats.update_ticket(lookup, 2, 125, 3);
  CASE_EXPECT_EQ(2U, stats.ranges().size());
  if (stats.ranges().size() != 2) return;
  CASE_EXPECT_EQ(6, stats.ranges().begin()->second.item_count);
  CASE_EXPECT_EQ(3, stats.ranges().rbegin()->second.item_count);
  stats.update_ticket(lookup, 1, 109, 0);
  CASE_EXPECT_EQ(5, stats.ranges().begin()->second.item_count);
  stats.update_ticket(lookup, 3, 119, 0);
  CASE_EXPECT_EQ(1U, stats.ranges().size());
  if (stats.ranges().size() != 1) return;
  CASE_EXPECT_EQ(120, stats.ranges().begin()->first);
  stats.update_ticket(lookup, 2, 125, 0);
  CASE_EXPECT_TRUE(stats.ranges().empty());
}

CASE_TEST(trade_order, onsale_dense_prices) {
  const auto levels = order_onsale_price_statistics::make_price_rules({{1000, 9999, 200}});
  order_onsale_price_statistics stats;
  for (int64_t price = 1000; price < 10000; ++price) {
    stats.update_ticket(lookup_in(levels), price, price, 2);
  }

  atfw::trade::trade_product_order_price_statistics_info snapshot;
  stats.write_ranges(*snapshot.mutable_price_ranges());
  CASE_EXPECT_EQ(45, snapshot.price_ranges_size());
  for (int i = 0; i < snapshot.price_ranges_size(); ++i) {
    const auto& range = snapshot.price_ranges(i);
    CASE_EXPECT_EQ(1000 + 200 * i, range.lowest_price());
    CASE_EXPECT_EQ(1199 + 200 * i, range.highest_price());
    CASE_EXPECT_EQ(200, range.order_ticket_count());
    CASE_EXPECT_EQ(400, range.item_count());
  }
}

CASE_TEST(trade_order, onsale_merge_old_and_new_snapshots) {
  const auto levels = order_onsale_price_statistics::make_price_rules({{100, 140, 20}});
  atfw::trade::trade_product_order_price_statistics_info legacy;
  auto* exact = legacy.add_order_price_statistics();
  exact->set_onsale_price(100);
  exact->set_order_ticket_count(2);
  exact->set_item_count(7);
  exact = legacy.add_order_price_statistics();
  exact->set_onsale_price(115);
  exact->set_order_ticket_count(1);
  exact->set_item_count(4);

  order_onsale_price_statistics other_slot;
  other_slot.update_ticket(lookup_in(levels), 7, 118, 3);
  other_slot.update_ticket(lookup_in(levels), 8, 120, 6);
  atfw::trade::trade_product_order_price_statistics_info incoming;
  other_slot.write_ranges(*incoming.mutable_price_ranges());
  // During migration a snapshot may carry both representations. Count just the ranges.
  incoming.add_order_price_statistics()->CopyFrom(legacy.order_price_statistics(0));

  atfw::trade::trade_product_order_price_statistics_info restored;
  order_onsale_price_statistics::merge_snapshot(lookup_in(levels), legacy, restored);
  order_onsale_price_statistics::merge_snapshot(lookup_in(levels), incoming, restored);
  CASE_EXPECT_EQ(0, restored.order_price_statistics_size());
  CASE_EXPECT_EQ(2, restored.price_ranges_size());
  if (restored.price_ranges_size() != 2) return;
  CASE_EXPECT_EQ(100, restored.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(4, restored.price_ranges(0).order_ticket_count());
  CASE_EXPECT_EQ(14, restored.price_ranges(0).item_count());
  CASE_EXPECT_EQ(1, restored.price_ranges(1).order_ticket_count());
  CASE_EXPECT_EQ(6, restored.price_ranges(1).item_count());
}

CASE_TEST(trade_order, onsale_saturated_snapshot_counts) {
  const auto rules = order_onsale_price_statistics::make_price_rules({{100, 140, 20}});
  const auto limit = std::numeric_limits<int64_t>::max();
  atfw::trade::trade_product_order_price_statistics_info source;
  auto add_range = [&](int64_t low, int64_t high, int64_t tickets, int64_t items) {
    auto* range = source.add_price_ranges();
    range->set_lowest_price(low);
    range->set_highest_price(high);
    range->set_order_ticket_count(tickets);
    range->set_item_count(items);
  };
  add_range(100, 119, limit - 1, limit);
  add_range(100, 119, 1, 2);
  add_range(115, 125, 1, 2);
  add_range(140, 150, 1, 0);
  atfw::trade::trade_product_order_price_statistics_info snapshot;
  order_onsale_price_statistics::merge_snapshot(lookup_in(rules), source, snapshot);
  CASE_EXPECT_EQ(1, snapshot.price_ranges_size());
  if (snapshot.price_ranges_size() != 1) return;
  CASE_EXPECT_EQ(125, snapshot.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(limit, snapshot.price_ranges(0).order_ticket_count());
  CASE_EXPECT_EQ(limit, snapshot.price_ranges(0).item_count());
}

CASE_TEST(trade_order, onsale_configured_price_levels) {
  using statistics = order_onsale_price_statistics;
  // Two adjacent rows from TradeMarket.xlsx, including a non-aligned endpoint.
  const auto levels = statistics::make_price_rules({{100, 500, 25}, {3, 100, 5}});
  CASE_EXPECT_EQ(2, statistics::price_bounds(levels, 1).high);
  CASE_EXPECT_EQ(7, statistics::price_bounds(levels, 3).high);
  CASE_EXPECT_EQ(99, statistics::price_bounds(levels, 98).high);
  CASE_EXPECT_EQ(124, statistics::price_bounds(levels, 100).high);
  CASE_EXPECT_EQ(500, statistics::price_bounds(levels, 500).high);
  CASE_EXPECT_EQ(std::numeric_limits<int64_t>::max(), statistics::price_bounds(levels, 501).high);
  const auto overlapping = statistics::make_price_rules({{110, 165, 15}, {100, 180, 20}});
  CASE_EXPECT_TRUE((overlapping == statistics::price_rules{100, 110, 120, 125, 140, 155, 160, 180, 181}));
  const auto overlap_bounds = statistics::price_bounds(overlapping, 140);
  CASE_EXPECT_EQ(140, overlap_bounds.low);
  CASE_EXPECT_EQ(154, overlap_bounds.high);
  const auto fallback = statistics::make_price_rules({{10, 1, 1}, {1, 100, 0}, {1, 100, -3}});
  CASE_EXPECT_TRUE(fallback.empty());
  CASE_EXPECT_EQ(std::numeric_limits<int64_t>::max(), statistics::price_bounds(fallback, 1).high);
  const auto dense = statistics::make_price_rules({{1, std::numeric_limits<int32_t>::max(), 1}});
  // The dense row is sampled to a fixed number of boundaries.
  CASE_EXPECT_EQ(255U, dense.size());
  int64_t lower = 1;
  int bands = 0;
  while (bands <= 256) {
    const auto bounds = statistics::price_bounds(dense, lower);
    CASE_EXPECT_EQ(lower, bounds.low);
    ++bands;
    if (bounds.high == std::numeric_limits<int64_t>::max()) break;
    lower = bounds.high + 1;
  }
  CASE_EXPECT_TRUE(bands <= 256);
  CASE_EXPECT_EQ(int64_t{1} + std::numeric_limits<int32_t>::max(), lower);
}

CASE_TEST(trade_order, onsale_lookup_only_on_miss) {
  using statistics = order_onsale_price_statistics;
  auto rules = statistics::make_price_rules({{100, 140, 20}});
  int lookups = 0;
  auto lookup = [&](int64_t price) {
    ++lookups;
    return statistics::price_bounds(rules, price);
  };
  statistics stats;
  stats.update_ticket(lookup, 1, 104, 3);
  stats.update_ticket(lookup, 2, 105, 2);
  CASE_EXPECT_EQ(1, lookups);

  // Reload supplies new rules to future misses. The original [100,119] remains occupied.
  rules = statistics::make_price_rules({{113, 153, 10}});
  CASE_EXPECT_FALSE(stats.update_ticket(lookup, 2, 115, 2));
  atfw::trade::trade_product_order_price_statistics_info history;
  stats.write_ranges(*history.mutable_price_ranges());
  CASE_EXPECT_EQ(1, history.price_ranges_size());
  if (history.price_ranges_size() != 1) return;
  CASE_EXPECT_EQ(100, history.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(119, history.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(5, history.price_ranges(0).item_count());
  CASE_EXPECT_EQ(1, lookups);

  stats.update_ticket(lookup, 2, 121, 2);
  atfw::trade::trade_product_order_price_statistics_info current;
  stats.write_ranges(*current.mutable_price_ranges());
  CASE_EXPECT_EQ(2, current.price_ranges_size());
  if (current.price_ranges_size() != 2) return;
  CASE_EXPECT_EQ(3, current.price_ranges(0).item_count());
  CASE_EXPECT_EQ(120, current.price_ranges(1).lowest_price());
  CASE_EXPECT_EQ(122, current.price_ranges(1).highest_price());
  CASE_EXPECT_EQ(2, current.price_ranges(1).item_count());
  stats.update_ticket(lookup, 2, 0, 0);
  stats.write_ranges(*current.mutable_price_ranges());
  CASE_EXPECT_EQ(1, current.price_ranges_size());
  statistics::merge_snapshot(lookup, history, current);
  CASE_EXPECT_EQ(1, current.price_ranges_size());
  if (current.price_ranges_size() != 1) return;
  CASE_EXPECT_EQ(100, current.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(119, current.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(3, current.price_ranges(0).order_ticket_count());
  CASE_EXPECT_EQ(8, current.price_ranges(0).item_count());
  stats.update_ticket(lookup, 1, 0, 0);
  CASE_EXPECT_TRUE(stats.ranges().empty());
  CASE_EXPECT_EQ(2, lookups);

  stats.update_ticket(lookup, 3, 115, 1);
  stats.write_ranges(*current.mutable_price_ranges());
  CASE_EXPECT_EQ(1, current.price_ranges_size());
  if (current.price_ranges_size() != 1) return;
  CASE_EXPECT_EQ(113, current.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(122, current.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(3, lookups);
}

CASE_TEST(trade_order, onsale_sparse_ranges) {
  using statistics = order_onsale_price_statistics;
  const auto rules = statistics::make_price_rules({{100, 12000, 50}});
  statistics stats;
  CASE_EXPECT_TRUE(stats.ranges().empty());
  stats.update_ticket(lookup_in(rules), 1, 175, 2);
  stats.update_ticket(lookup_in(rules), 2, 199, 1);
  CASE_EXPECT_EQ(1U, stats.ranges().size());
  stats.update_ticket(lookup_in(rules), 1, 11851, 2);
  CASE_EXPECT_EQ(2U, stats.ranges().size());
  stats.update_ticket(lookup_in(rules), 2, 0, 0);
  CASE_EXPECT_EQ(1U, stats.ranges().size());
  atfw::trade::trade_product_order_price_statistics_info snapshot;
  stats.write_ranges(*snapshot.mutable_price_ranges());
  CASE_EXPECT_EQ(1, snapshot.price_ranges_size());
  if (snapshot.price_ranges_size() != 1) return;
  CASE_EXPECT_EQ(11850, snapshot.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(11899, snapshot.price_ranges(0).highest_price());
  stats.update_ticket(lookup_in(rules), 1, 0, 0);
  CASE_EXPECT_TRUE(stats.ranges().empty());
}

CASE_TEST(trade_order, onsale_overlapping_snapshot_ranges) {
  using statistics = order_onsale_price_statistics;
  const auto rules = statistics::make_price_rules({{100, 200, 10}});
  atfw::trade::trade_product_order_price_statistics_info retained;
  auto* left = retained.add_price_ranges();
  left->set_lowest_price(101);
  left->set_highest_price(113);
  left->set_order_ticket_count(2);
  left->set_item_count(3);

  atfw::trade::trade_product_order_price_statistics_info incoming;
  auto* right = incoming.add_price_ranges();
  right->set_lowest_price(113);
  right->set_highest_price(135);
  right->set_order_ticket_count(1);
  right->set_item_count(5);
  auto* separate = incoming.add_price_ranges();
  separate->set_lowest_price(140);
  separate->set_highest_price(149);
  separate->set_order_ticket_count(1);
  separate->set_item_count(1);

  statistics::merge_snapshot(lookup_in(rules), incoming, retained);
  CASE_EXPECT_EQ(2, retained.price_ranges_size());
  if (retained.price_ranges_size() != 2) return;
  CASE_EXPECT_EQ(101, retained.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(135, retained.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(3, retained.price_ranges(0).order_ticket_count());
  CASE_EXPECT_EQ(8, retained.price_ranges(0).item_count());
  CASE_EXPECT_EQ(140, retained.price_ranges(1).lowest_price());
}

CASE_TEST(trade_order, onsale_limit_across_config_changes) {
  using statistics = order_onsale_price_statistics;
  statistics stats;
  auto lookup = [](int64_t price) { return statistics::resolved_range{price, price}; };
  for (int64_t price = 2; price <= 257; ++price) stats.update_ticket(lookup, price, price, 1);
  stats.update_ticket(lookup, 258, 258, 1);
  stats.update_ticket(lookup, 1, 1, 1);
  CASE_EXPECT_EQ(256U, stats.ranges().size());
  CASE_EXPECT_EQ(258U, stats.ticket_count());
  for (int64_t price = 1; price <= 258; ++price) stats.update_ticket(lookup, price, 0, 0);
  CASE_EXPECT_TRUE(stats.ranges().empty());
}
