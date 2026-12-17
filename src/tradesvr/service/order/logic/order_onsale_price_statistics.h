// Copyright 2026 atframework

#pragma once

#include <config/excel_config_trade_market_index.h>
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
#include <utility>

class ATFW_UTIL_SYMBOL_LOCAL order_onsale_price_statistics {
 public:
  using price_rules = excel::valid_price_rules;
  using resolved_range = excel::valid_price_range;
  using price_lookup = atfw::util::nostd::function_ref<resolved_range(int64_t)>;

  struct price_range {
    int64_t high = 0;
    int64_t ticket_count = 0;
    int64_t item_count = 0;
    // Retain the exact total so repairs can subtract from a saturated range in constant time.
    uint64_t item_count_low = 0;
    uint64_t item_count_high = 0;
  };
  using range_map = absl::btree_map<int64_t, price_range>;

  // A nonpositive price or quantity removes the ticket's previous contribution.
  bool update_ticket(price_lookup lookup, int64_t ticket_id, int64_t price, int64_t item_count);
  void reload_price_rules(const price_rules& rules);
  size_t ticket_count() const { return tickets_.size(); }
  bool has_ticket(int64_t ticket_id) const { return tickets_.count(ticket_id) != 0; }
  const range_map& ranges() const { return ranges_; }

  using ticket_quote_lookup = atfw::util::nostd::function_ref<std::pair<int64_t, int64_t>(int64_t)>;
  bool repair_tickets(int64_t& next_ticket_id, size_t& budget, price_lookup lookup, ticket_quote_lookup get_quote,
                      bool& changed);

  void write_ranges(
      google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductOnSaleDistribution>& output) const;
  static void merge_snapshot(const price_rules& rules,
                             const atfw::trade::trade_product_order_price_statistics_info& source,
                             atfw::trade::trade_product_order_price_statistics_info& destination);

 private:
  struct ticket_contribution {
    int64_t price;
    int64_t item_count;
    int64_t range_low;
  };
  static void update_range_item_count(price_range& range, int64_t delta);
  range_map ranges_;
  absl::btree_map<int64_t, ticket_contribution> tickets_;
};
