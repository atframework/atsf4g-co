// Copyright 2026 atframework
//

#include "logic/trade/user_trade_manager.h"

#include <common/string_oprs.h>
#include <log/log_wrapper.h>
#include <time/time_utility.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/lobbysvr_config.pb.h>
#include <protocol/pbdesc/trade_search_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/excel_config_const_index.h>

#include <Trade/Trade.h>
#include <logic/item/user_item_manager.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_context.h>
#include <rpc/trade/search.h>
#include <trade/sharding.h>
#include <trade/trade_rpc.h>

#include <algorithm>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "config/server_frame_build_feature.h"
#include "data/user.h"
#include "logic/trade/global_trade_cache_manager.h"

namespace {
// 构造仅含类型与数量的道具基础信息（交易行货币、成本等虚拟道具）
inline void fill_item_basic(PROJECT_NAMESPACE_ID::DItemBasic& out, int32_t type_id, int64_t count) {
  out.set_type_id(type_id);
  out.set_count(count);
}

inline void fill_item_basic(PROJECT_NAMESPACE_ID::DItemInstance& out, int32_t type_id, int64_t count) {
  out.mutable_item_basic()->set_type_id(type_id);
  out.mutable_item_basic()->set_count(count);
}

// 商品标签：大类取道具模板的 EnItemType，稀有度由后续业务补充
inline bool create_ticket_label(const PROJECT_NAMESPACE_ID::DItemInstance& item,
                                atframework::trade::DTradeOrderTicketLabel& out) {
  auto item_type_option = ItemAlgorithmTypeOption::GetItemType(item.item_basic().type_id());
  if (nullptr == item_type_option) {
    return false;
  }

  out.Clear();
  out.set_major_index_type(static_cast<int32_t>(item_type_option->item_type));
  out.set_minor_index_type(0);
  return true;
}

// 多个道具基础信息是否可以在不触发堆叠上限的前提下合并为一单：
// 需要唯一 GUID 的道具不可合并，类型或数量不同也不可合并
inline bool is_item_able_logic_merge(
    const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>& items) {
  if (items.size() <= 1) {
    return true;
  }
  for (int32_t i = 1; i < items.size(); ++i) {
    if (ItemAlgorithmTypeOption::IsNeedGuid(items[i].type_id())) {
      return false;
    }
    if (items[i].type_id() != items[0].type_id() || items[i].count() != items[0].count()) {
      return false;
    }
  }
  return true;
}
}  // namespace

