// Copyright 2026 atframework
//

#include "logic/trade/user_trade_manager.h"

#include <common/string_oprs.h>
#include <log/log_wrapper.h>
#include <time/time_utility.h>

#include <rpc/rpc_context.h>

#include <ItemInitialize/ItemInitialize.h>
#include <logic/item/user_item_manager.h>

#include <utility>

#include "config/server_frame_build_feature.h"
#include "data/user.h"

bool user_trade_manager::user_trade_manager_data_cache::fetch_ticket_item_by_confirmation_id(
    int64_t trade_confirmation_ticket_id, int32_t type_id, int32_t count, PROJECT_NAMESPACE_ID::DItemInstance& item,
    user_trade_ticket_blob_ptr_t* output_ticket) {
  auto confirmation_ptr = fetch_confirmation_data_without_dirty(trade_confirmation_ticket_id);
  if (confirmation_ptr == nullptr) {
    return false;
  }

  auto ticket_ptr = fetch_order_without_dirty(confirmation_ptr->trade_order_ticket_id());
  if (ticket_ptr == nullptr) {
    return false;
  }

  if (output_ticket != nullptr) {
    *output_ticket = ticket_ptr;
  }

  if (confirmation_ptr->has_confirmation_data()) {
    int32_t item_id = confirmation_ptr->confirmation_data().confirmation().item_data().item_basic().type_id();
    int32_t left_count =
        static_cast<int32_t>(confirmation_ptr->confirmation_data().confirmation().item_data().item_basic().count());

    if (type_id != item_id || count > left_count) {
      return false;
    }

    protobuf_copy_message(item, confirmation_ptr->confirmation_data().confirmation().item_data());
    item.mutable_item_basic()->set_count(count);
    return true;
  } else if (confirmation_ptr->has_refund_data()) {
    for (const auto& refund_item : confirmation_ptr->refund_data().refund_item()) {
      if (refund_item.item_basic().type_id() != type_id) {
        continue;
      }

      if (refund_item.item_basic().count() < count) {
        continue;
      }

      protobuf_copy_message(item, refund_item);
      item.mutable_item_basic()->set_count(count);
      return true;
    }
  }
  return false;
}

int32_t user_trade_manager::user_trade_manager_data_cache::receive_ticket_item_by_confirmation_id(
    rpc::context& ctx, int64_t trade_confirmation_ticket_id, int32_t type_id, int32_t count) {
  user_trade_ticket_blob_ptr_t ticket_ptr;
  auto confirmation_ptr = fetch_confirmation_data(trade_confirmation_ticket_id, &ticket_ptr);
  if (confirmation_ptr == nullptr) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_CONFIRMATION_NOT_FOUND;
  }

  if (confirmation_ptr->has_confirmation_data()) {
    if (confirmation_ptr->confirmation_data().confirmation().item_data().item_basic().type_id() != type_id) {
      return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_CONFIRMATION_ITEM_NOT_MATCH;
    }

    int32_t left_count =
        static_cast<int32_t>(confirmation_ptr->confirmation_data().confirmation().item_data().item_basic().count());
    if (count > left_count) {
      return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_CONFIRMATION_ITEM_NOT_ENOUGH;
    }

    confirmation_ptr->mutable_confirmation_data()
        ->mutable_confirmation()
        ->mutable_item_data()
        ->mutable_item_basic()
        ->set_count(left_count - count);

    FCTXLOGINFO(ctx,
                "[TRADE_MARKET] receive confirmation item user={} order={} confirmation={} type={} count={} left={}",
                *owner_, confirmation_ptr->trade_order_ticket_id(), trade_confirmation_ticket_id, type_id, count,
                left_count - count);

    if (confirmation_ptr->confirmation_data().confirmation().item_data().item_basic().count() <= 0) {
      receive_confirmation_item_over(ctx, confirmation_ptr->trade_order_ticket_id(), trade_confirmation_ticket_id);
    }
  } else if (confirmation_ptr->has_refund_data()) {
    bool find = false;
    google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance> left_items;
    for (const auto& refund_item : confirmation_ptr->refund_data().refund_item()) {
      if (find) {
        protobuf_copy_message(*left_items.Add(), refund_item);
        continue;
      }

      if (refund_item.item_basic().type_id() != type_id) {
        protobuf_copy_message(*left_items.Add(), refund_item);
        continue;
      }

      int32_t refund_count = static_cast<int32_t>(refund_item.item_basic().count());
      if (refund_count < count) {
        protobuf_copy_message(*left_items.Add(), refund_item);
        continue;
      } else if (refund_count > count) {
        auto left_item_ptr = left_items.Add();
        protobuf_copy_message(*left_item_ptr, refund_item);
        left_item_ptr->mutable_item_basic()->set_count(refund_count - count);
      }

      FCTXLOGINFO(ctx, "[TRADE_MARKET] receive refund item user={} order={} confirmation={} type={} count={}", *owner_,
                  confirmation_ptr->trade_order_ticket_id(), trade_confirmation_ticket_id, type_id, count);
      find = true;
    }
    if (!find) {
      return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_CONFIRMATION_ITEM_NOT_ENOUGH;
    }

    if (left_items.empty()) {
      receive_confirmation_item_over(ctx, confirmation_ptr->trade_order_ticket_id(), trade_confirmation_ticket_id);
    } else {
      protobuf_copy_message(*confirmation_ptr->mutable_refund_data()->mutable_refund_item(), left_items);
    }
  } else {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_CONFIRMATION_ITEM_NOT_MATCH;
  }

  return 0;
}

