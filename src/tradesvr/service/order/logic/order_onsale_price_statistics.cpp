// Copyright 2026 atframework

#include "logic/order_onsale_price_statistics.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <tuple>
#include <vector>

namespace {

constexpr int64_t kMaxPriceRanges = 256;

int64_t add_count(int64_t count, int64_t delta) {
  return count + std::min(delta, std::numeric_limits<int64_t>::max() - count);
}

}  // namespace

order_onsale_price_statistics::price_rules order_onsale_price_statistics::make_price_rules(
    std::vector<valid_price_segment> segments) {
  int64_t total = 0;
  int64_t last = 0;
  for (auto& segment : segments) {
    if (segment.step <= 0 || segment.sp_max <= 0 || segment.sp_min > segment.sp_max) {
      segment.step = 0;
      continue;
    }
    if (segment.sp_min < 1) {
      // Skip nonpositive ticks while keeping the progression anchored to sp_min.
      segment.sp_min = (segment.step + (segment.sp_min % segment.step));
      if (segment.sp_min > segment.sp_max) {
        segment.step = 0;
        continue;
      }
    }
    total += ((segment.sp_max - segment.sp_min) / segment.step) + int64_t{1};
    last = std::max<int64_t>(last, segment.sp_max);
  }
  price_rules rules;
  if (total == 0) {
    return rules;
  }
  std::sort(segments.begin(), segments.end(), [](const valid_price_segment& lhs, const valid_price_segment& rhs) {
    return std::tie(lhs.sp_min, lhs.sp_max, lhs.step) < std::tie(rhs.sp_min, rhs.sp_max, rhs.step);
  });

  // Reserve the outer ranges for prices below the table and above its last segment.
  const int64_t budget = kMaxPriceRanges - 2;
  const int64_t stride = 1 + ((total - 1) / budget);
  rules.reserve(static_cast<size_t>(1 + ((total - 1) / stride)) + 1);
  int64_t offset = 0;
  for (const auto& segment : segments) {
    if (segment.step == 0) {
      continue;
    }
    const int64_t count = ((segment.sp_max - segment.sp_min) / segment.step) + int64_t{1};
    for (; offset < count; offset += stride) {
      rules.push_back(segment.sp_min + (offset * segment.step));
    }
    offset -= count;
  }
  std::sort(rules.begin(), rules.end());
  rules.erase(std::unique(rules.begin(), rules.end()), rules.end());
  rules.push_back(last + 1);
  return rules;
}

order_onsale_price_statistics::resolved_range order_onsale_price_statistics::price_bounds(const price_rules& rules,
                                                                                          int64_t price) {
  const auto next = std::upper_bound(rules.begin(), rules.end(), price);
  const int64_t low = next == rules.begin() ? 1 : *std::prev(next);
  const int64_t high = next == rules.end() ? std::numeric_limits<int64_t>::max() : *next - 1;
  return {low, high};
}

order_onsale_price_statistics::price_range& order_onsale_price_statistics::find_or_add_range(price_lookup lookup,
                                                                                             int64_t price) {
  auto next = ranges_.upper_bound(price);
  auto prev = next == ranges_.begin() ? ranges_.end() : std::prev(next);
  if (prev != ranges_.end() && price <= prev->second.high) {
    return prev->second;
  }

  auto bounds = lookup(price);
  // A new configuration can overlap older occupied ranges. Use only the unoccupied gap.
  if (next != ranges_.end()) {
    bounds.high = std::min(bounds.high, next->first - 1);
  }
  if (prev != ranges_.end()) {
    bounds.low = std::max(bounds.low, prev->second.high + 1);
  }

  // Mixed generations can fill the limit. Combine the new interval with its neighbor on insertion.
  if (ranges_.size() >= kMaxPriceRanges) {
    if (prev != ranges_.end()) {
      prev->second.high = bounds.high;
      return prev->second;
    }
    auto first = next->second;
    ranges_.erase(next);
    return ranges_.emplace(bounds.low, first).first->second;
  }
  auto& range = ranges_[bounds.low];
  range.high = bounds.high;
  return range;
}

void order_onsale_price_statistics::update_range_item_count(price_range& range, int64_t delta) {
  const auto previous_low = range.item_count_low;
  range.item_count_low += static_cast<uint64_t>(delta);
  if (delta > 0) {
    if (range.item_count_low < previous_low) {
      ++range.item_count_high;
    }
  } else if (range.item_count_low > previous_low) {
    --range.item_count_high;
  }
  constexpr auto max_count = std::numeric_limits<int64_t>::max();
  range.item_count = range.item_count_high == 0 && range.item_count_low <= static_cast<uint64_t>(max_count)
                         ? static_cast<int64_t>(range.item_count_low)
                         : max_count;
}

