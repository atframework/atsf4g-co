// Copyright 2026 atframework

#include "trade/trade_rpc.h"

#include <config/compiler_features.h>
#include <log/log_wrapper.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.const.pb.h>
#include <protocol/pbdesc/svr.local.table.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/logic_config.h>

#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/db/uuid.h>
#include <rpc/rpc_shared_message.h>
#include <rpc/rpc_utils.h>

#include <utility/protobuf_mini_dumper.h>

namespace rpc {
namespace trade_common_api {

TRADE_SDK_COMMON_API rpc::result_code_type save_trade_detail_to_db(
    rpc::context &ctx, const atframework::trade::DTradeOrderTicketDetail &ticket) {
  rpc::shared_message<PROJECT_NAMESPACE_ID::table_trade_order_ticket_detail> data{ctx};
  data->set_deployment_environment(logic_config::me()->get_deployment_environment_name().data(),
                                   logic_config::me()->get_deployment_environment_name().size());
  data->set_area_code(ticket.meta().trade_product_key().area_code());
  data->set_trade_order_tick_id(ticket.meta().trade_order_ticket_id());

  // ---- 不可变部分 ----
  auto &stable = *data->mutable_order_detail_stable();
  auto &order_ticket_data_immutable = *stable.mutable_order_ticket_data_immutable();
  protobuf_copy_message(*order_ticket_data_immutable.mutable_item_data(), ticket.item_data());
  protobuf_copy_message(*order_ticket_data_immutable.mutable_label(), ticket.label());
  protobuf_copy_message(*order_ticket_data_immutable.mutable_custom_index_type(), ticket.custom_index_type());
  protobuf_copy_message(*order_ticket_data_immutable.mutable_publisher(), ticket.publisher());

  // ---- 可变部分 ----
  auto &unstable = *data->mutable_order_detail_unstable();
  auto &order_ticket_data_mutable = *unstable.mutable_order_ticket_data_mutable();
  protobuf_copy_message(*order_ticket_data_mutable.mutable_meta(), ticket.meta());
  order_ticket_data_mutable.set_auction_confirmation_key(ticket.auction_confirmation_key());
  order_ticket_data_mutable.set_data_version(ticket.data_version());
  // 新协议把 confirmation 从单值改成 map<int64, DTradeConfirmation>，整表赋值即可
  *order_ticket_data_mutable.mutable_confirmation() = ticket.confirmation();
  protobuf_copy_message(*order_ticket_data_mutable.mutable_product_profile(), ticket.product_profile());
  protobuf_copy_message(*order_ticket_data_mutable.mutable_publisher_client_profile(),
                        ticket.publisher_client_profile());
  protobuf_copy_message(*order_ticket_data_mutable.mutable_other_client_profile(), ticket.other_client_profile());

  uint64_t version = 0;
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::insert(ctx, data, &version)));
}

TRADE_SDK_COMMON_API rpc::rpc_result<int64_t> alloc_ticket_id(rpc::context &ctx) {
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
      rpc::db::uuid::generate_global_unique_id(ctx, PROJECT_NAMESPACE_ID::EN_GLOBAL_UUID_MAT_TRADE_ORDER)));
}

}  // namespace trade_common_api
}  // namespace rpc
