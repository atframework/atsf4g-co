// Copyright 2026 atframework

#include "logic/trade/global_trade_cache_manager.h"

#include <config/excel/config_easy_api.h>
#include <config/excel/config_set_ExcelTradeCommodity.h>
#include <config/excel/config_set_ExcelTradeMarket.h>
#include <config/logic_config.h>
#include <config/server_frame_build_feature.h>
#include <gsl/select-gsl.h>
#include <log/log_wrapper.h>
#include <time/time_utility.h>
#include <utility/protobuf_mini_dumper.h>

#include <config/compiler/protobuf_prefix.h>

#include <protocol/common/com.struct.item_type.common.pb.h>
#include <protocol/config/lobbysvr_config.pb.h>
#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/trade_order_service.pb.h>
#include <protocol/pbdesc/trade_search_service.pb.h>

#include <config/compiler/protobuf_suffix.h>

#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_common_types.h>
#include <rpc/rpc_context.h>
#include <rpc/rpc_utils.h>
#include <rpc/trade/indexing.h>
#include <rpc/trade/search.h>

#include <Trade/Trade.h>
#include <trade/sharding.h>

#include <chrono>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

#include "logic/trade/user_trade_manager.h"

namespace {

inline const PROJECT_NAMESPACE_ID::config::lobbysvr_trade_cfg& get_trade_cfg() {
  return logic_config::me()->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>().trade();
}

}  // namespace

int32_t global_trade_cache_manager::init() {
  sequence_allocator_ =
      static_cast<uint64_t>(
          (util::time::time_utility::get_sys_now() - PROJECT_NAMESPACE_ID::EN_SL_TIMESTAMP_FOR_ID_ALLOCATOR_OFFSET)
          << 23) +
      static_cast<uint64_t>(util::time::time_utility::get_now_usec() << 3);
  return 0;
}

void global_trade_cache_manager::tick() {
  if (!task_timer_.empty()) {
    auto now = util::time::time_utility::sys_now();
    int left_timer_per_tick = 4096;
    while (!task_timer_.empty() && left_timer_per_tick-- > 0) {
      if (task_timer_.top().timeout >= now) {
        break;
      }

      auto timer_data = task_timer_.top();
      task_timer_.pop();

      auto callback_data = dispatcher_make_default<dispatcher_resume_data_type>();
      callback_data.sequence = timer_data.sequence;
      callback_data.message.message_type = timer_data.message_type;

      rpc::custom_resume(timer_data.task_id, callback_data);
    }
  }
}

void global_trade_cache_manager::insert_timer(uint64_t task_id, uint64_t sequence,
                                              std::chrono::system_clock::duration timeout) {
  trade_logic_server_timer timer;
  timer.task_id = task_id;
  timer.message_type = reinterpret_cast<uintptr_t>(this);
  timer.sequence = sequence;
  timer.timeout = util::time::time_utility::sys_now() + timeout;
  task_timer_.push(timer);
}

rpc::result_code_type global_trade_cache_manager::fetch_standard_price(
    rpc::context& ctx, int32_t order_type, const atframework::trade::DTradeMarketProductKey& product,
    int32_t& standard_price) {
  if (!is_product_valid(product)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE);
  }

  {
    auto& order_basic_index = trade_basic_index_[order_type];
    auto it_find = order_basic_index.find(product);
    if (it_find != order_basic_index.end() && !is_expired(it_find->second)) {
      standard_price = static_cast<int32_t>(it_find->second->basic_info.standard_price());
      RPC_RETURN_CODE(0);
    }

    gsl::span<const atframework::trade::DTradeMarketProductKey> request_keys(&product, 1);
    rpc::result_code_type::value_type ret = RPC_AWAIT_CODE_RESULT(batch_get_basic_index(ctx, order_type, request_keys));

    if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      FWLOGERROR("batch get basic index failed, errcode {}({})", ret, protobuf_mini_dumper_get_error_msg(ret));
      RPC_RETURN_CODE(ret);
    }
  }
  {
    auto& order_basic_index = trade_basic_index_[order_type];
    auto it_find = order_basic_index.find(product);
    if (it_find != order_basic_index.end() && !is_expired(it_find->second)) {
      standard_price = static_cast<int32_t>(it_find->second->basic_info.standard_price());
      RPC_RETURN_CODE(0);
    }
  }

  FWLOGWARNING("[global_trade_cache_manager] get basic index info is empty by product_key ({}, {}, {})",
               product.area_code(), product.trade_market_id(), product.trade_product_id());
  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_STANDARD_PRICE_NOT_FOUND);
}

