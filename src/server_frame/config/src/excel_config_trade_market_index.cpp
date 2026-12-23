// Copyright 2026 atframework

#include "config/excel_config_trade_market_index.h"

#include <lock/lock_holder.h>
#include <lock/spin_lock.h>
#include <log/log_wrapper.h>
#include <random/random_generator.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <google/protobuf/duration.pb.h>
#include <google/protobuf/message.h>
#include <google/protobuf/timestamp.pb.h>

#include <protocol/config/com.struct.trade.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <algorithm>
#include <limits>
#include <memory>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "config/excel/config_easy_api.h"
#include "config/excel/config_manager.h"
#include "config/excel_config_const_index.h"

namespace excel {

EXCEL_CONFIG_LOADER_API valid_price_rules make_valid_price_rules(std::vector<valid_price_segment> rows) {
  for (auto& row : rows) {
    if (row.step == 0) {
      // 零步长表示整个区间一档。先限定正价格，再计算闭区间宽度，避免溢出。
      row.min_price = std::max<int64_t>(1, row.min_price);
      if (row.min_price <= row.max_price) {
        row.step = row.max_price - row.min_price + 1;
      }
    } else if (row.min_price <= 0 && row.step > 0) {
      // 非正起点仍按原步长对齐，避免计算 price - INT64_MIN。
      row.min_price = row.step + (row.min_price % row.step);
    }
  }
  rows.erase(
      std::remove_if(rows.begin(), rows.end(),
                     [](const valid_price_segment& row) { return row.step <= 0 || row.min_price > row.max_price; }),
      rows.end());
  std::sort(rows.begin(), rows.end(), [](const valid_price_segment& l, const valid_price_segment& r) {
    return std::tie(l.min_price, l.max_price, l.step) < std::tie(r.min_price, r.max_price, r.step);
  });
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  bool has_overlap = false;
  for (size_t i = 1; i < rows.size(); ++i) {
    // 共用端点归下一行。
    if (rows[i - 1].max_price == rows[i].min_price && rows[i - 1].min_price < rows[i].min_price) {
      --rows[i - 1].max_price;
    }
    has_overlap = has_overlap || rows[i - 1].max_price >= rows[i].min_price;
  }
  return {std::move(rows), has_overlap};
}

EXCEL_CONFIG_LOADER_API valid_price_range find_valid_price_range(const valid_price_rules& rules, int64_t price) {
  const auto& rows = rules.segments;
  auto it = std::upper_bound(rows.begin(), rows.end(), price,
                             [](int64_t value, const valid_price_segment& row) { return value < row.min_price; });
  if (it == rows.begin()) {
    return {};
  }
  auto bucket = [price](const valid_price_segment& row) -> valid_price_range {
    if (row.step < 0 || row.min_price <= 0 || price > row.max_price) {
      return {};
    }
    if (row.step == 0) {
      return {row.min_price, row.max_price};
    }
    const auto low = price - ((price - row.min_price) % row.step);
    return {low, low + std::min(row.step - 1, row.max_price - low)};
  };
  if (!rules.has_overlap) {
    return bucket(*(it - 1));
  }

  // 交叉配置可能有较早开始的长段，取下限最高的整档。
  valid_price_range result{};
  while (it != rows.begin()) {
    const auto candidate = bucket(*--it);
    if (candidate.low > result.low || (candidate.low == result.low && candidate.high > result.high)) {
      result = candidate;
    }
  }
  return result;
}

namespace {
static const config_manager::config_group_ptr_t& get_trade_market_group() {
  const auto& group = get_current_config_group();
  // 按需加载只创建配置组，不触发全表加载后的跨表索引回调。
  if (group && !group->trade_market_index.initialized_) {
    setup_trade_market_index(*group);
  }
  return group;
}

static const valid_price_rules_ptr& get_market_rules(int32_t market_id) {
  static const valid_price_rules_ptr empty;
  const auto& group = get_trade_market_group();
  if (!group) {
    return empty;
  }
  const auto& markets = group->trade_market_index.market_config_;
  auto it = markets.find(market_id);
  return it == markets.end() ? empty : it->second;
}
}  // namespace

EXCEL_CONFIG_LOADER_API valid_price_range find_valid_price_range(int32_t market_id, int64_t price) {
  const auto rules = get_market_rules(market_id);
  return rules ? find_valid_price_range(*rules, price) : valid_price_range{};
}

EXCEL_CONFIG_LOADER_API const valid_price_rules& get_valid_price_rules(valid_price_cache& cache, int32_t market_id) {
  auto it = cache.find(market_id);
  if (it == cache.end()) {
    it = cache.emplace(market_id, get_market_rules(market_id)).first;
  }
  static const valid_price_rules empty;
  return it->second ? *it->second : empty;
}

EXCEL_CONFIG_LOADER_API std::unordered_set<int32_t> reload_valid_price_rules(valid_price_cache& cache) {
  std::unordered_set<int32_t> changed;
  for (auto it = cache.begin(); it != cache.end();) {
    const auto& rules = get_market_rules(it->first);
    if (rules != it->second) {
      changed.insert(it->first);
      it->second = rules;
    }
    if (!it->second && !get_ExcelTradeMarket_by_id(it->first)) {
      it = cache.erase(it);
    } else {
      ++it;
    }
  }
  return changed;
}

EXCEL_CONFIG_LOADER_API void setup_trade_market_index(config_group_t& group) {
  static atfw::util::lock::spin_lock snapshot_lock;
  static auto latest = std::make_shared<const valid_price_cache>();
  std::shared_ptr<const valid_price_cache> previous;
  {
    atfw::util::lock::lock_holder<atfw::util::lock::spin_lock> guard{snapshot_lock};
    previous = latest;
  }

  trade_market_index_t market_index;
  std::unordered_map<int32_t, std::vector<int32_t>> markets_by_price_id;
  for (const auto& data : group.ExcelTradeMarket.get_all_of_id()) {
    const auto market_id = data.second->id();
    if (data.second->calculate_pool_id() > 0) {
      market_index.calculate_pool_sharing_market_config_[data.second->calculate_pool_id()].insert(market_id);
    }
    if (data.second->valid_price_id() == 0) {
      market_index.market_config_[market_id];
    } else {
      markets_by_price_id[data.second->valid_price_id()].push_back(market_id);
    }
  }

  for (const auto& entry : markets_by_price_id) {
    auto rows = group.ExcelTradeValidPrice.get_list_by_id(entry.first);
    if (!rows) {
      continue;
    }
    std::vector<valid_price_segment> segments;
    segments.reserve(rows->size());
    for (const auto& row : *rows) {
      if (row->range() < 0 || row->min_price() > row->max_price()) {
        FWLOGERROR("Invalid trade price segment [{}, {}] step {} for market {}", row->min_price(), row->max_price(),
                   row->range(), entry.second.front());
        continue;
      }
      segments.push_back({row->min_price(), row->max_price(), row->range()});
    }

    // 只与上一次构建的市场规则比较，共用同一规则时避免重复比较价格段。
    auto normalized = make_valid_price_rules(std::move(segments));
    valid_price_rules_ptr rules;
    const valid_price_rules* last_checked = nullptr;
    for (auto market_id : entry.second) {
      auto old = previous->find(market_id);
      if (old == previous->end() || !old->second || old->second.get() == last_checked) {
        continue;
      }
      last_checked = old->second.get();
      if (last_checked->segments == normalized.segments) {
        rules = old->second;
        break;
      }
    }
    if (!rules) {
      rules = std::make_shared<valid_price_rules>(std::move(normalized));
    }
    for (auto market_id : entry.second) {
      market_index.market_config_.emplace(market_id, rules);
    }
  }
  auto next = std::make_shared<const valid_price_cache>(market_index.market_config_);
  {
    atfw::util::lock::lock_holder<atfw::util::lock::spin_lock> guard{snapshot_lock};
    latest.swap(next);
  }

  for (const auto& iter : group.ExcelTradeAmountCoefficient.get_all_of_id_group()) {
    int32_t id_group = std::get<0>(iter.first);
    auto& cache_data = market_index.trade_amount_coefficient_config_[id_group];
    for (const auto& data : *iter.second) {
      cache_data.emplace_back(data->trade_amount(), data->trade_amount_cofficient());
    }
    std::sort(cache_data.begin(), cache_data.end(), [](const auto& l, const auto& r) { return l.first > r.first; });
  }

  for (const auto& iter : group.ExcelTradeCommodity.get_all_of_id_market_id()) {
    const auto& item = iter.second;
    auto market_config = group.ExcelTradeMarket.get_by_id(item->market_id());
    if (nullptr == market_config) {
      continue;
    }

    auto& sort_by_product_id_map = market_index.calculate_pool_product_config_[market_config->calculate_pool_id()];
    sort_by_product_id_map[item->id()].emplace_back(item->market_id());

    auto& sort_product_id_by_pool_id =
        market_index.product_ids_by_calculate_pool_id_config_[market_config->calculate_pool_id()];
    sort_product_id_by_pool_id.emplace_back(item->id());
  }
  market_index.initialized_ = true;
  group.trade_market_index = std::move(market_index);
}

EXCEL_CONFIG_LOADER_API const product_sharing_market_config_t* get_trade_product_sharing_makert_by_calculate_pool_id(
    int32_t calculate_pool_id) {
  auto current_group = excel::get_current_config_group();
  if (current_group == nullptr) {
    return nullptr;
  }

  auto it_find = current_group->trade_market_index.calculate_pool_product_config_.find(calculate_pool_id);
  if (it_find == current_group->trade_market_index.calculate_pool_product_config_.end()) {
    return nullptr;
  }

  return &(it_find->second);
}

EXCEL_CONFIG_LOADER_API const std::vector<int32_t>* get_trade_product_id_by_calculate_pool_id(
    int32_t calculate_pool_id) {
  auto current_group = excel::get_current_config_group();
  if (current_group == nullptr) {
    return nullptr;
  }

  auto it_find = current_group->trade_market_index.product_ids_by_calculate_pool_id_config_.find(calculate_pool_id);
  if (it_find == current_group->trade_market_index.product_ids_by_calculate_pool_id_config_.end()) {
    return nullptr;
  }

  return &it_find->second;
}

EXCEL_CONFIG_LOADER_API const std::vector<int32_t>*
get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(int32_t calculate_pool_id, int32_t product_id) {
  const auto* market_config_t = excel::get_trade_product_sharing_makert_by_calculate_pool_id(calculate_pool_id);
  if (nullptr == market_config_t) {
    return nullptr;
  }

  auto it_find = market_config_t->find(product_id);
  if (it_find == market_config_t->end()) {
    return nullptr;
  }

  return &(it_find->second);
}

EXCEL_CONFIG_LOADER_API ::excel::excel_config_type_traits::shared_ptr<
    const ::PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity>
get_trade_product_cfg_by_calculate_pool_id_and_product_id(int32_t calculate_pool_id, int32_t product_id) {
  const auto* sharing_market_ids =
      get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(calculate_pool_id, product_id);
  if (sharing_market_ids == nullptr) {
    return nullptr;
  }

  for (int32_t market_id : *sharing_market_ids) {
    auto product_cfg = excel::get_ExcelTradeCommodity_by_id_market_id(product_id, market_id);
    if (product_cfg != nullptr && product_cfg->is_calculate_standard_price()) {
      return product_cfg;
    }
  }

  return nullptr;
}

namespace {
// 标准价乘百分比可能超过 int64，先分解整数和余数，最终超出上限时饱和。
int64_t scale_price(int64_t standard_price, int64_t percent) {
  if (standard_price <= 0 || percent <= 0) {
    return 0;
  }
  const auto limit = std::numeric_limits<int64_t>::max();
  constexpr int64_t kPricePercentBase = 100;
  const auto whole = standard_price / kPricePercentBase;
  const auto fraction = standard_price % kPricePercentBase;
  const auto fractional_part = (fraction * (percent % kPricePercentBase)) + (kPricePercentBase / 2);
  const auto remainder = (fraction * (percent / kPricePercentBase)) + (fractional_part / kPricePercentBase);
  if (whole > (limit - remainder) / percent) {
    return limit;
  }
  return (whole * percent) + remainder;
}
}  // namespace

EXCEL_CONFIG_LOADER_API bool trade_market_index_sales_is_valid_price(int32_t market_id, int32_t product_id,
                                                                     int64_t current_standard_price,
                                                                     int64_t input_price, bool auction,
                                                                     int64_t& current_min_price,
                                                                     int64_t& current_max_price) {
  auto current_group = get_trade_market_group();
  if (current_group == nullptr) {
    return false;
  }

  auto item_row = current_group->ExcelTradeCommodity.get_by_id_market_id(product_id, market_id);
  if (item_row == nullptr) {
    return false;
  }
  auto market_row = current_group->ExcelTradeMarket.get_by_id(market_id);
  if (market_row == nullptr) {
    return false;
  }
  const auto& market_config_iter = current_group->trade_market_index.market_config_.find(market_id);
  if (market_config_iter == current_group->trade_market_index.market_config_.end()) {
    return false;
  }
  const auto& market_config = market_config_iter->second;

  if (input_price < market_row->valid_lower_limit()) {
    return false;
  }
  current_max_price = std::max<int64_t>(1, scale_price(current_standard_price, item_row->price_upper_limit()));
  current_min_price = std::max<int64_t>(1, scale_price(current_standard_price, item_row->price_lower_limit()));
  if (input_price > current_max_price || input_price < current_min_price) {
    return false;
  }

  if (auction) {
    return true;
  }

  return market_config && input_price > 0 && find_valid_price_range(*market_config, input_price).low == input_price;
}

EXCEL_CONFIG_LOADER_API int32_t trade_market_index_get_trade_amount_coefficient(int32_t coefficient_group,
                                                                                int64_t trade_number) {
  if (trade_number <= 0) {
    return 0;
  }
  auto current_group = get_trade_market_group();
  if (current_group == nullptr) {
    return 0;
  }
  auto group_iter = current_group->trade_market_index.trade_amount_coefficient_config_.find(coefficient_group);
  if (group_iter == current_group->trade_market_index.trade_amount_coefficient_config_.end()) {
    return 0;
  }
  auto iter = std::lower_bound(group_iter->second.begin(), group_iter->second.end(), trade_number,
                               [](const auto& l, int64_t number) { return l.first > number; });
  if (iter == group_iter->second.end()) {
    return 0;
  }
  return iter->second;
}

namespace {
using RandomGenerator = util::random::xoshiro256_starstar;

static RandomGenerator& GetRandomGenerator() {
  static std::unique_ptr<RandomGenerator> ret;
  if ATFW_UTIL_LIKELY_CONDITION (ret) {
    return *ret;
  }

  ret = std::unique_ptr<RandomGenerator>(new RandomGenerator());
  ret->init_seed(static_cast<RandomGenerator::result_type>(time(NULL)));
  return *ret;
}
}  // namespace

EXCEL_CONFIG_LOADER_API int32_t trade_market_index_random_sell_delay(int32_t sell_delay_id, int32_t hour) {
  auto current_group = excel::get_current_config_group();
  if (current_group == nullptr) {
    return -1;
  }

  auto sell_delay_row = current_group->ExcelTradeSellDelay.get_by_id(sell_delay_id);
  if (sell_delay_row == nullptr) {
    return -1;
  }

  if (hour >= sell_delay_row->random_time_size()) {
    return -1;
  }

  const auto& config = sell_delay_row->random_time(hour);
  if (config.min().seconds() >= config.max().seconds()) {
    return static_cast<int32_t>(config.min().seconds());
  }

  return static_cast<int32_t>(
      GetRandomGenerator().random_between<int64_t>(config.min().seconds(), config.max().seconds()));
}

}  // namespace excel
