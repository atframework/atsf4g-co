// Copyright 2026 atframework

#pragma once

#include <transaction_client_handle.h>

#include <unordered_map>

#include "data/matchmaking_orders.h"

namespace trade_matchmaking {
using order_transaction_client_handle = atfw::distributed_system::transaction_client_handle;
using transaction_client = atfw::util::memory::strong_rc_ptr<order_transaction_client_handle>;
using order_details = std::unordered_map<int64_t, const atfw::trade::DTradeOrderTicketDetail*>;

uint64_t get_order_server_id(int32_t area, int32_t slot, int32_t type);
transaction_client create_transaction_client();

rpc::result_code_type matchmaking_single_main_order_transaction(rpc::context& ctx,
                                                                order_transaction_client_handle& client,
                                                                const matched_order& match,
                                                                const order_details& details, int32_t currency,
                                                                duration timeout, duration sales_timeout,
                                                                time_point fetch_deadline, bool& decision_unknown);
}  // namespace trade_matchmaking