rpc::result_code_type user_trade_manager::trade_product_price_basic_info(
    rpc::context& ctx, const atframework::trade::CSTradeProductPriceBasicInfoReq& req,
    atframework::trade::SCTradeProductPriceBasicInfoRsp& rsp) {
  rsp.set_order_type(req.order_type());
  auto ret = RPC_AWAIT_CODE_RESULT(global_trade_cache_manager::me()->fetch_basic_index_info(
      ctx, req.order_type(), req.trade_product_key(), *rsp.mutable_info()));
  if (ret == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY) {
    FWLOGDEBUG("trade index slot is not ready");
  } else if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("user trade_product_price_basic_info failed, errcode {}({})", ret,
               protobuf_mini_dumper_get_error_msg(ret));
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_product_price_info(
    rpc::context& ctx, const atframework::trade::CSTradeProductPriceInfoReq& req,
    atframework::trade::SCTradeProductPriceInfoRsp& rsp) {
  rsp.set_order_type(req.order_type());
  auto ret = RPC_AWAIT_CODE_RESULT(global_trade_cache_manager::me()->fetch_index_info(
      ctx, req.order_type(), req.trade_product_key(), *rsp.mutable_info()));
  if (ret == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY) {
    FWLOGDEBUG("trade index slot is not ready");
  } else if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("user trade_product_price_info failed, errcode {}({})", ret, protobuf_mini_dumper_get_error_msg(ret));
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_product_percentage_info(
    rpc::context& ctx, const atframework::trade::CSTradeProductPermilleInfoReq& req,
    atframework::trade::SCTradeProductPermilleInfoRsp& rsp) {
  auto ret = RPC_AWAIT_CODE_RESULT(
      global_trade_cache_manager::me()->fetch_permille_info(ctx, req.trade_product_key(), *rsp.mutable_info()));
  if (ret == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY) {
    FWLOGDEBUG("trade index slot is not ready");
  } else if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("user trade_product_price_percentage_info failed, errcode {}({})", ret,
               protobuf_mini_dumper_get_error_msg(ret));
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_purchase_order_publish(
    rpc::context& ctx, const atframework::trade::CSTradePurchaseOrderPublishReq& req,
    atframework::trade::SCTradePurchaseOrderPublishRsp& rsp) {
  // 检查 product 是否合法
  const auto& trade_product_key = req.trade_product_key();
  int32_t market_id = trade_product_key.trade_market_id();
  int32_t product_id = trade_product_key.trade_product_id();
  int32_t count = req.count();
  int32_t price = req.price();
  bool is_fixed = req.is_fixed();
  int32_t ret = 0;

  if (count <= 0 || price <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
  }

  auto commodity_row = excel::get_ExcelTradeCommodity_by_id_market_id(product_id, market_id);
  if (commodity_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE);
  }

  ret = check_order_publish(trade_product_key, price, *commodity_row);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  auto market_row = excel::get_ExcelTradeMarket_by_id(market_id);
  if (market_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE);
  }

  do {
    if (market_row->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH);
    }
    bool find = false;
    if (is_fixed) {
      for (const auto& type : market_row->ticket_type()) {
        if (type == PROJECT_NAMESPACE_ID::config::EN_TRADE_TICKET_TYPE_FIXED) {
          find = true;
          break;
        }
      }
    } else {
      for (const auto& type : market_row->ticket_type()) {
        if (type == PROJECT_NAMESPACE_ID::config::EN_TRADE_TICKET_TYPE_PURCHASE) {
          find = true;
          break;
        }
      }
    }
    if (!find) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH);
    }
  } while (false);

  auto valid_time_row = excel::get_ExcelTradeValidTime_by_id(commodity_row->order_valid_time());
  if (valid_time_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_VAILD_TIME_NOT_FOUND_IN_TABLE);
  }

  int32_t currency_type = market_row->currency_type();

  if (commodity_row->purchase_count_limit() != 0 && count > commodity_row->purchase_count_limit()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_COUNT_LIMIT);
  }

  // 检查玩家订单是否超过上限
  if (market_row->po_amount_limit() != 0 &&
      blob_data_cache_.vaild_purchase_order_count(market_id) >= market_row->po_amount_limit()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_PURCHASE_AMOUNT_LIMIT);
  }

  // 检查订单价格是否符合挂单价格限制
  if (price < market_row->valid_lower_limit()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRICE_INVAILD);
  }

  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic> origin_cost_item;
  auto origin_cost_item_ptr = origin_cost_item.Add();
  fill_item_basic(*origin_cost_item_ptr, currency_type, price);

  PROJECT_NAMESPACE_ID::DItemInstance cost_item;
  fill_item_basic(cost_item, currency_type, price);

  trade_order_publish_data publish_data;
  if (is_fixed) {
    fill_publish_data(publish_data, req.bill_no(), std::move(origin_cost_item), {}, cost_item, trade_product_key,
                      req.auto_receive_position());
  } else {
    fill_publish_data(publish_data, req.bill_no(), std::move(origin_cost_item), {}, cost_item, trade_product_key);
  }

  atframework::trade::DTradeOrderTicketDetail& detail_data = *publish_data.mutable_ticket_detail()->mutable_detail();
  atframework::trade::DTradeOrderTicketMeta& meta_data = *detail_data.mutable_meta();

  meta_data.mutable_valid_begin_timestamp()->set_seconds(util::time::time_utility::get_now());
  time_t valid_end_timestamp = 0;
  if (is_fixed) {
    valid_end_timestamp = meta_data.valid_begin_timestamp().seconds() +
                          excel::get_const_config().trade_fixed_order_vaild_time().seconds();
  } else {
    valid_end_timestamp = meta_data.valid_begin_timestamp().seconds() + valid_time_row->po_valid_time().seconds();
  }
  meta_data.mutable_valid_end_timestamp()->set_seconds(valid_end_timestamp);
  if (meta_data.valid_begin_timestamp().seconds() > valid_end_timestamp) {
    meta_data.mutable_valid_begin_timestamp()->set_seconds(valid_end_timestamp);
  }

  // order
  atframework::trade::DTradePurchaseOrderMeta& purchase_order = *meta_data.mutable_purchase_order();
  purchase_order.set_origin_item_count(count);
  purchase_order.set_left_item_count(count);
  purchase_order.set_current_unit_price(price / count);
  purchase_order.set_left_price(price);
  purchase_order.set_origin_price(price);
  purchase_order.set_is_fixed(is_fixed);
  ret = atframework::trade_api::make_sharding_slots(meta_data);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  // 创建订单ID
  int64_t trade_order_ticket_id = RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::alloc_ticket_id(ctx));
  if (trade_order_ticket_id <= 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] alloc_ticket_id ret:{}", trade_order_ticket_id);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ALLOC_ID_FAILED);
  }
  meta_data.set_trade_order_ticket_id(trade_order_ticket_id);

  ret = RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::save_trade_detail_to_db(ctx, detail_data));
  if (ret != 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] save_trade_detail_to_db ret:{}", ret);
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SAVE_TICKET_FAILED);
  }

  // 检查玩家订单是否超过上限
  if (market_row->po_amount_limit() != 0 &&
      blob_data_cache_.vaild_purchase_order_count(market_id) >= market_row->po_amount_limit()) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_PURCHASE_AMOUNT_LIMIT);
  }

  // 检查玩家消耗物品是否足够
  auto has_ret = has_order_item(ctx, publish_data);
  if (has_ret.get_check_result().error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(has_ret.get_check_result().error_code);
  }

  // 扣除玩家物品
  ret = sub_order_item(ctx, std::move(has_ret));
  if (ret != 0) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(ret);
  }

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserPublishPurchaseOrder");

  clear_publish_order_data(publish_data);
  auto ticket_ptr = publish_order_update_cache(ctx, std::move(publish_data));
  if (ticket_ptr == nullptr) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM);
  }

  rsp.set_trade_order_ticket_id(trade_order_ticket_id);
  rsp.set_is_fixed(is_fixed);

  // 部分保存
  if (!commodity_row->force_save_db()) {
    ret = RPC_AWAIT_CODE_RESULT(save_trade_to_db(ctx));
  } else {
    ret = RPC_AWAIT_CODE_RESULT(save_player_to_db(ctx));
  }
  if (ret != 0) {
    ticket_ptr->mark_heartbeat_retry(owner_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_DB_SAVE_FAILED_OP_FAILED);
  }

  // publish_purchase_order
  int32_t res = 0;
  ret = RPC_AWAIT_CODE_RESULT(publish_purchase_order(ctx, ticket_ptr->meta(), res));
  if (ret != 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] publish_purchase_order ret:{}", ret);
    ticket_ptr->mark_heartbeat_retry_slow(owner_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_SYSTEM_BUSY);
  }
  ret = res;
  if (ret != 0) {
    ticket_ptr->mark_heartbeat_retry(owner_);
    RPC_RETURN_CODE(ret);
  }

  // 一口价成功创建买单后，向MatchMaking发起rpc请求，通知其直接进行一口价撮合
  // 买单，进行立即撮合，包括一口价和普通买单
  {
    int32_t tmp_ret = RPC_AWAIT_CODE_RESULT(
        publish_fixed_purchase_order(ctx, meta_data, is_fixed, res, *rsp.mutable_matchmaking_info()));
    if (is_fixed) {
      // 一口价
      if (tmp_ret != 0) {
        FCTXLOGERROR(*owner_, "[TRADE_MARKET] publish_fixed_purchase_order ret:{}", tmp_ret);
        ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_INTERAL_ERROR;
      } else {
        rsp.set_result_code(res);
      }
    } else {
      // 非一口价
      if (tmp_ret != 0) {
        FCTXLOGERROR(*owner_, "[TRADE_MARKET] publish_fixed_purchase_order ret:{}", tmp_ret);
      }
    }
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_sales_order_publish(
    rpc::context& ctx, const atframework::trade::CSTradeSalesOrderPublishReq& req,
    atframework::trade::SCTradeSalesOrderPublishRsp& rsp) {
  // 检查 product 是否合法
  const auto& trade_product_key = req.trade_product_key();
  int32_t market_id = trade_product_key.trade_market_id();
  int32_t product_id = trade_product_key.trade_product_id();
  int32_t price = req.price();
  int32_t ret = 0;

  auto commodity_row = excel::get_ExcelTradeCommodity_by_id_market_id(product_id, market_id);
  if (commodity_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE);
  }

  ret = check_order_publish(trade_product_key, price, *commodity_row);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  if (req.item_basic().size() <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_ITEM_EMPTY);
  }

  // 合并物品
  if (!is_item_able_logic_merge(req.item_basic())) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_ITEM_INVAILD);
  }

  auto market_row = excel::get_ExcelTradeMarket_by_id(market_id);
  if (market_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE);
  }

  if (market_row->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH);
  }

  if (commodity_row->sell_delay() != 0) {
    auto sell_delay_row = excel::get_ExcelTradeSellDelay_by_id(commodity_row->sell_delay());
    if (sell_delay_row == nullptr) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SELL_DELAY_NOT_FOUND_IN_TABLE);
    }
  }

  auto valid_time_row = excel::get_ExcelTradeValidTime_by_id(commodity_row->order_valid_time());
  if (valid_time_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_VAILD_TIME_NOT_FOUND_IN_TABLE);
  }

  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic> origin_cost_item;
  protobuf_copy_message(origin_cost_item, req.item_basic());

  auto has_result = owner_->get_user_item_manager().check_has(
      ctx, google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>(origin_cost_item));
  if (has_result.error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    RPC_RETURN_CODE(has_result.error_code);
  }

  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance> req_item;
  ret = get_item_data_from_basic(ctx, req.item_basic(), req_item);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  PROJECT_NAMESPACE_ID::DItemInstance merged_item = req_item.at(0);
  merged_item.mutable_item_basic()->set_count(0);
  for (const auto& item : req_item) {
    merged_item.mutable_item_basic()->set_count(merged_item.item_basic().count() + item.item_basic().count());
  }
  int32_t sale_count = static_cast<int32_t>(merged_item.item_basic().count());

  if (sale_count <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
  }

  if (!PROJECT_NAMESPACE_ID::battle_utility::trade::check_commodity_item_require(::excel::get_current_config_group(),
                                                                                 merged_item, market_id, product_id)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_ITEM_INVAILD);
  }

  trade_order_publish_data publish_data;
  fill_publish_data(publish_data, req.bill_no(), std::move(origin_cost_item), {}, merged_item, trade_product_key);

  if (merged_item.item_basic().type_id() != commodity_row->item_id()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_ITEM_INVAILD);
  }

  if (commodity_row->sale_count_limit() != 0 && merged_item.item_basic().count() > commodity_row->sale_count_limit()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_COUNT_LIMIT);
  }

  // 检查玩家订单是否超过上限
  if (market_row->so_amount_limit() != 0 &&
      blob_data_cache_.vaild_sale_order_count(market_id) >= market_row->so_amount_limit()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_SALE_AMOUNT_LIMIT);
  }

  // 拉取SP
  int32_t standard_price = 0;
  ret = RPC_AWAIT_CODE_RESULT(global_trade_cache_manager::me()->fetch_standard_price(
      ctx, atframework::trade::DTradeOrderTicketMeta::kSalesOrder, trade_product_key, standard_price));
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  int64_t current_min_price = 0;
  int64_t current_max_price = 0;

  // 检查订单价格是否符合SP
  if (excel::trade_market_index_sales_is_valid_price(market_id, product_id, standard_price, price, false,
                                                     current_min_price, current_max_price) == false) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRICE_INVAILD);
  }

  atframework::trade::DTradeProductProfile profile;
  profile.set_price_min(current_min_price);
  profile.set_price_max(current_max_price);

  atframework::trade::DTradeOrderTicketDetail& detail_data = *publish_data.mutable_ticket_detail()->mutable_detail();
  if (!create_ticket_label(detail_data.item_data(), *detail_data.mutable_label())) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_CREATE_LABEL_FAILED);
  }

  protobuf_copy_message(*detail_data.mutable_product_profile(), profile);

  // 订单生效时间
  atframework::trade::DTradeOrderTicketMeta& meta_data = *detail_data.mutable_meta();
  time_t now = util::time::time_utility::get_now();
  time_t today_begin_time = util::time::time_utility::get_day_start_time();
  int32_t random_time = 0;
  if (commodity_row->sell_delay() != 0) {
    random_time = excel::trade_market_index_random_sell_delay(
        commodity_row->sell_delay(),
        static_cast<int32_t>((now - today_begin_time) / util::time::time_utility::HOUR_SECONDS));
    if (random_time < 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_RANDOM_TIME_FAILED);
    }
  }

  meta_data.mutable_valid_begin_timestamp()->set_seconds(now + random_time);
  time_t valid_end_timestamp = now + valid_time_row->so_valid_time().seconds();
  meta_data.mutable_valid_end_timestamp()->set_seconds(valid_end_timestamp);
  if (meta_data.valid_begin_timestamp().seconds() > valid_end_timestamp) {
    meta_data.mutable_valid_begin_timestamp()->set_seconds(valid_end_timestamp);
  }

  // order
  atframework::trade::DTradeSalesOrderMeta& sales_order = *meta_data.mutable_sales_order();
  sales_order.set_origin_item_count(merged_item.item_basic().count());
  sales_order.set_left_item_count(merged_item.item_basic().count());
  sales_order.set_unit_price(price);
  sales_order.set_unit_count(1);
  ret = atframework::trade_api::make_sharding_slots(meta_data);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  // 创建订单ID
  int64_t trade_order_ticket_id = RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::alloc_ticket_id(ctx));
  if (trade_order_ticket_id <= 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] alloc_ticket_id ret:{}", trade_order_ticket_id);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ALLOC_ID_FAILED);
  }
  meta_data.set_trade_order_ticket_id(trade_order_ticket_id);

  ret = RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::save_trade_detail_to_db(ctx, detail_data));
  if (ret != 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] save_trade_detail_to_db ret:{}", ret);
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SAVE_TICKET_FAILED);
  }

  // 检查玩家订单是否超过上限
  if (market_row->so_amount_limit() != 0 &&
      blob_data_cache_.vaild_sale_order_count(market_id) >= market_row->so_amount_limit()) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_SALE_AMOUNT_LIMIT);
  }

  // 检查玩家消耗物品是否足够
  auto has_ret = has_order_item(ctx, publish_data);
  if (has_ret.get_check_result().error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(has_ret.get_check_result().error_code);
  }

  // 扣除玩家物品
  ret = sub_order_item(ctx, std::move(has_ret));
  if (ret != 0) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(ret);
  }

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserPublishSaleOrder");

  clear_publish_order_data(publish_data);
  auto ticket_ptr = publish_order_update_cache(ctx, std::move(publish_data));
  if (ticket_ptr == nullptr) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM);
  }

  // 部分保存
  if (!commodity_row->force_save_db()) {
    ret = RPC_AWAIT_CODE_RESULT(save_trade_to_db(ctx));
  } else {
    ret = RPC_AWAIT_CODE_RESULT(save_player_to_db(ctx));
  }
  if (ret != 0) {
    ticket_ptr->mark_heartbeat_retry(owner_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_DB_SAVE_FAILED_OP_FAILED);
  }

  // publish_sales_order
  int32_t res = 0;
  ret = RPC_AWAIT_CODE_RESULT(publish_sales_order(ctx, ticket_ptr->meta(), res));
  if (ret != 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] publish_sales_order ret:{}", ret);
    ticket_ptr->mark_heartbeat_retry_slow(owner_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_SYSTEM_BUSY);
  }
  ret = res;
  if (ret != 0) {
    ticket_ptr->mark_heartbeat_retry(owner_);
    RPC_RETURN_CODE(ret);
  }

  rsp.set_trade_order_ticket_id(trade_order_ticket_id);

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_order_cancel(rpc::context& ctx,
                                                             const atframework::trade::CSTradeOrderCancelReq& req,
                                                             atframework::trade::SCTradeOrderCancelRsp&) {
  int64_t trade_order_ticket_id = req.trade_order_ticket_id();
  int32_t ret = 0;

  if (!blob_data_cache_.login_init_confirm_data_check()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_INIT);
  }

  // 检查玩家是否存在该订单
  auto ticket_ptr = blob_data_cache_.fetch_order_without_dirty(trade_order_ticket_id);
  if (ticket_ptr == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_CACHE_NOT_FOUND);
  }

  // 检查订单状态是否为 Finish 以外状态
  if (ticket_ptr->meta().ticket_state() >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED);
  }

  // 检查是否为拍卖单
  if (ticket_ptr->meta().has_auction_order() &&
      ticket_ptr->meta().auction_order().bid_order_meta().bid_trade_order_ticket_id() != 0) {
    // 且有人竞拍了
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_UNABLE_TO_CANCEL);
  }

  // 发送
  int32_t res = 0;
  ret = RPC_AWAIT_CODE_RESULT(cancel_order(ctx, ticket_ptr->meta(), res));
  switch (ret) {
    case PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED: {
      ticket_ptr->mark_heartbeat_retry(owner_);
      RPC_RETURN_CODE(ret);
    }
    default:
      break;
  }

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserOrderCancel");

  if (ret != 0) {
    if (ret == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND) {
      // NOT FOUND 流程 伪造 event
      FCTXLOGWARNING(*owner_, "[TRADE_MARKET] cancel_order ret:{}", ret);
      blob_data_cache_.ticket_not_found(ctx, ticket_ptr->meta().trade_order_ticket_id());
      RPC_RETURN_CODE(0);
    } else {
      FCTXLOGERROR(*owner_, "[TRADE_MARKET] cancel_order ret:{}", ret);
      ticket_ptr->mark_heartbeat_retry(owner_);
      if (ret > PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM) {
        RPC_RETURN_CODE(ret);
      } else {
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
      }
    }
  }
  ret = res;
  if (ret != 0) {
    ticket_ptr->mark_heartbeat_retry(owner_);
    RPC_RETURN_CODE(ret);
  }
  // 认为取消成功 计入下架惩罚计数
  inc_trade_op_lock_cnt();
  RPC_RETURN_CODE(0);
}

