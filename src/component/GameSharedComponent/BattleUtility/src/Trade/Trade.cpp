// Copyright 2026 atframework

#include "Trade/Trade.h"

#include <config/compiler_features.h>

#include <config/excel/config_easy_api.h>
#include <config/excel/config_manager.h>

#include <vector>

PROJECT_NAMESPACE_BEGIN

namespace battle_utility {
namespace trade {

namespace {

using commodity_ptr_type =
    ::excel::excel_config_type_traits::shared_ptr<const PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity>;

::excel::excel_config_type_traits::shared_ptr<const std::vector<
    ::excel::excel_config_type_traits::shared_ptr<const PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity>>>
find_commodity_rows(const ::excel::excel_config_type_traits::shared_ptr<::excel::config_group_t> &config_group,
                    int32_t market_id, int32_t item_type_id) {
  if (nullptr == config_group || item_type_id <= 0 || market_id == 0) {
    return nullptr;
  }

  return ::excel::get_ExcelTradeCommodity_by_market_id_item_id(config_group, market_id, item_type_id);
}

}  // namespace

BATTLE_UTILITY_API bool is_item_locked_for_trade(const PROJECT_NAMESPACE_ID::DItemInstance &item) {
  return item.item_data().lock_type() != PROJECT_NAMESPACE_ID::EN_ITEM_LOCK_TYPE_NORMAL;
}

BATTLE_UTILITY_API bool check_commodity_item_require(
    const ::excel::excel_config_type_traits::shared_ptr<::excel::config_group_t> &config_group,
    const PROJECT_NAMESPACE_ID::DItemInstance &item, int32_t market_id, int32_t product_id) {
  if (nullptr == config_group) {
    return false;
  }

  if (is_item_locked_for_trade(item)) {
    return false;
  }

  // 指定的商品必须真实存在于该市场
  auto product_row = ::excel::get_ExcelTradeCommodity_by_id_market_id(config_group, product_id, market_id);
  if (nullptr == product_row) {
    return false;
  }

  // 该道具类型在本市场必须至少有一条商品配置，否则说明这件道具不参与该市场的交易
  auto rows = find_commodity_rows(config_group, market_id, item.item_basic().type_id());
  if (nullptr == rows || rows->empty()) {
    return false;
  }

  return true;
}

BATTLE_UTILITY_API commodity_ptr_type select_commodity_by_item_require(
    const ::excel::excel_config_type_traits::shared_ptr<::excel::config_group_t> &config_group,
    const PROJECT_NAMESPACE_ID::DItemInstance &item, int32_t market_id) {
  if (nullptr == config_group) {
    return nullptr;
  }

  if (is_item_locked_for_trade(item)) {
    return nullptr;
  }

  auto rows = find_commodity_rows(config_group, market_id, item.item_basic().type_id());
  if (nullptr == rows || rows->empty()) {
    return nullptr;
  }

  return rows->front();
}

}  // namespace trade
}  // namespace battle_utility

PROJECT_NAMESPACE_END
