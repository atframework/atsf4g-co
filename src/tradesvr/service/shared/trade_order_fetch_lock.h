// Copyright 2026 atframework

#pragma once

#include <cstdint>

namespace trade_matchmaking {
// 对应 trade_order_fetch_lock_data.lock_type，订单服按预购买单类型在分页前排除一口价单。
enum class lock_type : uint32_t { quick_sales = 1, preorder_sales = 2, preorder_purchase = 3 };
}  // namespace trade_matchmaking