void user_trade_manager::user_trade_manager_data_cache::mark_confirmation_dirty_notify(
    int64_t trade_confirmation_ticket_id) {
  bool need_setup_handle = dirty_confirmation_index_.empty();
  dirty_confirmation_index_.insert(trade_confirmation_ticket_id);
  FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] mark_confirmation_dirty_notify insert {}", trade_confirmation_ticket_id);
  if (!need_setup_handle) {
    return;
  }

  owner_->insert_dirty_handle_if_not_exists(
      reinterpret_cast<uintptr_t>(&dirty_confirmation_index_),
      "user_trade_manager_data_cache.mark_confirmation_dirty_notify",
      [](rpc::context& /*ctx*/, user& user, user::dirty_message_container& dirty_message) {
        user_trade_manager& self = user.get_user_trade_manager();
        if (self.blob_data_cache_.dirty_confirmation_index_.empty()) {
          return;
        }

        if (!dirty_message.user_dirty) {
          dirty_message.user_dirty = gsl::make_unique<PROJECT_NAMESPACE_ID::SCUserDirtyChgSync>();
        }
        if (!dirty_message.user_dirty) {
          return;
        }

        auto output = dirty_message.user_dirty->mutable_dirty_trade_market();
        if (nullptr == output) {
          FCTXLOGERROR(*self.owner_, "malloc dirty message error");
          return;
        }

        for (int64_t confirmation_id : self.blob_data_cache_.dirty_confirmation_index_) {
          auto confirmation_ptr = self.blob_data_cache_.fetch_confirmation_data_without_dirty(confirmation_id);
          if (confirmation_ptr == nullptr) {
            FCTXLOGDEBUG(user, "[TRADE_MARKET] mark_confirmation_dirty_notify add_delete_confimation {}",
                         confirmation_id);
            output->add_delete_confimation(confirmation_id);
          } else {
            FCTXLOGDEBUG(user, "[TRADE_MARKET] mark_confirmation_dirty_notify add_dirty_confimation {}",
                         confirmation_id);
            protobuf_copy_message(*output->add_dirty_confimation(), *confirmation_ptr);
          }
        }
      },
      [](rpc::context&, user& user) {
        user.get_user_trade_manager().blob_data_cache_.dirty_confirmation_index_.clear();
      });
}