rpc::result_code_type global_trade_cache_manager::fetch_basic_index_info(
    rpc::context& ctx, int32_t order_type,
    const google::protobuf::RepeatedPtrField<atframework::trade::DTradeMarketProductKey>& products,
    google::protobuf::RepeatedPtrField<atframework::trade::DTradeMarketProductBasicIndexInfo>& info) {
  rpc::result_code_type::value_type ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;

  auto& order_basic_index = trade_basic_index_[order_type];
  std::vector<atframework::trade::DTradeMarketProductKey> request_keys;
  request_keys.reserve(static_cast<size_t>(products.size()));
  for (auto& product : products) {
    if (!is_product_valid(product)) {
      continue;
    }

    auto it_find = order_basic_index.find(product);
    if (it_find != order_basic_index.end() && !is_expired(it_find->second)) {
      protobuf_copy_message(*info.Add(), it_find->second->basic_info);
    } else {
      request_keys.emplace_back(product);
    }
  }

  // requiring batch index data
  if (!request_keys.empty()) {
    gsl::span<const atframework::trade::DTradeMarketProductKey> keys(request_keys);
    ret = RPC_AWAIT_CODE_RESULT(batch_get_basic_index(ctx, order_type, keys));
    if (ret == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY) {
      FWLOGINFO("trade index is not ready");
    } else if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      FWLOGERROR("[global_trade_cache_manager] batch get basic index failed, errcode {}({})", ret,
                 protobuf_mini_dumper_get_error_msg(ret));
    }
  }

  for (auto& product : request_keys) {
    auto it_find = order_basic_index.find(product);
    if (it_find != order_basic_index.end() && !is_expired(it_find->second)) {
      protobuf_copy_message(*info.Add(), it_find->second->basic_info);
    }
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_trade_cache_manager::fetch_index_info(
    rpc::context& ctx, int32_t order_type, const atframework::trade::DTradeMarketProductKey& product,
    atframework::trade::DTradeMarketProductIndexInfo& info) {
  if (!is_product_valid(product)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE);
  }

  rpc::result_code_type::value_type ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;

  auto& order_index = trade_index_[order_type];
  auto it_find = order_index.find(product);
  if (it_find != order_index.end() && !is_expired(it_find->second)) {
    protobuf_copy_message(info, it_find->second->detail_info);
  } else {
    ret = RPC_AWAIT_CODE_RESULT(get_index(ctx, order_type, product, info));
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_trade_cache_manager::fetch_permille_info(
    rpc::context& ctx, const atframework::trade::DTradeMarketProductKey& product,
    atframework::trade::DTradeMarketProductPermilleInfo& info) {
  if (!is_product_valid(product)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE);
  }

  auto it = trade_price_permille_.find(product);
  if (it != trade_price_permille_.end() && !is_expired(it->second)) {
    protobuf_copy_message(info, it->second->permille_info);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  int32_t ret = RPC_AWAIT_CODE_RESULT(get_price_permille(ctx, product));
  if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("fetch permille info failed by product {}:{}:{}, errcode {}({})", product.area_code(),
               product.trade_market_id(), product.trade_product_id(), ret, protobuf_mini_dumper_get_error_msg(ret));
  } else {
    it = trade_price_permille_.find(product);
    if (it != trade_price_permille_.end() && !is_expired(it->second)) {
      protobuf_copy_message(info, it->second->permille_info);
    } else {
      FWLOGWARNING("cannot find trade price permille by product {}:{}:{}", product.area_code(),
                   product.trade_market_id(), product.trade_product_id());
    }
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_trade_cache_manager::fetch_gear_standard_price(rpc::context& ctx, int32_t trade_market_id,
                                                                            PROJECT_NAMESPACE_ID::EnItemRarity rarity,
                                                                            int32_t& standard_price) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  const auto& index = trade_market_gear_standard_price_index_[std::pair<int32_t, int32_t>(
      trade_market_id, static_cast<int32_t>(rarity))];

  if (index.next_update_standard_price_time > util::time::time_utility::get_now()) {
    standard_price = index.gear_standard_price;
    RPC_RETURN_CODE(ret);
  }

  if (index.gear_standard_price_task_ && !task_type_trait::is_exiting(index.gear_standard_price_task_)) {
    // 复用正在执行中的任务
    ret = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, index.gear_standard_price_task_));
    if (ret >= 0) {
      ret = task_type_trait::get_result(index.gear_standard_price_task_);
    }
    standard_price = index.gear_standard_price;
    if (ret == 0 &&
        index.next_update_standard_price_time + get_trade_cfg().trade_gear_standard_price_expired_interval().seconds() <
            util::time::time_utility::get_now()) {
      ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INSURANCE_PRICE_FAILED;
    }
    RPC_RETURN_CODE(ret);
  }

  auto invoke_result = rpc::async_invoke(
      ctx, "global_trade_cache_manager.fetch_gear_standard_price",
      [trade_market_id, rarity](rpc::context& child_ctx) -> rpc::result_code_type {
        auto& child_index =
            global_trade_cache_manager::me()->trade_market_gear_standard_price_index_[std::pair<int32_t, int32_t>(
                trade_market_id, static_cast<int32_t>(rarity))];

        auto reset_task = gsl::finally([&]() {
          if (task_type_trait::get_task_id(child_index.gear_standard_price_task_) ==
              child_ctx.get_task_context().task_id) {
            task_type_trait::reset_task(child_index.gear_standard_price_task_);
          }
        });

        rpc::context::message_holder<atframework::trade::DTradeBatchQueryStandardPriceRule> rpc_req{child_ctx};
        rpc::context::message_holder<atframework::trade::DTradeBatchQueryStandardPriceResult> rpc_rsp{child_ctx};

        rpc_req->set_area_code(0);
        rpc_req->set_trade_market_id(trade_market_id);
        auto& rule = *rpc_req->add_batch_query_standard_price_rule();
        rule.set_order_type(atframework::trade::DTradeOrderTicketMeta::kSalesOrder);
        rule.set_sort_by(atframework::trade::EN_TRADE_STANDARD_PRICE_SORT_DESCENDING);
        rule.set_count(1);
        rule.mutable_product_rule()->set_major_index_type(PROJECT_NAMESPACE_ID::EN_ITEM_TYPE_EQUIPMENT);
        rule.mutable_product_rule()->set_min_rarity(static_cast<int32_t>(rarity));
        rule.mutable_product_rule()->set_max_rarity(static_cast<int32_t>(rarity));

        int32_t res = RPC_AWAIT_CODE_RESULT(atframework::trade::query_standard_price(child_ctx, *rpc_req, *rpc_rsp));
        if (res != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
          FWLOGERROR("[global_trade_cache_manager] rpc fetch_gear_standard_price require failed errcode{}({}) ", res,
                     protobuf_mini_dumper_get_error_msg(res));
          RPC_RETURN_CODE(res);
        }

        int64_t max_gear_standard_price = 0;

        for (const auto& first_data : rpc_rsp->query_standard_price_result()) {
          for (const auto& second_data : first_data.basic_info()) {
            if (second_data.standard_price() > max_gear_standard_price) {
              max_gear_standard_price = second_data.standard_price();
            }
          }
        }

        if (max_gear_standard_price == 0) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_UNKNOWN);
        }

        child_index =
            global_trade_cache_manager::me()->trade_market_gear_standard_price_index_[std::pair<int32_t, int32_t>(
                rpc_rsp->trade_market_id(), static_cast<int32_t>(rarity))];
        child_index.gear_standard_price = static_cast<int32_t>(max_gear_standard_price);
        child_index.next_update_standard_price_time =
            util::time::time_utility::get_now() +
            get_trade_cfg().trade_gear_standard_price_expired_interval().seconds();
        RPC_RETURN_CODE(0);
      });

  if (invoke_result.is_error()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_UNKNOWN);
  }

  if (invoke_result.is_success() && !task_type_trait::is_exiting(*invoke_result.get_success())) {
    index.gear_standard_price_task_ = *invoke_result.get_success();
    ret = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, *invoke_result.get_success()));
    if (ret >= 0) {
      ret = task_type_trait::get_result(*invoke_result.get_success());
    }
    if (ret == 0 &&
        index.next_update_standard_price_time + get_trade_cfg().trade_gear_standard_price_expired_interval().seconds() <
            util::time::time_utility::get_now()) {
      ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INSURANCE_PRICE_FAILED;
    }
    standard_price = index.gear_standard_price;
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_trade_cache_manager::fetch_item_standard_price(rpc::context& ctx, int32_t item_id,
                                                                            int32_t& standard_price) {
  int32_t trade_market_id = fetch_market_id();
  if (trade_market_id == 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE);
  }
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(fetch_item_standard_price(ctx, trade_market_id, item_id, standard_price)));
}

