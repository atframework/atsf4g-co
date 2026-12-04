// Copyright 2026 atframework

#pragma once

#include <config/server_frame_build_feature.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on
#include <protocol/pbdesc/svr.struct.trade.pb.h>
// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <absl/container/btree_map.h>
#include <nostd/function_ref.h>

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

class ATFW_UTIL_SYMBOL_LOCAL order_onsale_price_statistics {
 public:
  struct valid_price_segment {
    int32_t sp_min;
    int32_t sp_max;
    int32_t step;
  };
  // A sampled Excel row describes its ticks without allocating a record for each tick.
  struct price_rule {
    int64_t first;
    int64_t last;
    int64_t step;
  };
  using price_rules = std::vector<price_rule>;
  static price_rules make_price_rules(std::vector<valid_price_segment> segments);
  struct resolved_range {
    int64_t low;
    int64_t high;
  };
  using price_lookup = atfw::util::nostd::function_ref<resolved_range(int64_t)>;
  static resolved_range price_bounds(const price_rules& rules, int64_t price);

  struct price_range {
    // Keep the boundary used at creation so later Excel reloads cannot move an occupied range.
    int64_t high = 0;
    int64_t ticket_count = 0;
    int64_t item_count = 0;
  };
  using range_map = absl::btree_map<int64_t, price_range>;

  // A nonpositive price or quantity removes the ticket's previous contribution.
  bool update_ticket(price_lookup lookup, int64_t ticket_id, int64_t price, int64_t item_count);
  size_t ticket_count() const { return tickets_.size(); }
  const range_map& ranges() const { return ranges_; }

  void write_ranges(
      google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductOnSaleDistribution>& output) const;
  static void merge_snapshot(price_lookup lookup, const atfw::trade::trade_product_order_price_statistics_info& source,
                             atfw::trade::trade_product_order_price_statistics_info& destination);

 private:
  struct ticket_contribution {
    int64_t price;
    int64_t item_count;
  };
  price_range& find_or_add_range(price_lookup lookup, int64_t price);
  void update_range_item_count(range_map::iterator range, int64_t delta);
  range_map ranges_;
  std::unordered_map<int64_t, ticket_contribution> tickets_;
};
