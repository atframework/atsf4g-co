// Copyright 2026 atframework

#pragma once

#include <config/server_frame_build_feature.h>

#include <gsl/select-gsl.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/com.struct.trade.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <cstdint>
#include <memory>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "config/excel_type_trait_setting.h"

PROJECT_NAMESPACE_BEGIN
namespace config {
class ExcelTradeCommodity;
}
PROJECT_NAMESPACE_END

namespace excel {
struct SERVER_FRAME_CONFIG_HEAD_ONLY valid_price_segment {
  int64_t min_price = 0;
  int64_t max_price = 0;
  int64_t step = 0;

  bool operator==(const valid_price_segment& other) const {
    return min_price == other.min_price && max_price == other.max_price && step == other.step;
  }
};

struct SERVER_FRAME_CONFIG_HEAD_ONLY valid_price_range {
  int64_t low;
  int64_t high;
};

struct SERVER_FRAME_CONFIG_HEAD_ONLY valid_price_rules {
  std::vector<valid_price_segment> segments;
  bool has_overlap = false;

  bool empty() const { return segments.empty(); }
  auto size() const { return segments.size(); }
};

using valid_price_rules_ptr = std::shared_ptr<const valid_price_rules>;
using valid_price_cache = std::unordered_map<int32_t, valid_price_rules_ptr>;
}  // namespace excel

using trade_amount_coefficient_config_t = std::vector<std::pair<int64_t, int32_t>>;
using product_sharing_market_config_t = std::unordered_map<int32_t, std::vector<int32_t>>;
struct SERVER_FRAME_CONFIG_HEAD_ONLY trade_market_index_t {
  bool initialized_ = false;
  excel::valid_price_cache market_config_;
  std::unordered_map<int32_t, trade_amount_coefficient_config_t> trade_amount_coefficient_config_;
  std::unordered_map<int32_t, std::set<int32_t>> calculate_pool_sharing_market_config_;
  std::unordered_map<int32_t, product_sharing_market_config_t> calculate_pool_product_config_;
  std::unordered_map<int32_t, std::vector<int32_t>> product_ids_by_calculate_pool_id_config_;
};

namespace excel {
struct config_group_t;

EXCEL_CONFIG_LOADER_API void setup_trade_market_index(config_group_t& group);

EXCEL_CONFIG_LOADER_API valid_price_rules make_valid_price_rules(std::vector<valid_price_segment> rows);

// 只索引配置行，查询未命中时返回 {0, 0}。
EXCEL_CONFIG_LOADER_API valid_price_range find_valid_price_range(const valid_price_rules& rules, int64_t price);
EXCEL_CONFIG_LOADER_API valid_price_range find_valid_price_range(int32_t market_id, int64_t price);

// 服务持有用过的市场索引，重载时仅返回档位配置实际变化的市场。
EXCEL_CONFIG_LOADER_API const valid_price_rules& get_valid_price_rules(valid_price_cache& cache, int32_t market_id);
EXCEL_CONFIG_LOADER_API std::unordered_set<int32_t> reload_valid_price_rules(valid_price_cache& cache);

EXCEL_CONFIG_LOADER_API bool trade_market_index_sales_is_valid_price(int32_t market_id, int32_t product_id,
                                                                     int64_t current_standard_price,
                                                                     int64_t input_price, bool auction,
                                                                     int64_t& current_min_price,
                                                                     int64_t& current_max_price);

EXCEL_CONFIG_LOADER_API int32_t trade_market_index_get_trade_amount_coefficient(int32_t coefficient_group,
                                                                                int64_t trade_number);

EXCEL_CONFIG_LOADER_API int32_t trade_market_index_random_sell_delay(int32_t sell_delay_id, int32_t hour);

EXCEL_CONFIG_LOADER_API const product_sharing_market_config_t* get_trade_product_sharing_makert_by_calculate_pool_id(
    int32_t calculate_pool_id);

EXCEL_CONFIG_LOADER_API const std::vector<int32_t>* get_trade_product_id_by_calculate_pool_id(
    int32_t calculate_pool_id);

EXCEL_CONFIG_LOADER_API const std::vector<int32_t>*
get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(int32_t calculate_pool_id, int32_t product_id);

EXCEL_CONFIG_LOADER_API ::excel::excel_config_type_traits::shared_ptr<
    const ::PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity>
get_trade_product_cfg_by_calculate_pool_id_and_product_id(int32_t calculate_pool_id, int32_t product_id);

}  // namespace excel