void user_trade_manager::user_trade_manager_data_cache::mark_confirmation_full_dirty_notify(
    int64_t trade_order_ticket_id) {
  bool need_setup_handle = dirty_confirmation_full_index_.empty();
  FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] mark_confirmation_full_dirty_notify insert {}", trade_order_ticket_id);
  dirty_confirmation_full_index_.insert(trade_order_ticket_id);
  if (!need_setup_handle) {
    return;
  }

  owner_->insert_dirty_handle_if_not_exists(
      reinterpret_cast<uintptr_t>(&dirty_confirmation_full_index_),
      "user_trade_manager_data_cache.mark_confirmation_full_dirty_notify",
      [](rpc::context& /*ctx*/, user& user, user::dirty_message_container& dirty_message) {
        user_trade_manager& self = user.get_user_trade_manager();
        if (self.blob_data_cache_.dirty_confirmation_full_index_.empty()) {
          return;
        }

        if (!dirty_message.user_dirty) {
          dirty_message.user_dirty = gsl::make_unique<PROJECT_NAMESPACE_ID::SCUserDirtyChgSync>();
        }
        if (!dirty_message.user_dirty) {
          return;
        }

        auto output = dirty_message.user_dirty->mutable_dirty_trade_market();
        if (nullptr == output) {
          FCTXLOGERROR(*self.owner_, "malloc dirty message error");
          return;
        }

        for (int64_t confirmation_full_id : self.blob_data_cache_.dirty_confirmation_full_index_) {
          auto ptr = self.blob_data_cache_.fetch_order_without_dirty(confirmation_full_id);
          if (ptr == nullptr) {
            FCTXLOGDEBUG(user, "[TRADE_MARKET] mark_confirmation_full_dirty_notify add_delete_confimation_full {}",
                         confirmation_full_id);
            output->add_delete_confimation_full(confirmation_full_id);
          } else {
            FCTXLOGDEBUG(user, "[TRADE_MARKET] mark_confirmation_full_dirty_notify add_dirty_confimation_full {}",
                         confirmation_full_id);
            protobuf_copy_message(*output->add_dirty_confimation_full(), ptr->confirmation_data());
          }
        }
      },
      [](rpc::context&, user& user) {
        user.get_user_trade_manager().blob_data_cache_.dirty_confirmation_full_index_.clear();
      });
}

int32_t user_trade_manager::user_trade_manager_data_cache::receive_confirmation_product(
    rpc::context& ctx, const atframework::trade::DTradeReceiveConfirmationProduct& data) {
  if (!login_init_confirm_data_check()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_INIT;
  }

  user_trade_ticket_blob_ptr_t ticket_ptr;

  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance> items;
  auto& item = *items.Add();
  if (!fetch_ticket_item_by_confirmation_id(data.confirmation_id(), data.type_id(), static_cast<int32_t>(data.count()),
                                            item, &ticket_ptr)) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_CONFIRMATION_ITEM_NOT_ENOUGH;
  }

  if (ticket_ptr == nullptr) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_CONFIRMATION_ITEM_NOT_ENOUGH;
  }

  auto& manager = owner_->get_user_item_manager();
  // 未指定目标时按接收方的容器规则分配，不能沿用卖家的格子。
  if (data.has_target_position()) {
    protobuf_copy_message(*item.mutable_item_basic()->mutable_position(), data.target_position());
  } else if (!manager.find_position(ctx, items)) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  item_algorithm::ItemOperationSource reason;
  reason.major_reason = PROJECT_NAMESPACE_ID::EN_ITEM_FLOW_REASON_MAJOR_TRADE;
  reason.minor_reason = PROJECT_NAMESPACE_ID::EN_ITEM_FLOW_REASON_MINOR_TRADE_RECEIVED;
  reason.reason_param = data.confirmation_id();

  // 判断位置是否足够
  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance> check_items;
  protobuf_copy_message(check_items, items);
  auto checked = manager.check_add(ctx, std::move(check_items), reason);
  if (checked.get_check_result().error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    return checked.get_check_result().error_code;
  }

  int32_t ret = receive_ticket_item_by_confirmation_id(ctx, data.confirmation_id(), data.type_id(),
                                                       static_cast<int32_t>(data.count()));
  if (ret != 0) {
    return ret;
  }

  auto add_result = checked.do_operation(ctx);
  if (add_result.error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FCTXLOGERROR(ctx, "[TRADE_MARKET] receive confirmation product add item failed, error code {}",
                 add_result.error_code);
  }
  return add_result.error_code;
}