rpc::result_code_type user_trade_manager::trade_order_delete(rpc::context&,
                                                             const atframework::trade::CSTradeOrderDeleteReq& req,
                                                             atframework::trade::SCTradeOrderDeleteRsp&) {
  if (!blob_data_cache_.login_init_confirm_data_check()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_INIT);
  }

  int32_t ret = 0;
  for (int64_t trade_order_ticket_id : req.trade_order_ticket_id()) {
    int32_t res = blob_data_cache_.ticket_delete(trade_order_ticket_id);
    if (res != 0) {
      ret = res;
    }
  }
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_order_history(rpc::context&,
                                                              const atframework::trade::CSTradeOrderHistoryReq& req,
                                                              atframework::trade::SCTradeOrderHistoryRsp& rsp) {
  blob_data_cache_.fetch_orders(req.market_id(), *rsp.mutable_meta_confirmation());
  rsp.set_market_id(req.market_id());
  RPC_RETURN_CODE(0);
}

rpc::result_code_type user_trade_manager::trade_receive_confirmation_product(
    rpc::context& ctx, const atframework::trade::CSTradeReceiveConfirmationProductReq& req,
    atframework::trade::SCTradeReceiveConfirmationProductRsp&) {
  for (const auto& receive_confirmation_product : req.receive_confirmation_product()) {
    int32_t ret = blob_data_cache_.receive_confirmation_product(ctx, receive_confirmation_product);
    if (ret != 0) {
      RPC_RETURN_CODE(ret);
    }
  }
  RPC_RETURN_CODE(0);
}

