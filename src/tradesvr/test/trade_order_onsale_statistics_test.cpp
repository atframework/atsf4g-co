// Copyright 2026 atframework

#include <frame/test_macros.h>

#include <limits>
#include <utility>

#include "logic/order_onsale_price_statistics.h"

namespace {
auto lookup_in(const order_onsale_price_statistics::price_rules& rules) {
  return [&rules](int64_t price) { return excel::find_valid_price_range(rules, price); };
}

CASE_TEST(trade_order, onsale_ticket_lifecycle) {
  const auto levels = excel::make_valid_price_rules({{100, 140, 20}});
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
  const auto levels = excel::make_valid_price_rules({{10, 12, 2}, {98, 100, 2}});
  order_onsale_price_statistics stats;
  const int64_t limit = std::numeric_limits<int64_t>::max();
  CASE_EXPECT_FALSE(stats.update_ticket(lookup_in(levels), 1, 0, 1));
  stats.update_ticket(lookup_in(levels), 1, 1, 1);
  stats.update_ticket(lookup_in(levels), 2, 9, 1);
  stats.update_ticket(lookup_in(levels), 3, 10, 1);
  stats.update_ticket(lookup_in(levels), 4, 99, 1);
  stats.update_ticket(lookup_in(levels), 5, limit, limit);
  stats.update_ticket(lookup_in(levels), 6, limit - 1, 3);
  stats.update_ticket(lookup_in(levels), 7, 50, 4);
  CASE_EXPECT_EQ(7U, stats.ticket_count());

  atfw::trade::trade_product_order_price_statistics_info snapshot;
  stats.write_ranges(*snapshot.mutable_price_ranges());
  CASE_EXPECT_EQ(2, snapshot.price_ranges_size());
  if (snapshot.price_ranges_size() != 2) {
    return;
  }
  CASE_EXPECT_EQ(10, snapshot.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(11, snapshot.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(1, snapshot.price_ranges(0).item_count());
  CASE_EXPECT_EQ(98, snapshot.price_ranges(1).lowest_price());
  CASE_EXPECT_EQ(99, snapshot.price_ranges(1).highest_price());
  CASE_EXPECT_EQ(1, snapshot.price_ranges(1).item_count());
  CASE_EXPECT_TRUE(stats.update_ticket(lookup_in(levels), 5, 0, 0));
  CASE_EXPECT_FALSE(stats.has_ticket(5));
  stats.reload_price_rules({});
  CASE_EXPECT_TRUE(stats.ranges().empty());
  CASE_EXPECT_EQ(6U, stats.ticket_count());
  stats.reload_price_rules(levels);
  CASE_EXPECT_EQ(2U, stats.ranges().size());
}

CASE_TEST(trade_order, onsale_repair_resumes_after_erasing_and_repricing_tickets) {
  const auto levels = excel::make_valid_price_rules({{100, 160, 20}});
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
  const auto rules = excel::make_valid_price_rules({{100, 140, 20}});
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
  const auto levels = excel::make_valid_price_rules({{1000, 9999, 200}});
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

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, onsale_merge_slot_snapshots) {
  const auto levels = excel::make_valid_price_rules({{100, 140, 20}});
  order_onsale_price_statistics first_slot;
  first_slot.update_ticket(lookup_in(levels), 1, 100, 3);
  first_slot.update_ticket(lookup_in(levels), 2, 100, 4);
  first_slot.update_ticket(lookup_in(levels), 3, 115, 4);
  atfw::trade::trade_product_order_price_statistics_info restored;
  first_slot.write_ranges(*restored.mutable_price_ranges());

  order_onsale_price_statistics other_slot;
  other_slot.update_ticket(lookup_in(levels), 7, 118, 3);
  other_slot.update_ticket(lookup_in(levels), 8, 120, 6);
  atfw::trade::trade_product_order_price_statistics_info incoming;
  other_slot.write_ranges(*incoming.mutable_price_ranges());
  order_onsale_price_statistics::merge_snapshot(levels, incoming, restored);
  CASE_EXPECT_EQ(2, restored.price_ranges_size());
  if (restored.price_ranges_size() != 2) return;
  CASE_EXPECT_EQ(100, restored.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(119, restored.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(4, restored.price_ranges(0).order_ticket_count());
  CASE_EXPECT_EQ(14, restored.price_ranges(0).item_count());
  CASE_EXPECT_EQ(1, restored.price_ranges(1).order_ticket_count());
  CASE_EXPECT_EQ(6, restored.price_ranges(1).item_count());
}

auto* add_range(atfw::trade::trade_product_order_price_statistics_info& snapshot, int64_t low, int64_t high,
                int64_t tickets, int64_t items) {
  auto* range = snapshot.add_price_ranges();
  range->set_lowest_price(low);
  range->set_highest_price(high);
  range->set_order_ticket_count(tickets);
  range->set_item_count(items);
  return range;
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, onsale_merge_snapshot_reuses_ranges) {
  const auto rules = excel::make_valid_price_rules({{100, 199, 20}});
  atfw::trade::trade_product_order_price_statistics_info destination;
  atfw::trade::trade_product_order_price_statistics_info source;
  auto* retained = add_range(destination, 120, 139, 1, 3);
  auto* last = add_range(destination, 160, 179, 1, 6);
  add_range(source, 100, 119, 1, 2);
  add_range(source, 120, 139, 1, 5);
  add_range(source, 140, 159, 1, 4);
  add_range(source, 180, 199, 1, 7);
  order_onsale_price_statistics::merge_snapshot(rules, source, destination);
  CASE_EXPECT_EQ(5, destination.price_ranges_size());
  if (destination.price_ranges_size() != 5) {
    return;
  }
  for (int i = 0; i < destination.price_ranges_size(); ++i) {
    CASE_EXPECT_EQ(100 + (20 * i), destination.price_ranges(i).lowest_price());
  }
  CASE_EXPECT_TRUE(retained == &destination.price_ranges(1));
  CASE_EXPECT_TRUE(last == &destination.price_ranges(3));
  CASE_EXPECT_EQ(2, retained->order_ticket_count());
  CASE_EXPECT_EQ(8, retained->item_count());
  CASE_EXPECT_EQ(6, last->item_count());

  const auto capacity = destination.price_ranges().Capacity();
  order_onsale_price_statistics::merge_snapshot(rules, source, destination);
  CASE_EXPECT_EQ(5, destination.price_ranges_size());
  CASE_EXPECT_EQ(capacity, destination.price_ranges().Capacity());
  CASE_EXPECT_TRUE(retained == &destination.price_ranges(1));
  CASE_EXPECT_TRUE(last == &destination.price_ranges(3));
  CASE_EXPECT_EQ(3, retained->order_ticket_count());
  CASE_EXPECT_EQ(13, retained->item_count());
  CASE_EXPECT_EQ(5, source.price_ranges(1).item_count());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, onsale_merge_unordered_snapshots) {
  const auto rules = excel::make_valid_price_rules({{100, 159, 20}});
  atfw::trade::trade_product_order_price_statistics_info destination;
  atfw::trade::trade_product_order_price_statistics_info source;
  add_range(destination, 140, 159, 1, 6)->set_hide_more(true);
  add_range(destination, 100, 119, 1, 1);
  add_range(destination, 120, 139, 1, 0);
  add_range(destination, 100, 119, 1, 2);
  add_range(destination, 120, 129, 1, 8);
  add_range(source, 120, 139, 1, 3)->set_hide_more(true);
  add_range(source, 100, 109, 1, 9);
  add_range(source, 140, 159, 1, 4);
  add_range(source, 120, 139, 1, 5);
  const auto before = source.SerializeAsString();
  order_onsale_price_statistics::merge_snapshot(rules, source, destination);
  CASE_EXPECT_EQ(before, source.SerializeAsString());
  CASE_EXPECT_EQ(3, destination.price_ranges_size());
  if (destination.price_ranges_size() != 3) {
    return;
  }
  CASE_EXPECT_EQ(100, destination.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(3, destination.price_ranges(0).item_count());
  CASE_EXPECT_EQ(120, destination.price_ranges(1).lowest_price());
  CASE_EXPECT_EQ(8, destination.price_ranges(1).item_count());
  CASE_EXPECT_EQ(140, destination.price_ranges(2).lowest_price());
  CASE_EXPECT_EQ(10, destination.price_ranges(2).item_count());
  for (const auto& range : destination.price_ranges()) {
    CASE_EXPECT_EQ(2, range.order_ticket_count());
    CASE_EXPECT_FALSE(range.hide_more());
  }
}

CASE_TEST(trade_order, onsale_saturated_snapshot_counts) {
  const auto limit = std::numeric_limits<int64_t>::max();
  atfw::trade::trade_product_order_price_statistics_info source;
  add_range(source, 100, 119, limit - 1, limit);
  add_range(source, 100, 119, 1, 2);
  add_range(source, 115, 125, 1, 2);
  add_range(source, 140, 159, 1, 0);
  atfw::trade::trade_product_order_price_statistics_info snapshot;
  const auto rules = excel::make_valid_price_rules({{100, 159, 20}});
  order_onsale_price_statistics::merge_snapshot(rules, source, snapshot);
  CASE_EXPECT_EQ(1, snapshot.price_ranges_size());
  if (snapshot.price_ranges_size() != 1) return;
  CASE_EXPECT_EQ(119, snapshot.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(limit, snapshot.price_ranges(0).order_ticket_count());
  CASE_EXPECT_EQ(limit, snapshot.price_ranges(0).item_count());
}

CASE_TEST(trade_order, onsale_configured_price_levels) {
  using excel::find_valid_price_range;
  using excel::make_valid_price_rules;
  // Two adjacent rows from TradeMarket.xlsx, including a non-aligned endpoint.
  const auto levels = make_valid_price_rules({{100, 500, 25}, {3, 100, 5}, {100, 500, 25}});
  CASE_EXPECT_EQ(2U, levels.size());
  CASE_EXPECT_EQ(0, find_valid_price_range(levels, 1).high);
  CASE_EXPECT_EQ(7, find_valid_price_range(levels, 3).high);
  CASE_EXPECT_EQ(98, find_valid_price_range(levels, 99).low);
  CASE_EXPECT_EQ(99, find_valid_price_range(levels, 98).high);
  CASE_EXPECT_EQ(124, find_valid_price_range(levels, 100).high);
  CASE_EXPECT_EQ(500, find_valid_price_range(levels, 500).high);
  CASE_EXPECT_EQ(0, find_valid_price_range(levels, 501).high);

  const auto overlapping = make_valid_price_rules({{110, 165, 15}, {100, 180, 20}});
  CASE_EXPECT_EQ(2U, overlapping.size());
  CASE_EXPECT_EQ(110, find_valid_price_range(overlapping, 112).low);
  CASE_EXPECT_EQ(124, find_valid_price_range(overlapping, 112).high);
  CASE_EXPECT_EQ(140, find_valid_price_range(overlapping, 140).low);
  CASE_EXPECT_EQ(159, find_valid_price_range(overlapping, 140).high);
  CASE_EXPECT_EQ(160, find_valid_price_range(overlapping, 170).low);
  const auto max_price = std::numeric_limits<int64_t>::max();
  const auto single = make_valid_price_rules({{std::numeric_limits<int64_t>::min(), max_price, 0}});
  CASE_EXPECT_EQ(1U, single.size());
  CASE_EXPECT_EQ(1, find_valid_price_range(single, max_price).low);
  CASE_EXPECT_EQ(max_price, find_valid_price_range(single, 1).high);

  const auto invalid = make_valid_price_rules({{10, 1, 1}, {1, 0, 0}, {1, 100, -3}});
  CASE_EXPECT_TRUE(invalid.empty());
  CASE_EXPECT_EQ(0, find_valid_price_range(invalid, 1).high);

  // Direct callers can supply rules without going through the configuration loader.
  excel::valid_price_rules unchecked;
  unchecked.segments.push_back({1, 10, 0});
  const auto bucket = find_valid_price_range(unchecked, 5);
  CASE_EXPECT_EQ(1, bucket.low);
  CASE_EXPECT_EQ(10, bucket.high);
  CASE_EXPECT_EQ(0, find_valid_price_range(unchecked, 11).low);
  unchecked.segments.front().step = -1;
  CASE_EXPECT_EQ(0, find_valid_price_range(unchecked, 5).low);

  const auto limit = std::numeric_limits<int32_t>::max();
  const auto dense = make_valid_price_rules({{1, limit, 1}});
  CASE_EXPECT_EQ(1U, dense.size());
  CASE_EXPECT_EQ(limit, find_valid_price_range(dense, limit).low);
  CASE_EXPECT_EQ(limit, find_valid_price_range(dense, limit).high);
  CASE_EXPECT_EQ(0, find_valid_price_range(dense, int64_t{1} + limit).low);
}

CASE_TEST(trade_order, onsale_lookup_only_on_miss) {
  using statistics = order_onsale_price_statistics;
  auto rules = excel::make_valid_price_rules({{100, 140, 20}});
  int lookups = 0;
  auto lookup = [&](int64_t price) {
    ++lookups;
    return excel::find_valid_price_range(rules, price);
  };
  statistics stats;
  stats.update_ticket(lookup, 1, 104, 3);
  stats.update_ticket(lookup, 2, 105, 2);
  CASE_EXPECT_EQ(1, lookups);

  CASE_EXPECT_FALSE(stats.update_ticket(lookup, 2, 115, 2));
  CASE_EXPECT_EQ(1, lookups);
  atfw::trade::trade_product_order_price_statistics_info history;
  stats.write_ranges(*history.mutable_price_ranges());
  CASE_EXPECT_EQ(1, history.price_ranges_size());
  if (history.price_ranges_size() != 1) return;
  CASE_EXPECT_EQ(100, history.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(119, history.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(5, history.price_ranges(0).item_count());

  rules = excel::make_valid_price_rules({{113, 153, 10}});
  stats.reload_price_rules(rules);
  CASE_EXPECT_EQ(2U, stats.ticket_count());
  CASE_EXPECT_FALSE(stats.update_ticket(lookup, 2, 121, 2));
  stats.update_ticket(lookup, 3, 115, 1);
  CASE_EXPECT_EQ(1, lookups);
  atfw::trade::trade_product_order_price_statistics_info current;
  stats.write_ranges(*current.mutable_price_ranges());
  statistics::merge_snapshot(rules, history, current);
  CASE_EXPECT_EQ(1, current.price_ranges_size());
  if (current.price_ranges_size() != 1) return;
  CASE_EXPECT_EQ(113, current.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(122, current.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(2, current.price_ranges(0).order_ticket_count());
  CASE_EXPECT_EQ(3, current.price_ranges(0).item_count());

  rules = excel::make_valid_price_rules({{100, 140, 20}});
  stats.reload_price_rules(rules);
  CASE_EXPECT_EQ(2U, stats.ranges().size());
  if (stats.ranges().size() != 2) {
    return;
  }
  CASE_EXPECT_EQ(4, stats.ranges().begin()->second.item_count);
  CASE_EXPECT_EQ(2, stats.ranges().rbegin()->second.item_count);
  for (int i = 1; i <= 3; ++i) {
    stats.update_ticket(lookup, i, 0, 0);
  }
  CASE_EXPECT_TRUE(stats.ranges().empty());
  stats.update_ticket(lookup, 4, 125, 3);
  CASE_EXPECT_EQ(2, lookups);
}

CASE_TEST(trade_order, onsale_sparse_ranges) {
  using statistics = order_onsale_price_statistics;
  const auto rules = excel::make_valid_price_rules({{100, 12000, 50}});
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

  const auto rules = excel::make_valid_price_rules({{101, 130, 13}, {113, 139, 23}, {140, 149, 10}});
  statistics::merge_snapshot(rules, incoming, retained);
  CASE_EXPECT_EQ(3, retained.price_ranges_size());
  if (retained.price_ranges_size() != 3) {
    return;
  }
  CASE_EXPECT_EQ(101, retained.price_ranges(0).lowest_price());
  CASE_EXPECT_EQ(113, retained.price_ranges(0).highest_price());
  CASE_EXPECT_EQ(2, retained.price_ranges(0).order_ticket_count());
  CASE_EXPECT_EQ(3, retained.price_ranges(0).item_count());
  CASE_EXPECT_EQ(113, retained.price_ranges(1).lowest_price());
  CASE_EXPECT_EQ(135, retained.price_ranges(1).highest_price());
  CASE_EXPECT_EQ(1, retained.price_ranges(1).order_ticket_count());
  CASE_EXPECT_EQ(5, retained.price_ranges(1).item_count());
  CASE_EXPECT_EQ(140, retained.price_ranges(2).lowest_price());

  statistics stats;
  const auto lookup = lookup_in(rules);
  stats.update_ticket(lookup, 1, 101, 1);
  stats.update_ticket(lookup, 2, 113, 3);
  stats.update_ticket(lookup, 3, 114, 5);
  stats.update_ticket(lookup, 2, 0, 0);
  CASE_EXPECT_EQ(2U, stats.ranges().size());
  if (stats.ranges().size() != 2) {
    return;
  }
  CASE_EXPECT_EQ(1, stats.ranges().begin()->second.item_count);
  CASE_EXPECT_EQ(5, stats.ranges().rbegin()->second.item_count);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, onsale_preserves_all_occupied_configured_ranges) {
  order_onsale_price_statistics stats;
  const auto rules = excel::make_valid_price_rules({{1, 300, 1}});
  const auto lookup = lookup_in(rules);
  for (int64_t price = 2; price <= 257; ++price) stats.update_ticket(lookup, price, price, 1);
  stats.update_ticket(lookup, 258, 258, 1);
  stats.update_ticket(lookup, 1, 1, 1);
  CASE_EXPECT_EQ(258U, stats.ranges().size());
  CASE_EXPECT_EQ(258U, stats.ticket_count());
  for (int64_t price = 1; price <= 258; ++price) stats.update_ticket(lookup, price, 0, 0);
  CASE_EXPECT_TRUE(stats.ranges().empty());
}
}  // namespace