atframework::trade::DTradePendingConfirmation*
user_trade_manager::user_trade_manager_data_cache::fetch_confirmation_data(
    int64_t trade_confirmation_ticket_id, user_trade_ticket_blob_ptr_t* output_ticket) {
  auto iter = confirmation_ticket_id_index_.find(trade_confirmation_ticket_id);
  if (iter == confirmation_ticket_id_index_.end()) {
    return nullptr;
  }

  auto ticket_ptr = fetch_order_without_dirty(iter->second);
  if (ticket_ptr == nullptr) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] fetch_confirmation_data fetch_order_without_dirty not match {}",
                 iter->second);
    return nullptr;
  }
  if (nullptr != output_ticket) {
    *output_ticket = ticket_ptr;
  }

  auto confirmation_iter =
      ticket_ptr->mutable_confirmation_data()->mutable_pending_receive()->find(trade_confirmation_ticket_id);
  if (confirmation_iter == ticket_ptr->mutable_confirmation_data()->mutable_pending_receive()->end()) {
    return nullptr;
  }

  mark_confirmation_dirty_notify(trade_confirmation_ticket_id);
  return &confirmation_iter->second;
}

const atframework::trade::DTradePendingConfirmation*
user_trade_manager::user_trade_manager_data_cache::fetch_confirmation_data_without_dirty(
    int64_t trade_confirmation_ticket_id) {
  auto iter = confirmation_ticket_id_index_.find(trade_confirmation_ticket_id);
  if (iter == confirmation_ticket_id_index_.end()) {
    return nullptr;
  }

  auto ticket_ptr = fetch_order_without_dirty(iter->second);
  if (ticket_ptr == nullptr) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] fetch_confirmation_data_without_dirty fetch_order_without_dirty not match {}",
                 iter->second);
    return nullptr;
  }

  auto confirmation_iter =
      ticket_ptr->mutable_confirmation_data()->mutable_pending_receive()->find(trade_confirmation_ticket_id);
  if (confirmation_iter == ticket_ptr->mutable_confirmation_data()->mutable_pending_receive()->end()) {
    return nullptr;
  }

  return &confirmation_iter->second;
}