int32_t global_trade_cache_manager::fetch_market_id() {
  // 交易行按单一"同质化（现货）"市场运行，直接取配置中的第一个该类市场
  auto market_rows =
      excel::get_ExcelTradeMarket_by_market_type(PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
  if (!market_rows || market_rows->empty()) {
    FWLOGERROR("homogeneous trade market is not configured");
    return 0;
  }
  return market_rows->front()->id();
}

rpc::result_code_type global_trade_cache_manager::fetch_item_standard_price(rpc::context& ctx, int32_t trade_market_id,
                                                                            int32_t item_id, int32_t& standard_price) {
  if (trade_market_id == 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE);
  }

  PROJECT_NAMESPACE_ID::DItemInstance item;
  item.mutable_item_basic()->set_type_id(item_id);

  auto commodity = PROJECT_NAMESPACE_ID::battle_utility::trade::select_commodity_by_item_require(
      ::excel::get_current_config_group(), item, trade_market_id);
  if (commodity == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE);
  }

  atframework::trade::DTradeMarketProductKey trade_product_key;
  trade_product_key.set_area_code(0);
  trade_product_key.set_trade_market_id(trade_market_id);
  trade_product_key.set_trade_product_id(commodity->id());

  int32_t ret = RPC_AWAIT_CODE_RESULT(fetch_standard_price(ctx, atframework::trade::DTradeOrderTicketMeta::kSalesOrder,
                                                           trade_product_key, standard_price));
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_trade_cache_manager::get_index(rpc::context& ctx, int32_t order_type,
                                                            const atframework::trade::DTradeMarketProductKey& product,
                                                            atframework::trade::DTradeMarketProductIndexInfo& info) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;

  auto old_task = trade_get_index_task_[order_type][product];
  if (old_task && !task_type_trait::is_exiting(old_task)) {
    ret = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, old_task));
    if (ret >= 0) {
      ret = task_type_trait::get_result(old_task);
    }
    protobuf_copy_message(info, trade_index_[order_type][product].detail_info);
  } else {
    auto invoke_result = rpc::async_invoke(
        ctx, "global_trade_cache_manager.get_index",
        [product, order_type](rpc::context& child_ctx) -> rpc::result_code_type {
          auto reset_task = gsl::finally([&]() {
            if (task_type_trait::get_task_id(
                    global_trade_cache_manager::me()->trade_get_index_task_[order_type][product]) ==
                child_ctx.get_task_context().task_id) {
              task_type_trait::reset_task(global_trade_cache_manager::me()->trade_get_index_task_[order_type][product]);
            }
          });

          rpc::context::message_holder<atframework::trade::SSTradeIndexGetRsp> rpc_rsp{child_ctx};
          int32_t res = RPC_AWAIT_CODE_RESULT(
              atframework::trade::index_fetch_product_histogram_distribution(child_ctx, order_type, product, *rpc_rsp));
          if (res != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
            FWLOGERROR(
                "[global_trade_cache_manager] rpc get_index require failed, product_key ({}, {}, {}) order_type {}, "
                "errcode {}({})",
                product.area_code(), product.trade_market_id(), product.trade_product_id(), order_type, res,
                protobuf_mini_dumper_get_error_msg(res));
            RPC_RETURN_CODE(res);
          }

          if (rpc_rsp->result_code() == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY) {
            FWLOGINFO("index slot is not ready");
            RPC_RETURN_CODE(rpc_rsp->result_code());
          } else if (rpc_rsp->result_code() != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
            FWLOGERROR("[global_trade_cache_manager] rpc get_index return errcode {}({})", rpc_rsp->result_code(),
                       protobuf_mini_dumper_get_error_msg(rpc_rsp->result_code()));
            RPC_RETURN_CODE(rpc_rsp->result_code());
          }

          auto& index_cache = global_trade_cache_manager::me()->trade_index_[order_type][product];
          protobuf_move_message(index_cache.detail_info, std::move(*rpc_rsp->mutable_info()));
          index_cache.detail_info_timestamp = util::time::time_utility::get_now();
          RPC_RETURN_CODE(0);
        });

    if (invoke_result.is_error()) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_UNKNOWN);
    }
    if (invoke_result.is_success() && !task_type_trait::is_exiting(*invoke_result.get_success())) {
      trade_get_index_task_[order_type][product] = *invoke_result.get_success();
      ret = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, *invoke_result.get_success()));
      if (ret >= 0) {
        ret = task_type_trait::get_result(*invoke_result.get_success());
      }
      protobuf_copy_message(info, trade_index_[order_type][product].detail_info);
    }
  }

  RPC_RETURN_CODE(ret);
}