rpc::result_code_type user_trade_manager::trade_bid_order_publish(
    rpc::context& ctx, const atframework::trade::CSTradeBidOrderPublishReq& req,
    atframework::trade::SCTradeBidOrderPublishRsp& rsp, bool recover) {
  // 检查 product 是否合法
  const auto& auction_ticket_key = req.auction_ticket_key();
  const auto& trade_product_key = auction_ticket_key.trade_product_key();
  int64_t auction_ticket_order_id = auction_ticket_key.trade_order_ticket_id();
  int32_t product_id = trade_product_key.trade_product_id();
  int32_t market_id = trade_product_key.trade_market_id();
  int32_t slot_id = auction_ticket_key.slot_id();
  int32_t price = req.price();
  int32_t ret = 0;

  ret = is_real_people();
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  auto commodity_row = excel::get_ExcelTradeCommodity_by_id_market_id(product_id, market_id);
  if (commodity_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE);
  }

  ret = check_order_publish(trade_product_key, price, *commodity_row);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  auto market_row = excel::get_ExcelTradeMarket_by_id(market_id);
  if (market_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE);
  }

  if (market_row->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH);
  }

  if (blob_data_cache_.has_ticket_order(auction_ticket_order_id)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_AUCTION_BID_SELF);
  }

  // 存在订单判断及尝试修复
  size_t map_order_size = blob_data_cache_.fetch_map_order_size(auction_ticket_order_id);
  if (map_order_size > 1) {
    // 尝试删除
    std::set<int64_t> ids = blob_data_cache_.fetch_all_map_order_without_dirty(auction_ticket_order_id);
    for (int64_t id : ids) {
      blob_data_cache_.ticket_delete(id);
      map_order_size = blob_data_cache_.fetch_map_order_size(auction_ticket_order_id);
      if (map_order_size <= 1) {
        break;
      }
    }
    map_order_size = blob_data_cache_.fetch_map_order_size(auction_ticket_order_id);
    if (map_order_size > 1) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_AUCTION_ALREADY_BID);
    }
  }

  user_trade_ticket_blob_ptr_t other_detail =
      blob_data_cache_.fetch_first_map_order_without_dirty(auction_ticket_order_id);
  if (other_detail &&
      other_detail->meta().ticket_state() < atframework::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_AUCTION_ALREADY_BID);
  }

  FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] Auction Order:{} Check Order Limit Count:{} Has_Other:{}",
               auction_ticket_order_id, blob_data_cache_.vaild_purchase_order_count(market_id),
               other_detail != nullptr);
  // 检查玩家订单是否超过上限
  // 不存在订单 或者 订单已失效 无法顶替订单 会产生新订单 则需要判断
  if ((other_detail == nullptr || !blob_data_cache_.is_ticket_vaild(other_detail->meta().trade_order_ticket_id())) &&
      market_row->po_amount_limit() != 0 &&
      blob_data_cache_.vaild_purchase_order_count(market_id) >= market_row->po_amount_limit()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_PURCHASE_AMOUNT_LIMIT);
  }

  // 检查订单价格是否符合挂单价格限制
  if (price < market_row->valid_lower_limit()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRICE_INVAILD);
  }

  // 创建订单ID
  int64_t trade_order_ticket_id = RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::alloc_ticket_id(ctx));
  if (trade_order_ticket_id <= 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] alloc_ticket_id ret:{}", trade_order_ticket_id);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ALLOC_ID_FAILED);
  }

  map_order_size = blob_data_cache_.fetch_map_order_size(auction_ticket_order_id);
  if (map_order_size > 1 || (other_detail && other_detail->meta().ticket_state() <
                                                 atframework::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_AUCTION_ALREADY_BID);
  }

  int32_t currency_type = market_row->currency_type();

  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic> origin_cost_item;
  auto origin_cost_item_ptr = origin_cost_item.Add();
  fill_item_basic(*origin_cost_item_ptr, currency_type, price);

  PROJECT_NAMESPACE_ID::DItemInstance cost_item;
  fill_item_basic(cost_item, currency_type, price);

  trade_order_publish_data publish_data;
  fill_publish_data(publish_data, req.bill_no(), std::move(origin_cost_item), {}, cost_item, trade_product_key);

  // 检查玩家订单是否超过上限
  // 不存在订单 或者 订单已失效 无法顶替订单 会产生新订单 则需要判断
  if ((other_detail == nullptr || !blob_data_cache_.is_ticket_vaild(other_detail->meta().trade_order_ticket_id())) &&
      market_row->po_amount_limit() != 0 &&
      blob_data_cache_.vaild_purchase_order_count(market_id) >= market_row->po_amount_limit()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_PURCHASE_AMOUNT_LIMIT);
  }

  auto has_ret = has_order_item(ctx, publish_data);
  if (has_ret.get_check_result().error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    RPC_RETURN_CODE(has_ret.get_check_result().error_code);
  }

  // 扣除玩家物品
  ret = sub_order_item(ctx, std::move(has_ret));
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  other_detail = blob_data_cache_.fetch_first_map_order_without_dirty(auction_ticket_order_id);

  atframework::trade::user_trade_ticket_detail& trade_ticket_detail = *publish_data.mutable_ticket_detail();
  atframework::trade::DTradeOrderTicketMeta& meta_data = *trade_ticket_detail.mutable_detail()->mutable_meta();
  meta_data.set_slot_id(slot_id);

  // order
  atframework::trade::DTradeAuctionMeta& auction_order = *meta_data.mutable_auction_order();
  atframework::trade::DTradeBidOrderMeta& bid_order_meta = *auction_order.mutable_bid_order_meta();
  atframework::trade::DTradeAuctionOrderMeta& auction_order_meta = *auction_order.mutable_auction_order_meta();
  auction_order_meta.set_auction_trade_order_ticket_id(auction_ticket_order_id);
  if (other_detail != nullptr) {
    auction_order_meta.set_current_price(other_detail->meta().auction_order().auction_order_meta().current_price());
  }
  bid_order_meta.mutable_user_key()->set_user_id(owner_->get_user_id());
  bid_order_meta.mutable_user_key()->set_zone_id(owner_->get_zone_id());
  bid_order_meta.set_price(price);

  bid_order_meta.set_bid_trade_order_ticket_id(trade_order_ticket_id);
  meta_data.set_trade_order_ticket_id(trade_order_ticket_id);

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserPublishBidOrder");

  clear_publish_order_data(publish_data);
  auto ticket_ptr = publish_order_update_cache(ctx, std::move(publish_data));
  if (ticket_ptr == nullptr) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM);
  }

  // 部分保存
  if (!commodity_row->force_save_db()) {
    ret = RPC_AWAIT_CODE_RESULT(save_trade_to_db(ctx));
  } else {
    ret = RPC_AWAIT_CODE_RESULT(save_player_to_db(ctx));
  }
  if (ret != 0) {
    ticket_ptr->mark_heartbeat_retry(owner_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_DB_SAVE_FAILED_OP_FAILED);
  }

  // publish_bid_order
  atframework::trade::DTradeOrderTicketMeta update_meta;
  int32_t res = 0;
  ret = RPC_AWAIT_CODE_RESULT(publish_bid_order(ctx, ticket_ptr->meta(), update_meta, res));
  if (ret != 0) {
    // 置为自动删除
    blob_data_cache_.ticket_try_delete(ticket_ptr);
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] publish_bid_order ret:{}", ret);
    ticket_ptr->mark_heartbeat_retry_slow(owner_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_SYSTEM_BUSY);
  }
  protobuf_copy_message(*rsp.mutable_auction_data(), update_meta);
  user_trade_manager::clear_client_meta_data(owner_, *rsp.mutable_auction_data());

  ret = res;
  if (ret != 0) {
    if (ret == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_BID_FAILED) {
      // 抬价成功
      if (other_detail != nullptr) {
        // 有历史订单
        if (price > other_detail->meta().auction_order().bid_order_meta().price()) {
          // 出价高于之前 旧的会被失效 删除旧的
          blob_data_cache_.ticket_try_delete(other_detail);
        } else {
          // 低于等于之前 删除自己
          blob_data_cache_.ticket_try_delete(ticket_ptr);
        }
      } else {
        // 没有历史订单
        // 直接删除自己
        blob_data_cache_.ticket_try_delete(ticket_ptr);
      }
    } else {
      // 抬价失败 删除自己
      blob_data_cache_.ticket_try_delete(ticket_ptr);
    }

    // 竞价失败
    if (update_meta.trade_order_ticket_id() != 0) {
      blob_data_cache_.receive_order_update_auction_meta(ctx, auction_ticket_order_id, update_meta);
    } else {
      // 没有meta
      atframework::trade::DTradeOrderTicketEventLog event_log;
      event_log.set_event_id(-1);
      event_log.mutable_state()->set_bid_order_ticket_id(trade_order_ticket_id);
      event_log.mutable_state()->set_state(atframework::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION);
      blob_data_cache_.receive_order_update_event_log(ctx, ticket_ptr, event_log);
    }
  } else {
    // 竞价成功
    if (other_detail != nullptr) {
      // 删除旧的
      blob_data_cache_.ticket_try_delete(other_detail);
    }
  }

  rsp.set_trade_order_ticket_id(trade_order_ticket_id);
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_auction_order_publish(
    rpc::context& ctx, const atframework::trade::CSTradeAuctionOrderPublishReq& req,
    atframework::trade::SCTradeAuctionOrderPublishRsp& rsp) {
  // 检查 product 是否合法
  const auto& trade_product_key = req.trade_product_key();
  int32_t market_id = trade_product_key.trade_market_id();
  int32_t product_id = trade_product_key.trade_product_id();
  int32_t price = req.price();
  int32_t fixed_price = req.fixed_price();
  int32_t ret = 0;

  if (fixed_price != 0 && fixed_price < price) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
  }

  if (!is_trade_auction_privilege_unlock()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_AUCTION_PRIVILEGE_LOCK);
  }

  auto commodity_row = excel::get_ExcelTradeCommodity_by_id_market_id(product_id, market_id);
  if (commodity_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE);
  }

  if (req.item_basic().at(0).type_id() != commodity_row->item_id()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_ITEM_INVAILD);
  }

  if (req.item_basic().at(0).count() <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_ITEM_INVAILD);
  }

  ret = check_order_publish(trade_product_key, price, *commodity_row);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  ret = check_order_publish(trade_product_key, fixed_price, *commodity_row);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  if (!is_item_able_logic_merge(req.item_basic())) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PUBLISH_COST_ITEM_COUNT_INVALID);
  }

  if (!is_item_able_logic_merge(req.publish_cost())) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PUBLISH_COST_ITEM_COUNT_INVALID);
  }

  if (req.item_basic().size() <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_ITEM_EMPTY);
  }

  if (req.item_basic().size() > 1) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_ITEM_INVAILD);
  }

  auto market_row = excel::get_ExcelTradeMarket_by_id(market_id);
  if (market_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE);
  }

  if (market_row->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH);
  }

  auto valid_time_row = excel::get_ExcelTradeValidTime_by_id(commodity_row->order_valid_time());
  if (valid_time_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_VAILD_TIME_NOT_FOUND_IN_TABLE);
  }
  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance> req_item;
  ret = get_item_data_from_basic(ctx, req.item_basic(), req_item);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance> publish_cost_item;
  ret = get_item_data_from_basic(ctx, req.publish_cost(), publish_cost_item);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  if (!PROJECT_NAMESPACE_ID::battle_utility::trade::check_commodity_item_require(
          ::excel::get_current_config_group(), req_item.at(0), market_id, product_id)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_ITEM_INVAILD);
  }

  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic> origin_cost_item;
  protobuf_copy_message(origin_cost_item, req.item_basic());

  PROJECT_NAMESPACE_ID::DItemInstance publish_cost_item_merged;
  if (market_row->publish_cost_currency_type() != 0 && commodity_row->publish_cost() != 0) {
    // 有发布费用
    if (publish_cost_item.empty()) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PUBLISH_COST_ITEM_COUNT_INVALID);
    }
    publish_cost_item_merged = publish_cost_item.at(0);
    publish_cost_item_merged.mutable_item_basic()->set_count(0);
    for (const auto& item : publish_cost_item) {
      publish_cost_item_merged.mutable_item_basic()->set_count(publish_cost_item_merged.item_basic().count() +
                                                               item.item_basic().count());
    }

    if (publish_cost_item_merged.mutable_item_basic()->type_id() != market_row->publish_cost_currency_type()) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PUBLISH_COST_ITEM_TYPE_INVALID);
    }
    if (publish_cost_item_merged.mutable_item_basic()->count() != commodity_row->publish_cost()) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PUBLISH_COST_ITEM_COUNT_INVALID);
    }

    origin_cost_item.MergeFrom(req.publish_cost());
  }

  auto has_result = owner_->get_user_item_manager().check_has(
      ctx, google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>(origin_cost_item));
  if (has_result.error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    RPC_RETURN_CODE(has_result.error_code);
  }

  // 发布费用
  trade_order_publish_data publish_data;
  fill_publish_data(publish_data, req.bill_no(), std::move(origin_cost_item), publish_cost_item_merged, req_item.at(0),
                    trade_product_key);

  // 检查玩家订单是否超过上限
  if (market_row->so_amount_limit() != 0 &&
      blob_data_cache_.vaild_sale_order_count(market_id) >= market_row->so_amount_limit()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_SALE_AMOUNT_LIMIT);
  }

  // 拉取SP
  int32_t standard_price = 0;
  ret = RPC_AWAIT_CODE_RESULT(global_trade_cache_manager::me()->fetch_standard_price(
      ctx, atframework::trade::DTradeOrderTicketMeta::kAuctionOrder, trade_product_key, standard_price));
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  int64_t current_min_price = 0;
  int64_t current_max_price = 0;

  // 检查订单价格是否符合SP
  if (excel::trade_market_index_sales_is_valid_price(market_id, product_id, standard_price, price, true,
                                                     current_min_price, current_max_price) == false) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRICE_INVAILD);
  }
  if (fixed_price != 0) {
    if (excel::trade_market_index_sales_is_valid_price(market_id, product_id, standard_price, fixed_price, true,
                                                       current_min_price, current_max_price) == false) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRICE_INVAILD);
    }
  }

  atframework::trade::DTradeProductProfile profile;
  profile.set_price_min(current_min_price);
  profile.set_price_max(current_max_price);

  atframework::trade::DTradeOrderTicketDetail& detail_data = *publish_data.mutable_ticket_detail()->mutable_detail();
  if (!create_ticket_label(detail_data.item_data(), *detail_data.mutable_label())) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_CREATE_LABEL_FAILED);
  }

  protobuf_copy_message(*detail_data.mutable_product_profile(), profile);

  // 订单生效时间
  atframework::trade::DTradeOrderTicketMeta& meta_data = *detail_data.mutable_meta();
  time_t now = util::time::time_utility::get_now();

  meta_data.mutable_valid_begin_timestamp()->set_seconds(now);
  time_t valid_end_timestamp = meta_data.valid_begin_timestamp().seconds() + valid_time_row->so_valid_time().seconds();
  meta_data.mutable_valid_end_timestamp()->set_seconds(valid_end_timestamp);
  if (meta_data.valid_begin_timestamp().seconds() > valid_end_timestamp) {
    meta_data.mutable_valid_begin_timestamp()->set_seconds(valid_end_timestamp);
  }

  // order
  atframework::trade::DTradeAuctionMeta& auction_order = *meta_data.mutable_auction_order();
  atframework::trade::DTradeAuctionOrderMeta& auction_order_meta = *auction_order.mutable_auction_order_meta();
  auction_order_meta.mutable_user_key()->set_user_id(owner_->get_user_id());
  auction_order_meta.mutable_user_key()->set_zone_id(owner_->get_zone_id());
  auction_order_meta.set_origin_price(price);
  auction_order_meta.set_fixed_price(fixed_price);

  ret = atframework::trade_api::make_sharding_slots(meta_data);
  if (ret != 0) {
    RPC_RETURN_CODE(ret);
  }

  // 创建订单ID
  int64_t trade_order_ticket_id = RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::alloc_ticket_id(ctx));
  if (trade_order_ticket_id <= 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] alloc_ticket_id ret:{}", trade_order_ticket_id);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ALLOC_ID_FAILED);
  }
  meta_data.set_trade_order_ticket_id(trade_order_ticket_id);
  auction_order_meta.set_auction_trade_order_ticket_id(trade_order_ticket_id);

  int64_t auction_confirmation_key = RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::alloc_ticket_id(ctx));
  if (auction_confirmation_key <= 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] alloc_ticket_id ret:{}", auction_confirmation_key);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ALLOC_ID_FAILED);
  }
  detail_data.set_auction_confirmation_key(auction_confirmation_key);

  ret = RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::save_trade_detail_to_db(ctx, detail_data));
  if (ret != 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] save_trade_detail_to_db ret:{}", ret);
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SAVE_TICKET_FAILED);
  }

  // 检查玩家订单是否超过上限
  if (market_row->so_amount_limit() != 0 &&
      blob_data_cache_.vaild_sale_order_count(market_id) >= market_row->so_amount_limit()) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_SALE_AMOUNT_LIMIT);
  }

  // 检查玩家消耗物品是否足够
  auto has_ret = has_order_item(ctx, publish_data);
  if (has_ret.get_check_result().error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(has_ret.get_check_result().error_code);
  }

  // 扣除玩家物品
  ret = sub_order_item(ctx, std::move(has_ret));
  if (ret != 0) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(ret);
  }

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserPublishAuctionOrder");

  clear_publish_order_data(publish_data);
  auto ticket_ptr = publish_order_update_cache(ctx, std::move(publish_data));
  if (ticket_ptr == nullptr) {
    blob_data_cache_.append_pending_set_ttl(meta_data);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM);
  }

  // 部分保存
  if (!commodity_row->force_save_db()) {
    ret = RPC_AWAIT_CODE_RESULT(save_trade_to_db(ctx));
  } else {
    ret = RPC_AWAIT_CODE_RESULT(save_player_to_db(ctx));
  }
  if (ret != 0) {
    ticket_ptr->mark_heartbeat_retry(owner_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_DB_SAVE_FAILED_OP_FAILED);
  }

  // publish_auction_order
  int32_t res = 0;
  ret = RPC_AWAIT_CODE_RESULT(publish_auction_order(ctx, ticket_ptr->meta(), res));
  if (ret != 0) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] publish_auction_order ret:{}", ret);
    ticket_ptr->mark_heartbeat_retry_slow(owner_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SALE_SYSTEM_BUSY);
  }
  ret = res;
  if (ret != 0) {
    ticket_ptr->mark_heartbeat_retry(owner_);
    RPC_RETURN_CODE(ret);
  }

  rsp.set_trade_order_ticket_id(trade_order_ticket_id);

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_auction_fetch_order_info(
    rpc::context& ctx, const atframework::trade::CSTradeAuctionFetchOrderInfoReq& req,
    atframework::trade::SCTradeAuctionFetchOrderInfoRsp& rsp) {
  std::vector<atframework::trade::trade_order_ticket_key> ticket_keys;
  for (const auto& key : req.auction_ticket_key()) {
    auto ticket_ptr = blob_data_cache_.fetch_order_without_dirty(key.trade_order_ticket_id());
    if (ticket_ptr != nullptr) {
      // 如果是自己的发布 且已结束 直接本地取
      if (ticket_ptr->meta().ticket_state() >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
        auto& ret_data = *rsp.mutable_auction_order_info()->Add();
        // 只需要 meta 与 item_data
        protobuf_copy_message(*ret_data.mutable_order()->mutable_meta(), ticket_ptr->meta());
        protobuf_copy_message(*ret_data.mutable_order()->mutable_item_data(), ticket_ptr->detail().item_data());
        continue;
      }
    }

    atframework::trade::trade_order_ticket_key ticket_key;
    ticket_key.set_area_code(get_area_code());
    ticket_key.set_order_type(atframework::trade::DTradeOrderTicketMeta::kAuctionOrder);
    ticket_key.set_slot_id(key.slot_id());
    ticket_key.set_trade_order_ticket_id(key.trade_order_ticket_id());
    ticket_keys.push_back(ticket_key);
  }
  int32_t ret = 0;
  if (!ticket_keys.empty()) {
    rpc::context::message_holder<atframework::trade::SSTradeSearchGetOrderRsp> rpc_rsp_body{ctx};
    ret = RPC_AWAIT_CODE_RESULT(atframework::trade::get_orders(ctx, ticket_keys, *rpc_rsp_body));
    if (ret != 0 && ret != PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND) {
      ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY;
    } else {
      ret = rpc_rsp_body->result_code();
    }

    for (auto& order_info : *rpc_rsp_body->mutable_order_detail()) {
      auto& ret_data = *rsp.mutable_auction_order_info()->Add();
      // 只需要 meta 与 item_data
      protobuf_move_message(*ret_data.mutable_order()->mutable_meta(), std::move(*order_info.mutable_meta()));
      protobuf_move_message(*ret_data.mutable_order()->mutable_item_data(), std::move(*order_info.mutable_item_data()));

      if (blob_data_cache_.fetch_map_order_size(ret_data.order().meta().trade_order_ticket_id()) != 0) {
        blob_data_cache_.receive_order_update_auction_meta(ctx, ret_data.order().meta().trade_order_ticket_id(),
                                                           ret_data.order().meta());
      }

      auto ticket_ptr = blob_data_cache_.fetch_order_without_dirty(ret_data.order().meta().trade_order_ticket_id());
      if (ticket_ptr != nullptr) {
        if (ticket_ptr->meta().event_id() > ret_data.order().meta().event_id()) {
          // 如果本地新 用本地覆盖
          protobuf_copy_message(*ret_data.mutable_order()->mutable_meta(), ticket_ptr->meta());
        }
      } else {
        // 看下是不是自己的竞拍单
        ticket_ptr =
            blob_data_cache_.fetch_first_map_order_without_dirty(ret_data.order().meta().trade_order_ticket_id());
        if (ticket_ptr && ticket_ptr->meta().event_id() > ret_data.order().meta().event_id()) {
          // 如果本地新 用本地的价格
          ret_data.mutable_order()
              ->mutable_meta()
              ->mutable_auction_order()
              ->mutable_auction_order_meta()
              ->set_current_price(ret_data.order().meta().auction_order().auction_order_meta().current_price());
        }
      }
    }
  }

  for (auto& order_info : *rsp.mutable_auction_order_info()) {
    // 清除 meta 敏感数据
    user_trade_manager::clear_client_meta_data(owner_, *order_info.mutable_order()->mutable_meta());
    // 清除 item_data 敏感数据
    order_info.mutable_order()->mutable_item_data()->mutable_item_basic()->clear_guid();
    order_info.mutable_order()->mutable_item_data()->mutable_item_basic()->clear_position();
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_auction_index(rpc::context& ctx,
                                                              atframework::trade::CSTradeAuctionIndexReq& req,
                                                              atframework::trade::SCTradeAuctionIndexRsp& rsp) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  auto market_row = excel::get_ExcelTradeMarket_by_id(req.search_rule().trade_market_id());
  if (market_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE);
  }

  if (market_row->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH);
  }

  if (req.search_rule_type_id() != 0) {
    auto commodity_row =
        excel::get_ExcelTradeCommodity_by_id_market_id(req.search_rule_type_id(), req.search_rule().trade_market_id());
    if (commodity_row == nullptr) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE);
    }

    auto item_row = excel::get_ExcelItemType_by_type_id(req.search_rule_type_id());
    if (item_row == nullptr) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
    }

    req.mutable_search_rule()->set_major_index_type(item_row->major_type());
    req.mutable_search_rule()->set_minor_index_type(item_row->minor_type());
  }

  if (!PROJECT_NAMESPACE_ID::EnItemMajorType_IsValid(req.search_rule().major_index_type()) ||
      req.search_rule().major_index_type() == PROJECT_NAMESPACE_ID::EN_ITEM_MAJOR_TYPE_NONE) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
  }
  if (!PROJECT_NAMESPACE_ID::EnItemMinorType_IsValid(req.search_rule().minor_index_type())) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
  }

  search_rule_log(ctx, req.search_rule());

  rpc::context::message_holder<atframework::trade::SSTradeSearchQueryRsp> rpc_rsp_body{ctx};
  ret = RPC_AWAIT_CODE_RESULT(atframework::trade::search(
      ctx, get_area_code(), atframework::trade::DTradeOrderTicketMeta::kAuctionOrder,
      std::move(*req.mutable_search_rule()), excel::get_const_config().trade_auction_search_count(), req.sort_by(),
      *rpc_rsp_body, random_seed_));
  if (ret != 0) {
    if (ret == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT);
    } else if (ret > PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM) {
      RPC_RETURN_CODE(ret);
    }
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  for (auto& order : *rpc_rsp_body->mutable_orders()) {
    clear_client_meta_data(owner_, order);
  }
  rsp.mutable_order_ticket()->Swap(rpc_rsp_body->mutable_orders());
  rsp.set_next_page(rpc_rsp_body->query_has_more_data());
  RPC_RETURN_CODE(rpc_rsp_body->result_code());
}