void user_trade_manager::user_trade_manager_data_cache::receive_order_confirmation(
    rpc::context& ctx, user_trade_ticket_blob_ptr_t ticket_ptr,
    const atframework::trade::DTradeConfirmation& confirmation_data) {
  const atframework::trade::DTradeOrderTicketMeta& meta_data = ticket_ptr->meta();
  int64_t trade_order_ticket_id = meta_data.trade_order_ticket_id();

  if (merged_confirmation_key_.find(confirmation_data.confirmation_key()) != merged_confirmation_key_.end()) {
    FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] receive_order_confirmation {} merged_confirmation_key_ found {}",
                 trade_order_ticket_id, confirmation_data.confirmation_key());
    return;
  }
  merged_confirmation_key_.insert(confirmation_data.confirmation_key());

  auto market_row = excel::get_ExcelTradeMarket_by_id(meta_data.trade_product_key().trade_market_id());

  if (confirmation_data.confirmation_type() == atframework::trade::EN_TRADE_CONFIRMATION_TYPE_CLONE) {
    ticket_ptr->set_ace_clone();
    if (user_trade_manager::is_auction_sales(owner_, ticket_ptr->meta().auction_order())) {
      // 制裁拍卖单 拍卖单不能领取成交物
      FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] receive_order_confirmation {} confirmation {} ACE_CLONE",
                   trade_order_ticket_id, confirmation_data.confirmation_key());
      FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserReceiveConfirmation");

      return;
    }
  }

  // 统计买入卖出个数
  auto commodity_row = excel::get_ExcelTradeCommodity_by_id_market_id(meta_data.trade_product_key().trade_product_id(),
                                                                      meta_data.trade_product_key().trade_market_id());
  if (commodity_row == nullptr) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_confirmation commodity_row not found",
                 meta_data.trade_product_key().trade_product_id(), meta_data.trade_product_key().trade_market_id());
  }
  ticket_ptr->on_ticket_confirm(static_cast<int32_t>(confirmation_data.virtual_trade_count()));

  if (confirmation_data.item_data().item_basic().count() <= 0) {
    FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserReceiveConfirmation");

    receive_confirmation_item_over(ctx, ticket_ptr, confirmation_data.confirmation_key());
    return;
  }

  if (confirmation_data.virtual_trade_count() <= 0) {
    FCTXLOGERROR(
        *owner_,
        "[TRADE_MARKET] receive_order_confirmation {} confirmation_data {} confirmation_data.virtual_trade_count() "
        "<= 0: {}",
        trade_order_ticket_id, confirmation_data.confirmation_key(), confirmation_data.virtual_trade_count());
  }

  if (market_row == nullptr) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_confirmation {} get_ExcelTradeMarket_by_id failed {}",
                 trade_order_ticket_id, confirmation_data.confirmation_key());
    return;
  }

  // 自动更新Meta
  do {
    // 扣除订单物品
    if (meta_data.has_purchase_order()) {
      // 订购单
      auto& purchase_data = *ticket_ptr->mutable_meta()->mutable_purchase_order();
      switch (confirmation_data.confirmation_type()) {
        case atframework::trade::EN_TRADE_CONFIRMATION_TYPE_MATCHMAKING: {
          // 成交
          purchase_data.set_left_item_count(purchase_data.left_item_count() - confirmation_data.virtual_trade_count());
          if (purchase_data.left_item_count() < 0) {
            FCTXLOGERROR(*owner_,
                         "[TRADE_MARKET] receive_order_confirmation {} receive confirmation_data {} over purchase_data "
                         "left_item_count invalid {}",
                         trade_order_ticket_id, confirmation_data.confirmation_key(), purchase_data.left_item_count());
            purchase_data.set_left_item_count(0);
          }
          // 剩余货币使用总价
          purchase_data.set_left_price(purchase_data.left_price() -
                                       static_cast<int32_t>(confirmation_data.virtual_total_price()));
          if (purchase_data.left_price() < 0) {
            FCTXLOGERROR(*owner_,
                         "[TRADE_MARKET] receive_order_confirmation {} receive confirmation_data {} over purchase_data "
                         "left_price invalid {}",
                         trade_order_ticket_id, confirmation_data.confirmation_key(), purchase_data.left_price());
            purchase_data.set_left_price(0);
          }
          if (purchase_data.left_item_count() != 0) {
            purchase_data.set_current_unit_price(purchase_data.left_price() / purchase_data.left_item_count());
          } else {
            purchase_data.set_current_unit_price((purchase_data.origin_price() - purchase_data.left_price()) /
                                                 purchase_data.origin_item_count());
          }
          break;
        }
        default: {
          FCTXLOGERROR(*owner_,
                       "[TRADE_MARKET] receive_order_confirmation {} confirmation_data {} confirmation_type invalid {}",
                       trade_order_ticket_id, confirmation_data.confirmation_key(),
                       static_cast<int32_t>(confirmation_data.confirmation_type()));
          break;
        }
      }
      break;
    }
    if (meta_data.has_sales_order()) {
      // 出售单
      auto& sales_data = *ticket_ptr->mutable_meta()->mutable_sales_order();
      switch (confirmation_data.confirmation_type()) {
        case atframework::trade::EN_TRADE_CONFIRMATION_TYPE_MATCHMAKING: {
          // 成交
          sales_data.set_left_item_count(sales_data.left_item_count() - confirmation_data.virtual_trade_count());
          if (sales_data.left_item_count() < 0) {
            FCTXLOGERROR(*owner_,
                         "[TRADE_MARKET] receive_order_confirmation {} receive confirmation_data {} over sales_data "
                         "left_item_count invalid {}",
                         trade_order_ticket_id, confirmation_data.confirmation_key(), sales_data.left_item_count());
            sales_data.set_left_item_count(0);
          }
          break;
        }
        default: {
          FCTXLOGERROR(*owner_,
                       "[TRADE_MARKET] receive_order_confirmation {} confirmation_data {} confirmation_type invalid {}",
                       trade_order_ticket_id, confirmation_data.confirmation_key(),
                       static_cast<int32_t>(confirmation_data.confirmation_type()));
          break;
        }
      }
      break;
    }
    if (meta_data.has_auction_order()) {
      // 拍卖单
      // 不需要更新Meta
      break;
    }
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_confirmation {} meta not found order", trade_order_ticket_id);
  } while (false);

  atframework::trade::DTradeTicketConfirmation user_confirmation_data;
  if (meta_data.has_auction_order()) {
    if (user_trade_manager::is_auction_purchase(owner_, meta_data.auction_order())) {
      // 买单 获得物品
      protobuf_copy_message(*user_confirmation_data.mutable_confirmation(), confirmation_data);
    } else if (user_trade_manager::is_auction_sales(owner_, meta_data.auction_order())) {
      // 卖单 获得金钱
      atframework::trade::DTradeConfirmation fake_confirmation;
      protobuf_copy_message(fake_confirmation, confirmation_data);
      fake_confirmation.clear_item_data();
      // 使用税后价格
      // 这边不需要塞入 LimitOption 领取时自动处理
      fake_confirmation.mutable_item_data()->mutable_item_basic()->set_type_id(market_row->currency_type());
      fake_confirmation.mutable_item_data()->mutable_item_basic()->set_count(
          static_cast<int32_t>(confirmation_data.virtual_final_price()));
      protobuf_copy_message(*user_confirmation_data.mutable_confirmation(), fake_confirmation);
    } else {
      FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_confirmation {} recevice confirmation but not self",
                   trade_order_ticket_id);
    }
  } else {
    protobuf_copy_message(*user_confirmation_data.mutable_confirmation(), confirmation_data);
  }

  if (meta_data.has_purchase_order()) {
    bool random_item = false;
    if (commodity_row != nullptr) {
      random_item = market_row->random_item();
    }

    auto* confirm_item = user_confirmation_data.mutable_confirmation()->mutable_item_data();
    // 清空战斗数据后按配置重新初始化（保留 type/count/guid 等基础数据）
    confirm_item->clear_item_data();

    PROJECT_NAMESPACE_ID::battle_utility::item_initialize::ItemInitializeArgs init_args;
    init_args.lock_type = PROJECT_NAMESPACE_ID::EN_ITEM_LOCK_TYPE_NORMAL;

    bool init_ret = false;
    if (random_item) {
      // 随机产出：完整初始化（锁定类型 + 词条）
      init_ret = PROJECT_NAMESPACE_ID::battle_utility::item_initialize::ItemInitializeInner(
          ::excel::get_current_config_group(), PROJECT_NAMESPACE_ID::battle_utility::random::GetRandomGenerator(),
          *confirm_item, init_args, false, false);
    } else {
      // 固定产出：仅初始化锁定类型，不随机词条
      init_ret = PROJECT_NAMESPACE_ID::battle_utility::item_initialize::ItemInitializeInner(
          ::excel::get_current_config_group(), PROJECT_NAMESPACE_ID::battle_utility::random::GetRandomGenerator(),
          *confirm_item, init_args, false, true);
    }
    if (!init_ret) {
      FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_confirmation {} init item failed", trade_order_ticket_id);
      return;
    }
  }

  // 开始存入confirmation
  confirmation_ticket_id_index_[confirmation_data.confirmation_key()] = trade_order_ticket_id;
  auto& ticket_confirmation_data = *ticket_ptr->mutable_confirmation_data();
  auto& confirmation_key_comfirmation_data =
      (*ticket_confirmation_data.mutable_pending_receive())[confirmation_data.confirmation_key()];
  confirmation_key_comfirmation_data.set_trade_order_ticket_id(trade_order_ticket_id);
  protobuf_move_message(*confirmation_key_comfirmation_data.mutable_confirmation_data(),
                        std::move(user_confirmation_data));

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserReceiveConfirmation");

  mark_confirmation_dirty_notify(confirmation_data.confirmation_key());

  // 开始自动领取逻辑
  do {
    if (ticket_ptr->auto_receive().empty()) {
      break;
    }
    int32_t left_count = static_cast<int32_t>(
        confirmation_key_comfirmation_data.confirmation_data().confirmation().item_data().item_basic().count());
    while (left_count > 0) {
      if (ticket_ptr->auto_receive().empty()) {
        break;
      }
      if (ticket_ptr->auto_receive().rbegin()->type_id() !=
          confirmation_key_comfirmation_data.confirmation_data().confirmation().item_data().item_basic().type_id()) {
        break;
      }
      if (ticket_ptr->auto_receive().rbegin()->count() <= 0) {
        ticket_ptr->mutable_auto_receive()->RemoveLast();
        continue;
      }

      // 本次操作领取的物品数
      int32_t current_count = static_cast<int32_t>(ticket_ptr->auto_receive().rbegin()->count());
      if (current_count > left_count) {
        current_count = left_count;
      }

      atframework::trade::DTradeReceiveConfirmationProduct receive_data;
      receive_data.set_confirmation_id(confirmation_data.confirmation_key());
      receive_data.set_type_id(ticket_ptr->auto_receive().rbegin()->type_id());
      receive_data.set_count(current_count);
      protobuf_copy_message(*receive_data.mutable_target_position(), ticket_ptr->auto_receive().rbegin()->position());
      receive_confirmation_product(ctx, receive_data);

      if (current_count == left_count) {
        // 剔除
        ticket_ptr->mutable_auto_receive()->RemoveLast();
      } else {
        // 扣个数
        ticket_ptr->mutable_auto_receive()->rbegin()->set_count(ticket_ptr->auto_receive().rbegin()->count() -
                                                                current_count);
      }
      left_count -= current_count;
    }
  } while (false);
}