EXPLICIT_NODISCARD_ATTR rpc::result_code_type global_trade_cache_manager::batch_get_basic_index(
    rpc::context& ctx, int32_t order_type, gsl::span<const atframework::trade::DTradeMarketProductKey>& products) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;

  rpc::context::message_holder<atframework::trade::SSTradeSearchBatchGetSalesBasicIndexRsp> rpc_rsp{ctx};
  ret = RPC_AWAIT_CODE_RESULT(atframework::trade::batch_get_product_basic(ctx, order_type, products, *rpc_rsp));
  if (ret == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY) {
    FWLOGINFO("trade index slot is not ready");
    RPC_RETURN_CODE(ret);
  } else if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("[global_trade_cache_manager] rpc batch_get_basic_index failed, product_size {}, errcode {}({})",
               products.size(), ret, protobuf_mini_dumper_get_error_msg(ret));
    RPC_RETURN_CODE(ret);
  }

  if (rpc_rsp->result_code() == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY) {
    FWLOGINFO("trade index slot is not ready");
    RPC_RETURN_CODE(rpc_rsp->result_code());
  } else if (rpc_rsp->result_code() != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("[global_trade_cache_manager] rpc batch_get_basic_index return errcode {}({})", rpc_rsp->result_code(),
               protobuf_mini_dumper_get_error_msg(rpc_rsp->result_code()));
    RPC_RETURN_CODE(rpc_rsp->result_code());
  }

  auto now = util::time::time_utility::get_now();
  for (const auto& basic_info : rpc_rsp->sales_product_basic_info()) {
    if (basic_info.standard_price() == 0) {
      FWLOGERROR(
          "[global_trade_cache_manager] rpc batch_get_basic_index batch_get_product_basic product ({}:{}:{}) "
          "sales_product_basic_info "
          "standard_price 0",
          basic_info.trade_product_key().area_code(), basic_info.trade_product_key().trade_market_id(),
          basic_info.trade_product_key().trade_product_id());
      continue;
    }
    auto& index_cache = trade_basic_index_[order_type][basic_info.trade_product_key()];
    protobuf_copy_message(index_cache.basic_info, basic_info);
    index_cache.basic_info_timestamp = now;
  }

  RPC_RETURN_CODE(ret);
}

