// Copyright 2026 atframework
//

#pragma once

#include <BattleUtility/BattleUtilityConfig.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/common/com.struct.item.common.pb.h>
#include <protocol/config/com.struct.trade.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/excel_type_trait_setting.h>

namespace excel {
struct config_group_t;
}

PROJECT_NAMESPACE_BEGIN

namespace battle_utility {
namespace trade {

BATTLE_UTILITY_API bool check_commodity_item_require(
    const ::excel::excel_config_type_traits::shared_ptr<::excel::config_group_t>& config_group,
    const PROJECT_NAMESPACE_ID::DItemInstance& item, int32_t market_id, int32_t product_id);

BATTLE_UTILITY_API ::excel::excel_config_type_traits::shared_ptr<
    const PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity>
select_commodity_by_item_require(
    const ::excel::excel_config_type_traits::shared_ptr<::excel::config_group_t>& config_group,
    const PROJECT_NAMESPACE_ID::DItemInstance& item, int32_t market_id);

BATTLE_UTILITY_API bool is_item_locked_for_trade(const PROJECT_NAMESPACE_ID::DItemInstance& item);

}  // namespace trade
}  // namespace battle_utility

PROJECT_NAMESPACE_END
