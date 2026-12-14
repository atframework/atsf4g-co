// Copyright 2026 atframework

#include "config/excel_config_trade_market_index.h"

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

#include "config/excel/config_easy_api.h"
#include "config/excel/config_manager.h"
#include "config/excel_config_const_index.h"

namespace excel {

EXCEL_CONFIG_LOADER_API void setup_trade_market_index(config_group_t& group) {
  // 版本未变的全量重载可能复用同一个配置组，不能重复追加索引。
  group.trade_market_index = {};
  for (const auto& data : group.ExcelTradeMarket.get_all_of_id()) {
    if (data.second->calculate_pool_id() > 0) {
      group.trade_market_index.calculate_pool_sharing_market_config_[data.second->calculate_pool_id()].insert(
          data.second->id());
    }

    int32_t valid_price_id = data.second->valid_price_id();
    if (valid_price_id == 0) {
      group.trade_market_index.market_config_[data.second->id()];
      continue;
    }
    auto row = group.ExcelTradeValidPrice.get_list_by_id(valid_price_id);
    if (row == nullptr) {
      continue;
    }
    auto& market = group.trade_market_index.market_config_[data.second->id()];
    for (const auto& id_data : *row) {
      const auto range = id_data->range();
      if (range <= 0) {
        FWLOGERROR("Invalid trade price range step {} for market {}", range, data.second->id());
        continue;
      }
      for (int64_t price = id_data->sp_min(); price <= id_data->sp_max(); price += range) {
        market.valid_price_.insert(price);
        market.valid_price_vec_.push_back(price);
      }
    }
    std::sort(market.valid_price_vec_.begin(), market.valid_price_vec_.end());
  }

  for (const auto& iter : group.ExcelTradeAmountCoefficient.get_all_of_id_group()) {
    int32_t id_group = std::get<0>(iter.first);
    auto& cache_data = group.trade_market_index.trade_amount_coefficient_config_[id_group];
    for (const auto& data : *iter.second) {
      cache_data.emplace_back(-data->trade_amount(), data->trade_amount_cofficient());
    }
    std::sort(
        cache_data.begin(), cache_data.end(),
        [](const std::pair<int32_t, int32_t>& l, const std::pair<int32_t, int32_t>& r) { return l.first < r.first; });
  }

  for (const auto& iter : group.ExcelTradeCommodity.get_all_of_id_market_id()) {
    auto& item = iter.second;
    auto market_config = group.ExcelTradeMarket.get_by_id(item->market_id());
    if (nullptr == market_config) {
      continue;
    }

    auto& sort_by_product_id_map =
        group.trade_market_index.calculate_pool_product_config_[market_config->calculate_pool_id()];
    sort_by_product_id_map[item->id()].emplace_back(item->market_id());

    auto& sort_product_id_by_pool_id =
        group.trade_market_index.product_ids_by_calculate_pool_id_config_[market_config->calculate_pool_id()];
    sort_product_id_by_pool_id.emplace_back(item->id());
  }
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

  return &(it_find->second);
}

EXCEL_CONFIG_LOADER_API const std::vector<int32_t>*
get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(int32_t calculate_pool_id, int32_t product_id) {
  auto market_config_t = excel::get_trade_product_sharing_makert_by_calculate_pool_id(calculate_pool_id);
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
  auto* sharing_market_ids =
      get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(calculate_pool_id, product_id);
  if (!sharing_market_ids) {
    return nullptr;
  }

  for (int32_t market_id : *sharing_market_ids) {
    auto product_cfg = excel::get_ExcelTradeCommodity_by_id_market_id(product_id, market_id);
    if (product_cfg != nullptr && product_cfg->is_calculate_sp()) {
      return product_cfg;
    }
  }

  return nullptr;
}

EXCEL_CONFIG_LOADER_API bool trade_market_index_sales_is_valid_price(int32_t market_id, int32_t product_id,
                                                                     int64_t current_standard_price,
                                                                     int64_t input_price, bool auction,
                                                                     int64_t& current_min_price,
                                                                     int64_t& current_max_price) {
  auto current_group = excel::get_current_config_group();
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
  int64_t upper_limit = item_row->price_upper_limit();
  int64_t lower_limit = item_row->price_lower_limit();

  int64_t upper_price = (current_standard_price * upper_limit) / 10;
  int64_t lower_price = (current_standard_price * lower_limit) / 10;

  int64_t tmp = 0;

  tmp = upper_price % 10;
  upper_price /= 10;
  if (tmp >= 5) {
    ++upper_price;
  }

  tmp = lower_price % 10;
  lower_price /= 10;
  if (tmp >= 5) {
    ++lower_price;
  }

  if (upper_price <= 0) {
    upper_price = 1;
  }
  if (lower_price <= 0) {
    lower_price = 1;
  }

  current_max_price = upper_price;
  current_min_price = lower_price;

  if (input_price > upper_price || input_price < lower_price) {
    return false;
  }

  if (auction) {
    return true;
  }

  return market_config.valid_price_.find(input_price) != market_config.valid_price_.end();
}

EXCEL_CONFIG_LOADER_API int32_t trade_market_index_get_trade_amount_coefficient(int32_t coefficient_group,
                                                                                int32_t trade_number) {
  if (trade_number <= 0) {
    return 0;
  }
  auto current_group = excel::get_current_config_group();
  if (current_group == nullptr) {
    return 0;
  }
  auto group_iter = current_group->trade_market_index.trade_amount_coefficient_config_.find(coefficient_group);
  if (group_iter == current_group->trade_market_index.trade_amount_coefficient_config_.end()) {
    return 0;
  }
  auto iter =
      std::lower_bound(group_iter->second.begin(), group_iter->second.end(), -trade_number,
                       [](const std::pair<int32_t, int32_t>& l, int32_t number) -> bool { return l.first < number; });
  if (iter == group_iter->second.end()) {
    return 0;
  }
  return iter->second;
}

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

EXCEL_CONFIG_LOADER_API int64_t trade_market_index_get_price_by_price_level(int32_t market_id, int64_t standard_price,
                                                                            int32_t price_level, int32_t product_id,
                                                                            int32_t auction) {
  auto current_group = excel::get_current_config_group();
  if (current_group == nullptr) {
    return 0;
  }

  const auto& market_config_iter = current_group->trade_market_index.market_config_.find(market_id);
  if (market_config_iter == current_group->trade_market_index.market_config_.end()) {
    return 0;
  }
  const auto& market_config = market_config_iter->second;

  int64_t price = 0;
  if (!auction) {
    // 同质化
    if (market_config.valid_price_vec_.empty()) {
      return 0;
    }

    auto iter =
        std::lower_bound(market_config.valid_price_vec_.begin(), market_config.valid_price_vec_.end(), standard_price);
    if (iter == market_config.valid_price_vec_.end()) {
      --iter;
    }
    int32_t total_size = static_cast<int32_t>(market_config.valid_price_vec_.size());
    int32_t index = static_cast<int32_t>(iter - market_config.valid_price_vec_.begin());
    int32_t price_index = index + price_level;
    if (price_index >= total_size) {
      price_index = total_size - 1;
    } else if (price_index < 0) {
      price_index = 0;
    }
    price = market_config.valid_price_vec_[static_cast<size_t>(price_index)];
  } else {
    // 拍卖
    price = static_cast<int32_t>(static_cast<int64_t>(price_level) * standard_price / 100);
  }

  auto item_row = current_group->ExcelTradeCommodity.get_by_id_market_id(product_id, market_id);
  if (item_row == nullptr) {
    return 0;
  }
  auto market_row = current_group->ExcelTradeMarket.get_by_id(market_id);
  if (market_row == nullptr) {
    return 0;
  }

  int64_t upper_limit = item_row->price_upper_limit();
  int64_t lower_limit = item_row->price_lower_limit();

  int64_t upper_price = (standard_price * upper_limit) / 10;
  int64_t lower_price = (standard_price * lower_limit) / 10;

  int64_t tmp = 0;

  tmp = upper_price % 10;
  upper_price /= 10;
  if (tmp >= 5) {
    ++upper_price;
  }

  tmp = lower_price % 10;
  lower_price /= 10;
  if (tmp >= 5) {
    ++lower_price;
  }

  if (upper_price <= 0) {
    upper_price = 1;
  }
  if (lower_price <= 0) {
    lower_price = 1;
  }

  if (price <= upper_price && price >= lower_price) {
    return price;
  }

  // 超过上下限
  if (auction) {
    if (price > upper_price) {
      return static_cast<int32_t>(upper_price);
    }
    return static_cast<int32_t>(lower_price);
  }

  // 同质化 找到能出价的价格
  if (price > upper_price) {
    // 找最高的
    auto iter =
        std::upper_bound(market_config.valid_price_vec_.begin(), market_config.valid_price_vec_.end(), upper_price);
    if (iter != market_config.valid_price_vec_.begin()) {
      --iter;
    }
    return *iter;
  }

  // 找最低的
  auto iter =
      std::lower_bound(market_config.valid_price_vec_.begin(), market_config.valid_price_vec_.end(), lower_price);
  if (iter == market_config.valid_price_vec_.end()) {
    --iter;
  }
  return *iter;
}

}  // namespace excel