EXPLICIT_DEPRECATED_ATTR rpc::result_code_type global_trade_cache_manager::get_price_permille(
    rpc::context& ctx, const atframework::trade::DTradeMarketProductKey& product) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;

  rpc::context::message_holder<atframework::trade::SSTradeGetProductPermilleRsp> rsp{ctx};
  ret = RPC_AWAIT_CODE_RESULT(atframework::trade::index_fetch_price_permille(ctx, product, *rsp));
  if (ret == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY) {
    FWLOGINFO("trade index slot is not ready");
    RPC_RETURN_CODE(ret);
  } else if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("rpc get_price_permille failed by product_key {}:{}:{}, errcode {}({})", product.area_code(),
               product.trade_market_id(), product.trade_product_id(), ret, protobuf_mini_dumper_get_error_msg(ret));
    RPC_RETURN_CODE(ret);
  }

  if (rsp->result_code() == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY) {
    FWLOGINFO("trade index slot is not ready");
    RPC_RETURN_CODE(rsp->result_code());
  } else if (rsp->result_code() != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("rpc get_price_permille failed by product_key {}:{}:{}, result_code {}({})", product.area_code(),
               product.trade_market_id(), product.trade_product_id(), rsp->result_code(),
               protobuf_mini_dumper_get_error_msg(rsp->result_code()));
    RPC_RETURN_CODE(rsp->result_code());
  }

  auto& permille_index = trade_price_permille_[product];
  protobuf_move_message(permille_index.permille_info, std::move(*rsp->mutable_info()));
  permille_index.permille_info_timestamp = util::time::time_utility::get_now();

  RPC_RETURN_CODE(ret);
}

