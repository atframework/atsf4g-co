// Copyright 2026 atframework
//

#pragma once

#include <config/compile_optimize.h>
#include <config/server_frame_build_feature.h>
#include <std/explicit_declare.h>

#include <rpc/rpc_common_types.h>

#include <stdint.h>

namespace rpc {
class context;
}

namespace atframework {
namespace trade {
class DTradeOrderTicketDetail;
}  // namespace trade
}  // namespace atframework

namespace rpc {
namespace trade_common_api {

EXPLICIT_NODISCARD_ATTR TRADE_SDK_COMMON_API rpc::result_code_type save_trade_detail_to_db(
    rpc::context &ctx, const atframework::trade::DTradeOrderTicketDetail &ticket);

EXPLICIT_NODISCARD_ATTR TRADE_SDK_COMMON_API rpc_result<int64_t> alloc_ticket_id(rpc::context &ctx);

}  // namespace trade_common_api
}  // namespace rpc