void user_trade_manager::user_trade_manager_data_cache::receive_confirmation_item_over(rpc::context& ctx,
                                                                                       int64_t trade_order_ticket_id,
                                                                                       int64_t confirmation_id) {
  auto ticket_ptr = fetch_order_without_dirty(trade_order_ticket_id);
  if (ticket_ptr == nullptr) {
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] receive_confirmation_item_over fetch_order_without_dirty not found {}",
                trade_order_ticket_id);
    return;
  }
  receive_confirmation_item_over(ctx, ticket_ptr, confirmation_id);
}

void user_trade_manager::user_trade_manager_data_cache::receive_confirmation_item_over(
    rpc::context& ctx, user_trade_ticket_blob_ptr_t ticket_ptr, int64_t confirmation_id) {
  int64_t trade_order_ticket_id = ticket_ptr->meta().trade_order_ticket_id();
  confirmation_ticket_id_index_.erase(confirmation_id);

  auto& confirmation_data = *ticket_ptr->mutable_confirmation_data();
  confirmation_data.mutable_pending_receive()->erase(confirmation_id);
  confirmation_data.mutable_receive_all_confirmation_key()->Add(confirmation_id);
  mark_confirmation_dirty_notify(confirmation_id);

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserConfirmationOver");

  if (is_ticket_close(*ticket_ptr)) {
    // 订单结束 尝试更新状态
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] receive_confirmation_item_over {} ticket switch close from {}",
                trade_order_ticket_id, static_cast<int32_t>(ticket_ptr->meta().ticket_state()));
    update_order_status(ticket_ptr);
  }
}