rpc::result_code_type user_trade_manager::trade_auction_recommend_order_ticket(
    rpc::context& ctx, const atframework::trade::CSTradeAuctionRecommendOrderTicketReq& req,
    atframework::trade::SCTradeAuctionRecommendOrderTicketRsp& rsp) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  auto market_row = excel::get_ExcelTradeMarket_by_id(req.trade_market_id());
  if (market_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE);
  }

  if (market_row->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH);
  }

  auto trade_auction_recommend_max_count =
      logic_config::me()
          ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
          .trade()
          .trade_auction_recommend_max_count();
  if (trade_auction_recommend_max_count <= 0) {
    trade_auction_recommend_max_count = 16;
  }

  bool is_batch_rule_has_bound = false;
  for (auto& batch_rule : req.batch_rule()) {
    if (search_rule_has_bound(batch_rule.rule().filter_rule())) {
      is_batch_rule_has_bound = true;
      break;
    }
  }

  if (!search_rule_has_bound(req.recommend_score_rule().filter_rule()) &&
      !search_rule_has_bound(req.publish_new_rule().filter_rule()) &&
      !search_rule_has_bound(req.best_selling_amount_rule().filter_rule()) &&
      !search_rule_has_bound(req.best_selling_price_increase_rule().filter_rule()) &&
      !search_rule_has_bound(req.rarity_custom_index_rule().filter_rule()) && !is_batch_rule_has_bound) {
    random_seed();
  }

  rpc::context::message_holder<atframework::trade::DTradeRecommendOrderTicketRule> rpc_req_body{ctx};
  rpc_req_body->set_area_code(get_area_code());
  rpc_req_body->set_order_ticket_type(atframework::trade::DTradeOrderTicketMeta::kAuctionOrder);
  rpc_req_body->set_trade_market_id(req.trade_market_id());
  protobuf_copy_message(*rpc_req_body->mutable_recommend_score_rule(), req.recommend_score_rule());
  protobuf_copy_message(*rpc_req_body->mutable_publish_new_rule(), req.publish_new_rule());
  protobuf_copy_message(*rpc_req_body->mutable_best_selling_amount_rule(), req.best_selling_amount_rule());
  protobuf_copy_message(*rpc_req_body->mutable_best_selling_price_increase_rule(),
                        req.best_selling_price_increase_rule());
  protobuf_copy_message(*rpc_req_body->mutable_rarity_custom_index_rule(), req.rarity_custom_index_rule());
  protobuf_copy_message(*rpc_req_body->mutable_batch_rule(), req.batch_rule());

  rpc_req_body->mutable_recommend_score_rule()->set_count(static_cast<int64_t>(
      std::min<int64_t>(rpc_req_body->recommend_score_rule().count(), trade_auction_recommend_max_count)));
  rpc_req_body->mutable_publish_new_rule()->set_count(static_cast<int64_t>(
      std::min<int64_t>(rpc_req_body->publish_new_rule().count(), trade_auction_recommend_max_count)));
  rpc_req_body->mutable_best_selling_amount_rule()->set_count(static_cast<int64_t>(
      std::min<int64_t>(rpc_req_body->best_selling_amount_rule().count(), trade_auction_recommend_max_count)));
  rpc_req_body->mutable_best_selling_price_increase_rule()->set_count(static_cast<int64_t>(
      std::min<int64_t>(rpc_req_body->best_selling_price_increase_rule().count(), trade_auction_recommend_max_count)));
  rpc_req_body->mutable_rarity_custom_index_rule()->set_count(static_cast<int64_t>(
      std::min<int64_t>(rpc_req_body->rarity_custom_index_rule().count(), trade_auction_recommend_max_count)));
  for (auto& batch_rule : *rpc_req_body->mutable_batch_rule()) {
    batch_rule.mutable_rule()->set_count(
        static_cast<int64_t>(std::min<int64_t>(batch_rule.rule().count(), trade_auction_recommend_max_count)));
  }

  ret = RPC_AWAIT_CODE_RESULT(
      atframework::trade::get_recommend_order_ticket(ctx, *rpc_req_body, *rsp.mutable_result(), random_seed_));
  for (auto& order : *rsp.mutable_result()->mutable_recommend_score_result()->mutable_order_ticket()) {
    clear_client_meta_data(owner_, order);
  }
  for (auto& order : *rsp.mutable_result()->mutable_publish_new_result()->mutable_order_ticket()) {
    clear_client_meta_data(owner_, order);
  }
  for (auto& order : *rsp.mutable_result()->mutable_best_selling_amount_result()->mutable_order_ticket()) {
    clear_client_meta_data(owner_, order);
  }
  for (auto& order : *rsp.mutable_result()->mutable_best_selling_price_increase_result()->mutable_order_ticket()) {
    clear_client_meta_data(owner_, order);
  }
  for (auto& result : *rsp.mutable_result()->mutable_rarity_custom_index_result()) {
    for (auto& order : *result.mutable_order_ticket()) {
      clear_client_meta_data(owner_, order);
    }
  }
  for (auto& batch_cache : *rsp.mutable_result()->mutable_batch_result()) {
    for (auto& order : *batch_cache.mutable_result()->mutable_order_ticket()) {
      clear_client_meta_data(owner_, order);
    }
  }
  if (ret != 0) {
    if (ret == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT);
    } else if (ret > PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM) {
      RPC_RETURN_CODE(ret);
    }
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_product_recommend_order_ticket(
    rpc::context& ctx, const atframework::trade::CSTradeProductRecommendOrderTicketReq& req,
    atframework::trade::SCTradeProductRecommendOrderTicketRsp& rsp) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  auto market_row = excel::get_ExcelTradeMarket_by_id(req.trade_market_id());
  if (market_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE);
  }

  if (market_row->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH);
  }

  auto trade_product_recommend_max_count =
      logic_config::me()
          ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
          .trade()
          .trade_product_recommend_max_count();
  if (trade_product_recommend_max_count <= 0) {
    trade_product_recommend_max_count = 16;
  }

  rpc::context::message_holder<atframework::trade::DTradeRecommendProductRule> rpc_req_body{ctx};
  rpc::context::message_holder<atframework::trade::DTradeRecommendProductResult> rpc_rsp_body{ctx};
  rpc_req_body->set_area_code(get_area_code());
  rpc_req_body->set_trade_market_id(req.trade_market_id());
  rpc_req_body->set_order_type(req.order_type());

  protobuf_copy_message(*rpc_req_body->mutable_hot_sale_rule(), req.hot_sale_rule());
  protobuf_copy_message(*rpc_req_body->mutable_batch_rarity_custom_type_rule(), req.batch_rarity_custom_index_rule());

  rpc_req_body->mutable_hot_sale_rule()->set_count(static_cast<int64_t>(
      std::min<int64_t>(rpc_req_body->hot_sale_rule().count(), trade_product_recommend_max_count)));
  for (auto& normalize_req : *rpc_req_body->mutable_batch_rarity_custom_type_rule()) {
    normalize_req.set_count(
        static_cast<int64_t>(std::min<int64_t>(normalize_req.count(), trade_product_recommend_max_count)));
  }

  ret = RPC_AWAIT_CODE_RESULT(atframework::trade::get_recommend_product(ctx, *rpc_req_body, *rpc_rsp_body));

  rsp.mutable_result()->Swap(&(*rpc_rsp_body));
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_product_search_order_ticket(
    rpc::context& ctx, const atframework::trade::CSTradeProductSearchOrderTicketReq& req,
    atframework::trade::SCTradeProductSearchOrderTicketRsp& rsp) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  auto market_row = excel::get_ExcelTradeMarket_by_id(req.trade_market_id());
  if (market_row == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE);
  }

  if (market_row->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH);
  }

  auto trade_product_search_max_count = logic_config::me()
                                            ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
                                            .trade()
                                            .trade_product_search_max_count();
  if (trade_product_search_max_count <= 0) {
    trade_product_search_max_count = 48;
  }

  rpc::context::message_holder<atframework::trade::DTradeRecommendProductRule> rpc_req_body{ctx};
  rpc::context::message_holder<atframework::trade::DTradeRecommendProductResult> rpc_rsp_body{ctx};
  rpc_req_body->set_area_code(get_area_code());
  rpc_req_body->set_trade_market_id(req.trade_market_id());
  rpc_req_body->set_order_type(req.order_type());

  protobuf_copy_message(*rpc_req_body->mutable_custom_search_rule(), req.custom_search_rule());

  rpc_req_body->mutable_custom_search_rule()->set_count(static_cast<int64_t>(
      std::min<int64_t>(rpc_req_body->custom_search_rule().count(), trade_product_search_max_count)));

  search_rule_log(ctx, req);

  ret = RPC_AWAIT_CODE_RESULT(atframework::trade::get_recommend_product(ctx, *rpc_req_body, *rpc_rsp_body));

  rsp.mutable_result()->Swap(&(*rpc_rsp_body));
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::trade_purchase_order_publish_batch(
    rpc::context& ctx,
    const google::protobuf::RepeatedPtrField<atframework::trade::DTradePurchaseOrder>& input_purchase_orders,
    std::unordered_map<int32_t, int32_t>& out_failed_order_statistics, std::chrono::system_clock::duration timeout) {
  auto failed_order_statistics = util::memory::make_strong_rc<std::unordered_map<int32_t, int32_t>>();
  std::unordered_map<int32_t, atframework::trade::DTradePurchaseOrder> order_lists;
  for (const auto& purchase_order : input_purchase_orders) {
    // 用于重组订单
    {
      auto iter = order_lists.find(purchase_order.trade_product_key().trade_product_id());
      if (iter == order_lists.end()) {
        order_lists[purchase_order.trade_product_key().trade_product_id()] = purchase_order;
      } else {
        iter->second.mutable_auto_receive_position()->MergeFrom(purchase_order.auto_receive_position());
      }
    }

    for (const auto& position : purchase_order.auto_receive_position()) {
      (*failed_order_statistics)[purchase_order.trade_product_key().trade_product_id()] +=
          static_cast<int32_t>(position.count());
    }
  }

  auto trader_guard = gsl::finally([failed_order_statistics, &out_failed_order_statistics]() {
    if (!failed_order_statistics) {
      return;
    }
    for (const auto& entry : *failed_order_statistics) {
      if (entry.second == 0) {
        continue;
      }
      out_failed_order_statistics[entry.first] = entry.second;
    }
  });

  // 重组订单
  int32_t total_max_count = logic_config::me()
                                ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
                                .trade()
                                .trade_user_batch_purchase_total_max_count();
  auto purchase_orders =
      util::memory::make_strong_rc<google::protobuf::RepeatedPtrField<atframework::trade::DTradePurchaseOrder>>();

  for (auto& order_list : order_lists) {
    if (purchase_orders->size() >= total_max_count) {
      break;
    }

    if (order_list.second.price() <= 0) {
      continue;
    }

    auto commodity_row =
        excel::get_ExcelTradeCommodity_by_id_market_id(order_list.second.trade_product_key().trade_product_id(),
                                                       order_list.second.trade_product_key().trade_market_id());
    if (commodity_row == nullptr) {
      continue;
    }

    int32_t purchase_count_limit = commodity_row->purchase_count_limit();
    int32_t price_purchase_count_limit =
        static_cast<int32_t>(global_trade_cache_manager::TRADE_SYSTEM_MAX_PRICE / order_list.second.price());
    if (price_purchase_count_limit <= 0) {
      continue;
    }

    if (purchase_count_limit <= 0) {
      purchase_count_limit = price_purchase_count_limit;
    } else {
      purchase_count_limit = std::min(purchase_count_limit, price_purchase_count_limit);
    }

    atframework::trade::DTradePurchaseOrder* current_order = nullptr;

    for (auto& position : *order_list.second.mutable_auto_receive_position()) {
      if (purchase_orders->size() >= total_max_count) {
        break;
      }
      while (position.count() > 0) {
        if (current_order == nullptr) {
          if (purchase_orders->size() >= total_max_count) {
            break;
          }
          current_order = purchase_orders->Add();
          protobuf_copy_message(*current_order->mutable_trade_product_key(), order_list.second.trade_product_key());
          current_order->set_price(order_list.second.price());
        }

        if (current_order->count() >= purchase_count_limit) {
          current_order = nullptr;
          continue;
        }

        int32_t current_order_add_count =
            static_cast<int32_t>(std::min<int64_t>(purchase_count_limit - current_order->count(), position.count()));
        if (current_order_add_count >= position.count()) {
          protobuf_move_message(*current_order->mutable_auto_receive_position()->Add(), std::move(position));
        } else {
          auto& new_position = *current_order->mutable_auto_receive_position()->Add();
          protobuf_copy_message(new_position, position);
          new_position.set_count(current_order_add_count);
          position.set_count(position.count() - current_order_add_count);
        }
        current_order->set_count(current_order->count() + current_order_add_count);
      }
    }
  }

  for (auto& purchase_order : *purchase_orders) {
    purchase_order.set_price(purchase_order.price() * purchase_order.count());
    FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] trade_purchase_order_publish_batch purchase_order Dump: {}",
                 protobuf_mini_dumper_get_readable(purchase_order));
  }

  auto invoke_result = rpc::async_invoke(
      ctx, "user_trade_manager.trade_purchase_order_publish_batch",
      [user_ptr = owner_->shared_from_this(), purchase_orders,
       failed_order_statistics](rpc::context& child_ctx) -> rpc::result_code_type {
        int32_t max_count = logic_config::me()
                                ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
                                .trade()
                                .trade_user_batch_purchase_max_count();
        util::memory::strong_rc_ptr<google::protobuf::RepeatedPtrField<atframework::trade::DTradePurchaseOrder>>
            current_orders = util::memory::make_strong_rc<
                google::protobuf::RepeatedPtrField<atframework::trade::DTradePurchaseOrder>>();
        for (auto& purchase_order : *purchase_orders) {
          protobuf_move_message(*current_orders->Add(), std::move(purchase_order));
          if (current_orders->size() >= max_count) {
            TASK_COMPAT_ASSIGN_CURRENT_STATUS(current_task_status);
            if (task_type_trait::is_exiting(current_task_status) || task_type_trait::is_timeout(current_task_status)) {
              FWLOGERROR("[TRADE_MARKET] trade_purchase_order_publish_batch task timeout");
              RPC_RETURN_CODE(0);
            }
            RPC_AWAIT_CODE_RESULT(user_ptr->get_user_trade_manager().trade_batch_purchase(
                child_ctx, current_orders, failed_order_statistics,
                std::chrono::duration_cast<std::chrono::system_clock::duration>(
                    std::chrono::seconds(logic_config::me()
                                             ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
                                             .trade()
                                             .trade_user_batch_purchase_await_timeout_second()))));
            current_orders = util::memory::make_strong_rc<
                google::protobuf::RepeatedPtrField<atframework::trade::DTradePurchaseOrder>>();
          }
        }
        if (current_orders->empty()) {
          RPC_RETURN_CODE(0);
        }

        TASK_COMPAT_ASSIGN_CURRENT_STATUS(current_task_status);
        if (task_type_trait::is_exiting(current_task_status) || task_type_trait::is_timeout(current_task_status)) {
          FWLOGERROR("[TRADE_MARKET] trade_purchase_order_publish_batch task timeout");
          RPC_RETURN_CODE(0);
        }

        RPC_AWAIT_CODE_RESULT(user_ptr->get_user_trade_manager().trade_batch_purchase(
            child_ctx, current_orders, failed_order_statistics,
            std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::seconds(logic_config::me()
                                         ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
                                         .trade()
                                         .trade_user_batch_purchase_await_timeout_second()))));
        RPC_RETURN_CODE(0);
      },
      timeout);

  if (invoke_result.is_error()) {
    RPC_RETURN_CODE(*invoke_result.get_error());
  }

  if (invoke_result.is_success() && !task_type_trait::is_exiting(*invoke_result.get_success())) {
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, *invoke_result.get_success())));
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type user_trade_manager::trade_batch_purchase(
    rpc::context& ctx,
    util::memory::strong_rc_ptr<google::protobuf::RepeatedPtrField<atframework::trade::DTradePurchaseOrder>>
        purchase_orders,
    util::memory::strong_rc_ptr<std::unordered_map<int32_t, int32_t>> failed_order_statistics,
    std::chrono::system_clock::duration timeout) {
  auto trade_order_tickets = atfw::memory::stl::make_strong_rc<std::vector<int64_t>>();
  std::vector<task_type_trait::task_type> pending_action_batch_tasks;
  for (const auto& purchase_order : *purchase_orders) {
    auto invoke_result = rpc::async_invoke(
        ctx, "user_trade_manager.trade_batch_purchase.trade_purchase_order_publish",
        [user_ptr = owner_->shared_from_this(), purchase_orders, &purchase_order, trade_order_tickets,
         failed_order_statistics](rpc::context& child_ctx) -> rpc::result_code_type {
          rpc::context::message_holder<atframework::trade::SCTradePurchaseOrderPublishRsp> rsp{child_ctx};
          rpc::context::message_holder<atframework::trade::CSTradePurchaseOrderPublishReq> req{child_ctx};
          protobuf_copy_message(*req->mutable_trade_product_key(), purchase_order.trade_product_key());
          req->set_count(static_cast<int32_t>(purchase_order.count()));
          req->set_price(static_cast<int32_t>(purchase_order.price()));
          req->set_is_fixed(true);
          protobuf_copy_message(*req->mutable_auto_receive_position(), purchase_order.auto_receive_position());
          RPC_AWAIT_IGNORE_RESULT(
              user_ptr->get_user_trade_manager().trade_purchase_order_publish(child_ctx, *req, *rsp));
          if (rsp->trade_order_ticket_id() != 0) {
            trade_order_tickets->push_back(rsp->trade_order_ticket_id());
            if (failed_order_statistics) {
              auto ptr = user_ptr->get_user_trade_manager().blob_data_cache_.fetch_order_without_dirty(
                  rsp->trade_order_ticket_id());
              if (ptr) {
                ptr->init_failed_order_statistics(failed_order_statistics);
              }
            }
          }
          RPC_RETURN_CODE(0);
        });
    if (invoke_result.is_success()) {
      if (!task_type_trait::is_exiting(*invoke_result.get_success())) {
        pending_action_batch_tasks.emplace_back(std::move(*invoke_result.get_success()));
      }
    }
  }

  if (!pending_action_batch_tasks.empty()) {
    auto wait_result = RPC_AWAIT_CODE_RESULT(rpc::wait_tasks(ctx, pending_action_batch_tasks));
    if (wait_result < 0) {
      FWLOGERROR("[TRADE_MARKET] trade_batch_purchase Wait sub tasks to failed, result: {}({})", wait_result,
                 protobuf_mini_dumper_get_error_msg(wait_result));
    }
    pending_action_batch_tasks.clear();
  }

  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(trade_await_order_finish(ctx, trade_order_tickets, timeout)));
}