bool global_trade_cache_manager::is_expired(util::memory::strong_rc_ptr<trade_market_product_basic_index_t>& info) {
  auto now = util::time::time_utility::get_now();
  auto expired_interval = get_trade_cfg().trade_index_expired_interval().seconds();

  auto expired_timestamp = info->basic_info_timestamp + expired_interval;
  return expired_timestamp < now;
}

bool global_trade_cache_manager::is_expired(util::memory::strong_rc_ptr<trade_market_product_index_t>& info) {
  auto now = util::time::time_utility::get_now();
  auto expired_interval = get_trade_cfg().trade_index_expired_interval().seconds();

  auto expired_timestamp = info->detail_info_timestamp + expired_interval;
  return expired_timestamp < now;
}

bool global_trade_cache_manager::is_expired(
    util::memory::strong_rc_ptr<trade_market_product_price_permille_index_t>& info) {
  auto now = util::time::time_utility::get_now();
  auto expired_interval = get_trade_cfg().trade_index_expired_interval().seconds();

  auto expired_timestamp = info->permille_info_timestamp + expired_interval;
  return expired_timestamp < now;
}

bool global_trade_cache_manager::is_product_valid(const atframework::trade::DTradeMarketProductKey& product) {
  return excel::get_ExcelTradeCommodity_by_id_market_id(product.trade_product_id(), product.trade_market_id()) !=
         nullptr;
}
