// Copyright 2026 atframework

#include "logic/order_onsale_price_statistics.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <vector>

namespace {

int64_t add_count(int64_t count, int64_t delta) {
  return count + std::min(delta, std::numeric_limits<int64_t>::max() - count);
}

}  // namespace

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
    const auto old = previous->second;
    if (old.price == price && old.item_count == item_count) {
      return false;
    }
    // 交叉档位下不能按价格反推原档，撤单和改价必须扣回当时记录的档位。
    auto range = ranges_.find(old.range_low);
    if (range != ranges_.end()) {
      if (on_sale && price >= range->first && price <= range->second.high) {
        previous->second = {price, item_count, old.range_low};
        update_range_item_count(range->second, item_count - old.item_count);
        return old.item_count != item_count;
      }
      update_range_item_count(range->second, -old.item_count);
      if (--range->second.ticket_count == 0) {
        ranges_.erase(range);
      }
    }
    if (!on_sale) {
      tickets_.erase(previous);
      return true;
    }
  } else if (!on_sale) {
    return false;
  }

  // 未配置的价格保留原始订单贡献，配置补齐时按实际价格归档。
  auto& ticket = tickets_[ticket_id];
  ticket = {price, item_count, 0};
  auto next = ranges_.upper_bound(price);
  auto range = next == ranges_.begin() ? ranges_.end() : std::prev(next);
  if (range == ranges_.end() || range->second.high < price) {
    const auto bounds = lookup(price);
    if (bounds.low <= 0 || bounds.low > price || bounds.high < price) {
      return true;
    }
    range = ranges_.emplace(bounds.low, price_range{}).first;
    range->second.high = bounds.high;
  }
  ticket.range_low = range->first;
  ++range->second.ticket_count;
  update_range_item_count(range->second, item_count);
  return true;
}

void order_onsale_price_statistics::reload_price_rules(const price_rules& rules) {
  ranges_.clear();
  for (auto& entry : tickets_) {
    auto& ticket = entry.second;
    const auto bounds = excel::find_valid_price_range(rules, ticket.price);
    ticket.range_low = bounds.low;
    if (bounds.low > 0) {
      auto& range = ranges_[bounds.low];
      range.high = bounds.high;
      ++range.ticket_count;
      update_range_item_count(range, ticket.item_count);
    }
  }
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
    const price_rules& rules, const atfw::trade::trade_product_order_price_statistics_info& source,
    atfw::trade::trade_product_order_price_statistics_info& destination) {
  using range_type = atfw::trade::DTradeMarketProductOnSaleDistribution;
  auto valid = [&rules](const range_type& range, const range_type* existing) {
    if (range.lowest_price() <= 0 || range.order_ticket_count() <= 0 || range.item_count() <= 0) {
      return false;
    }
    // 同起点的目标档位已经校验过，只需核对上限。
    if (existing != nullptr) {
      return range.highest_price() == existing->highest_price();
    }
    const auto bounds = excel::find_valid_price_range(rules, range.lowest_price());
    return bounds.low == range.lowest_price() && bounds.high == range.highest_price();
  };
  auto accumulate = [](range_type& target, const range_type& delta) {
    target.set_order_ticket_count(add_count(target.order_ticket_count(), delta.order_ticket_count()));
    target.set_item_count(add_count(target.item_count(), delta.item_count()));
  };

  auto& ranges = *destination.mutable_price_ranges();
  auto by_price = [](const range_type* left, const range_type* right) {
    return left->lowest_price() < right->lowest_price();
  };
  if (!std::is_sorted(ranges.pointer_begin(), ranges.pointer_end(), by_price)) {
    std::sort(ranges.pointer_begin(), ranges.pointer_end(), by_price);
  }

  // 原地剔除失效档位并合并重复项。RemoveLast 保留对象，后续 Add 可以复用。
  int kept = 0;
  for (int i = 0; i < ranges.size(); ++i) {
    const auto& range = ranges.Get(i);
    if (!valid(range, nullptr)) {
      continue;
    }
    if (kept > 0 && ranges.Get(kept - 1).lowest_price() == range.lowest_price()) {
      accumulate(*ranges.Mutable(kept - 1), range);
      continue;
    }
    if (range.hide_more()) {
      ranges.Mutable(i)->clear_hide_more();
    }
    if (kept != i) {
      ranges.SwapElements(kept, i);
    }
    ++kept;
  }
  while (ranges.size() > kept) {
    ranges.RemoveLast();
  }

  // 同步向前扫描。原档位直接累加，新档位追加到尾部，相同价格只追加一次。
  int pos = 0;
  range_type* target = nullptr;
  auto merge_range = [&](const range_type& range) {
    if (target == nullptr || target->lowest_price() != range.lowest_price()) {
      while (pos < kept && ranges.Get(pos).lowest_price() < range.lowest_price()) {
        ++pos;
      }
      target = pos < kept && ranges.Get(pos).lowest_price() == range.lowest_price() ? ranges.Mutable(pos) : nullptr;
    }
    if (!valid(range, target)) {
      return;
    }
    if (target == nullptr) {
      target = ranges.Add();
      target->set_lowest_price(range.lowest_price());
      target->set_highest_price(range.highest_price());
    }
    accumulate(*target, range);
  };

  // write_ranges 已按价格排序，仅在收到乱序快照时临时排序指针。
  const auto& input = source.price_ranges();
  if (std::is_sorted(input.pointer_begin(), input.pointer_end(), by_price)) {
    std::for_each(input.begin(), input.end(), merge_range);
  } else {
    std::vector<const range_type*> sorted(input.pointer_begin(), input.pointer_end());
    std::sort(sorted.begin(), sorted.end(), by_price);
    for (const auto* range : sorted) {
      merge_range(*range);
    }
  }
  // 新档位与原档位交错时只调整指针顺序。
  if (kept > 0 && kept < ranges.size() && ranges.Get(kept - 1).lowest_price() > ranges.Get(kept).lowest_price()) {
    std::sort(ranges.pointer_begin(), ranges.pointer_end(), by_price);
  }
}