bool order_onsale_price_statistics::update_ticket(price_lookup lookup, int64_t ticket_id, int64_t price,
                                                  int64_t item_count) {
  auto previous = tickets_.find(ticket_id);
  const bool on_sale = price > 0 && item_count > 0;
  if (previous != tickets_.end()) {
    auto old_range = std::prev(ranges_.upper_bound(previous->second.price));
    const int64_t old_items = previous->second.item_count;
    const bool same_range = on_sale && price >= old_range->first && price <= old_range->second.high;
    if (on_sale) {
      previous->second = {price, item_count};
    } else {
      tickets_.erase(previous);
    }
    if (same_range && old_items == item_count) {
      return false;
    }

    if (!same_range) {
      --old_range->second.ticket_count;
    }
    update_range_item_count(old_range->second, (same_range ? item_count : 0) - old_items);
    if (old_range->second.item_count <= 0) {
      ranges_.erase(old_range);
    }
    if (same_range || !on_sale) {
      return true;
    }
  } else {
    if (!on_sale) {
      return false;
    }
    tickets_.emplace(ticket_id, ticket_contribution{price, item_count});
  }

  auto& range = find_or_add_range(lookup, price);
  ++range.ticket_count;
  update_range_item_count(range, item_count);
  return true;
}

bool order_onsale_price_statistics::repair_tickets(int64_t& next_ticket_id, size_t& budget, price_lookup lookup,
                                                   ticket_quote_lookup get_quote, bool& changed) {
  auto ticket = tickets_.lower_bound(next_ticket_id);
  while (ticket != tickets_.end() && budget > 0) {
    --budget;
    const auto ticket_id = ticket->first;
    const auto quote = get_quote(ticket_id);
    const bool needs_repair = quote.first != ticket->second.price || quote.second != ticket->second.item_count;
    ++ticket;
    const bool done = ticket == tickets_.end();
    if (!done) {
      next_ticket_id = ticket->first;
    }
    if (needs_repair) {
      changed = update_ticket(lookup, ticket_id, quote.first, quote.second) || changed;
      if (done) {
        return true;
      }
      ticket = tickets_.lower_bound(next_ticket_id);
    }
  }
  return ticket == tickets_.end();
}

void order_onsale_price_statistics::write_ranges(
    google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductOnSaleDistribution>& output) const {
  output.Clear();
  for (const auto& entry : ranges_) {
    auto* range = output.Add();
    range->set_lowest_price(entry.first);
    range->set_highest_price(entry.second.high);
    range->set_order_ticket_count(entry.second.ticket_count);
    range->set_item_count(entry.second.item_count);
  }
}

void order_onsale_price_statistics::merge_snapshot(
    price_lookup lookup, const atfw::trade::trade_product_order_price_statistics_info& source,
    atfw::trade::trade_product_order_price_statistics_info& destination) {
  // A historical interval may span several current ticks. Merge overlapping occupied intervals
  // so the reported bounds still cover every order without guessing its individual price.
  range_map occupied;
  auto add = [&](int64_t low, int64_t high, int64_t tickets, int64_t items) {
    if (low <= 0 || tickets <= 0 || items <= 0) {
      return;
    }
    auto& range = occupied[low];
    range.high = std::max({range.high, low, high});
    range.ticket_count = add_count(range.ticket_count, tickets);
    range.item_count = add_count(range.item_count, items);
  };

  const atfw::trade::trade_product_order_price_statistics_info* snapshots[] = {&destination, &source};
  for (const auto* snapshot : snapshots) {
    if (!snapshot->price_ranges().empty()) {
      for (const auto& range : snapshot->price_ranges()) {
        add(range.lowest_price(), range.highest_price(), range.order_ticket_count(), range.item_count());
      }
    } else {
      for (const auto& record : snapshot->order_price_statistics()) {
        if (record.onsale_price() <= 0 || record.order_ticket_count() <= 0 || record.item_count() <= 0) {
          continue;
        }
        const auto bounds = lookup(record.onsale_price());
        add(bounds.low, bounds.high, record.order_ticket_count(), record.item_count());
      }
    }
  }

  destination.clear_order_price_statistics();
  destination.clear_price_ranges();
  atfw::trade::DTradeMarketProductOnSaleDistribution* output = nullptr;
  for (const auto& entry : occupied) {
    if (output == nullptr ||
        (output->highest_price() < entry.first && destination.price_ranges_size() < kMaxPriceRanges)) {
      output = destination.add_price_ranges();
      output->set_lowest_price(entry.first);
    }
    output->set_highest_price(std::max(output->highest_price(), entry.second.high));
    output->set_order_ticket_count(add_count(output->order_ticket_count(), entry.second.ticket_count));
    output->set_item_count(add_count(output->item_count(), entry.second.item_count));
  }
}
