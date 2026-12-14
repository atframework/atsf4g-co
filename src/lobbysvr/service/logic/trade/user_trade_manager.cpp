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

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <utility/protobuf_mini_dumper.h>

#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_context.h>
#include <rpc/rpc_utils.h>

#include <config/excel_config_const_index.h>

#include <logic/async_jobs/user_async_jobs_manager.h>
#include <logic/item/user_item_container_manager.h>
#include <logic/item/user_item_manager.h>
#include <logic/user_manager.h>
#include <router/router_manager_set.h>
#include <router/router_user_manager.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "config/server_frame_build_feature.h"
#include "data/user.h"
#include "logic/trade/global_trade_cache_manager.h"

namespace {

// 用户信息回包中填充交易行逻辑态数据
bool init_user_trade_manager_handle() {
  user::init_get_info_handle(PROJECT_NAMESPACE_ID::CSUserGetInfoReq::descriptor()->FindFieldByNumber(
                                 PROJECT_NAMESPACE_ID::CSUserGetInfoReq::kNeedUserTradeMarketFieldNumber),
                             [](rpc::context& ctx, PROJECT_NAMESPACE_ID::SCUserGetInfoRsp& rsp, user& user_inst) {
                               user_inst.get_user_trade_manager().fetch_logic_data(
                                   ctx, *rsp.mutable_user_trade_market_logic());
                             });
  return true;
}

}  // namespace

absl::flat_hash_map<atframework::trade::DTradeMarketProductKey, int64_t, atframework::trade_api::product_key_hash_type,
                    atframework::trade_api::product_key_equal_type>
    user_trade_manager::metrics_product_sales_order_count_map_;

util::lock::spin_rw_lock user_trade_manager::metrics_product_sales_order_count_lock_;

atframework::trade::DTradeOrderTicketDetail* user_trade_ticket_blob::mutable_detail() {
  return db_cache_.mutable_detail();
}
const atframework::trade::DTradeOrderTicketDetail& user_trade_ticket_blob::detail() const { return db_cache_.detail(); }
atframework::trade::DTradeOrderTicketMeta* user_trade_ticket_blob::mutable_meta() {
  return db_cache_.mutable_detail()->mutable_meta();
}
const atframework::trade::DTradeOrderTicketMeta& user_trade_ticket_blob::meta() const {
  return db_cache_.detail().meta();
}
atframework::trade::DUserTradeConfirmData* user_trade_ticket_blob::mutable_confirmation_data() {
  return db_cache_.mutable_confirmation_data();
}
const atframework::trade::DUserTradeConfirmData& user_trade_ticket_blob::confirmation_data() const {
  return db_cache_.confirmation_data();
}
google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasicOffset>*
user_trade_ticket_blob::mutable_auto_receive() {
  return db_cache_.mutable_auto_receive();
}
const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasicOffset>& user_trade_ticket_blob::auto_receive()
    const {
  return db_cache_.auto_receive();
}
void user_trade_ticket_blob::set_auto_remove(bool in) { return db_cache_.set_auto_remove(in); }
bool user_trade_ticket_blob::auto_remove() const { return db_cache_.auto_remove(); }
void user_trade_ticket_blob::set_refund() { return db_cache_.set_refund(true); }
bool user_trade_ticket_blob::refund() const { return db_cache_.refund(); }
void user_trade_ticket_blob::set_ace_clone() { return db_cache_.set_ace_clone(true); }
bool user_trade_ticket_blob::ace_clone() const { return db_cache_.ace_clone(); }
time_t user_trade_ticket_blob::auto_removable_timestamp() const { return auto_removable_timestamp_; }
void user_trade_ticket_blob::set_auto_removable_timestamp(time_t in) { auto_removable_timestamp_ = in; }
void user_trade_ticket_blob::Clear() { return db_cache_.Clear(); }
const atframework::trade::user_trade_ticket_detail& user_trade_ticket_blob::blob() { return db_cache_; }
void user_trade_ticket_blob::Move(user_trade_ticket_blob&& data) {
  protobuf_move_message(db_cache_, std::move(data.db_cache_));
  // 需要保留发布时间以删除订单
  data.db_cache_.mutable_detail()->mutable_meta()->mutable_ticket_publish_timestamp()->set_seconds(
      db_cache_.detail().meta().ticket_publish_timestamp().seconds());
  data.db_cache_.mutable_detail()->mutable_meta()->set_trade_order_ticket_id(
      db_cache_.detail().meta().trade_order_ticket_id());
  auto_removable_timestamp_ = data.auto_removable_timestamp_;
  data.auto_removable_timestamp_ = 0;
}
void user_trade_ticket_blob::Copy(const user_trade_ticket_blob& data) {
  protobuf_copy_message(db_cache_, data.db_cache_);
  auto_removable_timestamp_ = data.auto_removable_timestamp_;
}

user_trade_ticket_blob::user_trade_ticket_blob(const atframework::trade::user_trade_ticket_detail& data) {
  protobuf_copy_message(db_cache_, data);
}
user_trade_ticket_blob::user_trade_ticket_blob(atframework::trade::user_trade_ticket_detail&& data) {
  protobuf_move_message(db_cache_, std::move(data));
}
user_trade_ticket_blob::user_trade_ticket_blob(const user_trade_ticket_blob& data) { Copy(data); }
user_trade_ticket_blob::user_trade_ticket_blob(user_trade_ticket_blob&& data) { Move(std::move(data)); }

user_trade_manager::user_trade_manager(user& owner)
    : blob_data_cache_(owner),
      next_ticket_heartbeat_time_(0),
      next_ticket_slow_heartbeat_time_(0),
      heartbeat_task_(nullptr),
      next_close_order_auto_removable_timestamp_(INT64_MAX),
      trade_save_to_db_dirty_(false),
      last_time_clear_op_lock_count_(0),
      op_lock_count_(0),
      op_lock_endtime_(0),
      unlock_trade_auction_privilege_timestamp_(std::chrono::system_clock::from_time_t(0)),
      owner_(&owner),
      is_dirty_(false),
      is_logic_dirty_(false),
      random_seed_(false) {
  ATFW_EXPLICIT_UNUSED_ATTR static bool init_handle = init_user_trade_manager_handle();
}

user_trade_manager::~user_trade_manager() {}

rpc::result_code_type user_trade_manager::create_init(rpc::context&) { RPC_RETURN_CODE(0); }

void user_trade_manager::login_init(rpc::context& ctx) {
  blob_data_cache_.login_init_remove_invalid_order(ctx);
  blob_data_cache_.login_init_confirm_data_check(ctx);
  blob_data_cache_.login_init_remove_limit_order(ctx);
  random_seed();
}

void user_trade_manager::refresh_feature_limit(rpc::context& ctx) {
  if (pending_auto_bid_ticket_.empty()) {
    return;
  }

  auto user = owner_->shared_from_this();
  auto invoke_result = rpc::async_invoke(
      ctx, "user_trade_manager.refresh_feature_limit.auto_bid_ticket",
      [user](EXPLICIT_UNUSED_ATTR rpc::context& child_ctx) -> rpc::result_code_type {
        RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(user->get_user_trade_manager().auto_bid_ticket(child_ctx)));
      });
  if (invoke_result.is_error()) {
    return;
  }
}

void user_trade_manager::refresh_feature_limit_second(rpc::context& ctx) {
  trigger_ticket_heartbeat(ctx);
  auto_remove_order(ctx);
}

void user_trade_manager::init_from_table_data(rpc::context& ctx, const PROJECT_NAMESPACE_ID::table_user& player_table) {
  blob_data_cache_.init_from_table_data(ctx, player_table);
  protobuf_copy_message(pending_order_status_update_, player_table.trade_confirm_blob_data().pending_order_update());
  last_time_clear_op_lock_count_ = player_table.trade_confirm_blob_data().last_time_clear_op_lock_count();
  op_lock_count_ = player_table.trade_confirm_blob_data().op_lock_count();
  op_lock_endtime_ = player_table.trade_confirm_blob_data().op_lock_endtime();
  unlock_trade_auction_privilege_timestamp_ =
      protobuf_to_system_clock(player_table.trade_confirm_blob_data().unlock_trade_auction_privilege());
}

int user_trade_manager::dump(rpc::context&, PROJECT_NAMESPACE_ID::table_user& user, bool trade_blob_only) {
  blob_data_cache_.dump(user, trade_blob_only);
  if (!trade_blob_only) {
    protobuf_copy_message(*user.mutable_trade_confirm_blob_data()->mutable_pending_order_update(),
                          pending_order_status_update_);
    user.mutable_trade_confirm_blob_data()->set_last_time_clear_op_lock_count(last_time_clear_op_lock_count_);
    user.mutable_trade_confirm_blob_data()->set_op_lock_count(op_lock_count_);
    user.mutable_trade_confirm_blob_data()->set_op_lock_endtime(op_lock_endtime_);
    *user.mutable_trade_confirm_blob_data()->mutable_unlock_trade_auction_privilege() =
        protobuf_from_system_clock(unlock_trade_auction_privilege_timestamp_);
  }
  return 0;
}

void user_trade_manager::fetch_logic_data(rpc::context& ctx, atframework::trade::DUserTradeMarketLogic& data) {
  data.set_unlock_trade_auction_privilege_timestamp(
      std::chrono::system_clock::to_time_t(unlock_trade_auction_privilege_timestamp_));
  data.set_is_trade_unlock(is_real_people(ctx) == 0);
}

void user_trade_manager::on_saved(rpc::context&) { blob_data_cache_.on_saved(); }

bool user_trade_manager::is_dirty() const { return is_dirty_; }

void user_trade_manager::clear_dirty() { is_dirty_ = false; }

rpc::result_code_type user_trade_manager::save_trade_to_db(rpc::context& ctx) {
  router_user_cache::key_t key(router_user_manager::me()->get_type_id(), owner_->get_zone_id(), owner_->get_user_id());
  router_user_cache::ptr_t cache = router_user_manager::me()->get_cache(key);
  if (!cache) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_ROUTER_NOT_FOUND);
  }

  trade_save_to_db_dirty_ = true;

  int ret = 0;
  while (!(task_type_trait::empty(io_task_) || task_type_trait::is_exiting(io_task_)) || cache->is_io_running()) {
    if (!(task_type_trait::empty(io_task_) || task_type_trait::is_exiting(io_task_))) {
      ret = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, io_task_));
      if (!task_type_trait::empty(io_task_) && task_type_trait::is_exiting(io_task_)) {
        task_type_trait::reset_task(io_task_);
      }
      if (ret < 0) {
        RPC_RETURN_CODE(ret);
      }
      continue;
    }

    if (false == cache->is_object_equal(*owner_) || !cache->is_writable()) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_ROUTER_NOT_WRITABLE);
    }

    // 等待IO任务完成
    ret = RPC_AWAIT_CODE_RESULT(cache->await_io_task(ctx));
    if (ret < 0) {
      RPC_RETURN_CODE(ret);
    }
  }

  if (!trade_save_to_db_dirty_) {
    RPC_RETURN_CODE(0);
  }

  auto user_ptr = owner_->shared_from_this();
  auto invoke_result = rpc::async_invoke(
      ctx, "user_trade_manager.save_trade_to_db", [cache, user_ptr](rpc::context& child_ctx) -> rpc::result_code_type {
        rpc::shared_message<PROJECT_NAMESPACE_ID::table_user> user_table{child_ctx};
        auto reset_task = gsl::finally([&]() {
          if (task_type_trait::get_task_id(user_ptr->get_user_trade_manager().io_task_) ==
              child_ctx.get_task_context().task_id) {
            task_type_trait::reset_task(user_ptr->get_user_trade_manager().io_task_);
          }
        });
        // 再等待一次IO任务完成，可能并发时导致version过老
        int subret = RPC_AWAIT_CODE_RESULT(cache->await_io_task(child_ctx));
        if (subret < 0) {
          RPC_RETURN_CODE(subret);
        }

        subret = user_ptr->get_user_trade_manager().dump(child_ctx, *user_table, true);
        if (subret < 0) {
          RPC_RETURN_CODE(subret);
        }

        user_ptr->get_user_trade_manager().trade_save_to_db_dirty_ = false;

        user_table->set_zone_id(user_ptr->get_zone_id());
        user_table->set_user_id(user_ptr->get_user_id());

        // 只更新交易行字段；CAS 版本由 DB 层在引用参数里原地推进
        subret = RPC_AWAIT_CODE_RESULT(rpc::db::user::partly_save_trade(
            child_ctx, user_ptr->get_zone_id(), user_ptr->get_user_id(), user_table, user_ptr->get_user_cas_version()));
        if (subret < 0) {
          user_ptr->get_user_trade_manager().trade_save_to_db_dirty_ = true;
          RPC_RETURN_CODE(subret);
        }

        user_ptr->get_user_trade_manager().clear_dirty();

        RPC_RETURN_CODE(0);
      });

  if (invoke_result.is_error()) {
    RPC_RETURN_CODE(*invoke_result.get_error());
  }

  if (invoke_result.is_success() && !task_type_trait::is_exiting(*invoke_result.get_success())) {
    io_task_ = *invoke_result.get_success();
  }
  // 锁住IO任务
  router_manager_set::me()->add_io_schedule_order_task(std::static_pointer_cast<router_object_base>(cache), io_task_);

  ret = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, io_task_));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  RPC_RETURN_CODE(task_type_trait::get_result(*invoke_result.get_success()));
}

rpc::result_code_type user_trade_manager::save_player_to_db(rpc::context& ctx) {
  RPC_RETURN_CODE(
      RPC_AWAIT_CODE_RESULT(user_manager::me()->save(ctx, owner_->get_user_id(), owner_->get_zone_id(), owner_)));
}

rpc::result_code_type user_trade_manager::trade_await_order_finish(
    rpc::context& ctx, const util::memory::strong_rc_ptr<std::vector<int64_t>>& trade_order_ticket_ids,
    std::chrono::system_clock::duration timeout) {
  std::vector<user_trade_ticket_blob_ptr_t> unfinish_tickets;
  unfinish_tickets.reserve(trade_order_ticket_ids->size());
  for (int64_t trade_order_ticket_id : *trade_order_ticket_ids) {
    auto ticket_ptr = blob_data_cache_.fetch_order_without_dirty(trade_order_ticket_id);
    if (ticket_ptr == nullptr) {
      continue;
    }

    if (user_trade_manager_data_cache::is_ticket_finish(*ticket_ptr)) {
      continue;
    }

    unfinish_tickets.push_back(ticket_ptr);
  }

  if (unfinish_tickets.empty()) {
    RPC_RETURN_CODE(0);
  }

  uint64_t sequence = global_trade_cache_manager::me()->allocate_sequence();

  auto priv_data_ptr = util::memory::make_strong_rc<user_trade_ticket_blob::ticket_finish_waiter_priv_data>();
  priv_data_ptr->task_id = ctx.get_task_context().task_id;
  priv_data_ptr->await_order_count = unfinish_tickets.size();
  priv_data_ptr->sequence = sequence;

  for (auto unfinish_ticket : unfinish_tickets) {
    unfinish_ticket->init_ticket_finish_waiter(priv_data_ptr);
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = sequence;
  await_options.timeout = timeout;

  FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] trade_await_order_finish custom_wait begin");
  global_trade_cache_manager::me()->insert_timer(ctx.get_task_context().task_id, sequence, timeout);
  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::custom_wait(ctx, global_trade_cache_manager::me().get(), await_options));
  FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] trade_await_order_finish custom_wait end ret:{}", ret);
  if (ret == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT) {
    ret = 0;
  }
  RPC_RETURN_CODE(ret);
}

void user_trade_manager::notify_order_status_update(rpc::context& ctx,
                                                    const atframework::trade::user_trade_order_update& data,
                                                    bool async_job) {
  if (!blob_data_cache_.login_init_confirm_data_check()) {
    auto& pending_data = *pending_order_status_update_.Add();
    protobuf_copy_message(*pending_data.mutable_data(), data);
    pending_data.set_async_job(async_job);
    return;
  }

  if (data.has_snapshot()) {
    if (data.snapshot().meta().has_auction_order()) {
      blob_data_cache_.receive_order_update_auction_detail(ctx, data.ticket_key().trade_order_ticket_id(),
                                                           data.snapshot());
    } else {
      blob_data_cache_.receive_order_update_detail(ctx, data.ticket_key().trade_order_ticket_id(), data.snapshot());
    }
  } else if (async_job == false) {
    // 异步任务不能处理EventLog
    blob_data_cache_.receive_order_update_event_logs(ctx, data.ticket_key().trade_order_ticket_id(), data.event_data());
  }
}

void user_trade_manager::on_login_init_confirm_data_check(rpc::context& ctx) {
  if (!blob_data_cache_.login_init_confirm_data_check()) {
    return;
  }
  google::protobuf::RepeatedPtrField<atframework::trade::user_trade_order_update_pending> data;
  data.Swap(&pending_order_status_update_);
  for (const auto& pending_data : data) {
    notify_order_status_update(ctx, pending_data.data(), pending_data.async_job());
  }
}

bool user_trade_manager::is_trade_op_lock() { return op_lock_endtime_ >= util::time::time_utility::get_now(); }

void user_trade_manager::inc_trade_op_lock_cnt() {
  time_t now = util::time::time_utility::get_now();
  if (now >
      last_time_clear_op_lock_count_ + logic_config::me()
                                           ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
                                           .trade()
                                           .order_ticket_user_op_lock_clear_timeout()
                                           .seconds()) {
    // 已可以重新刷新
    last_time_clear_op_lock_count_ = now;
    op_lock_count_ = 0;
  }
  ++op_lock_count_;
  if (logic_config::me()
              ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
              .trade()
              .order_ticket_user_op_lock_cnt() > 0 &&
      op_lock_count_ > logic_config::me()
                           ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
                           .trade()
                           .order_ticket_user_op_lock_cnt()) {
    last_time_clear_op_lock_count_ = now;
    op_lock_count_ = 0;
    op_lock_endtime_ = now + logic_config::me()
                                 ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
                                 .trade()
                                 .order_ticket_user_op_lock_timeout()
                                 .seconds();
  }
}

void user_trade_manager::unlock_trade_auction_privilege(rpc::context& ctx) {
  unlock_trade_auction_privilege_timestamp_ = ctx.logical_now();
  mark_logic_dirty_notify();
}

void user_trade_manager::lock_trade_auction_privilege() {
  unlock_trade_auction_privilege_timestamp_ = (std::chrono::system_clock::time_point::max)();
  mark_logic_dirty_notify();
}

user_trade_ticket_blob_ptr_t user_trade_manager::publish_order_update_cache(
    rpc::context& ctx, trade_order_publish_data&& trade_ticket_detail) {
  return blob_data_cache_.publish_orders(ctx, std::move(trade_ticket_detail));
}

bool user_trade_manager::is_heartbeat_task_running() const noexcept {
  if (!task_type_trait::empty(heartbeat_task_) && !task_type_trait::is_exiting(heartbeat_task_)) {
    return true;
  }

  task_type_trait::reset_task(heartbeat_task_);
  return false;
}

bool user_trade_manager::is_auction_sales(user* user, const atframework::trade::DTradeAuctionMeta& meta) {
  return user->get_user_id() == meta.auction_order_meta().user_key().user_id() &&
         user->get_zone_id() == meta.auction_order_meta().user_key().zone_id();
}

bool user_trade_manager::is_auction_purchase(user* user, const atframework::trade::DTradeAuctionMeta& meta) {
  return user->get_user_id() == meta.bid_order_meta().user_key().user_id() &&
         user->get_zone_id() == meta.bid_order_meta().user_key().zone_id();
}

bool user_trade_manager::is_auction_purchase(user* user, const atframework::trade::DTradeAuctionMeta& meta,
                                             int64_t trade_bid_ticket_id) {
  return is_auction_purchase(user, meta) && trade_bid_ticket_id == meta.bid_order_meta().bid_trade_order_ticket_id();
}

void user_trade_manager::clear_publish_order_data(trade_order_publish_data& trade_ticket_detail) {
  auto& detail = *trade_ticket_detail.mutable_ticket_detail();
  // 抹除无用数据
  detail.mutable_detail()->clear_label();
  detail.mutable_detail()->clear_custom_index_type();
  detail.mutable_detail()->clear_publisher();
  detail.mutable_detail()->clear_confirmation();
  detail.mutable_detail()->clear_item_data();
  detail.mutable_confirmation_data()->set_trade_order_ticket_id(detail.detail().meta().trade_order_ticket_id());
}

bool user_trade_manager::search_rule_has_bound(const atframework::trade::DTradeOrderTicketSearchRule& search_rule) {
  return search_rule.bound_exclude().trade_order_ticket_id() != 0;
}

bool user_trade_manager::search_rule_has_bound(const atframework::trade::DTradeIndexSearchBound& search_rule) {
  return search_rule.recommend_score() != 0 || search_rule.trade_product_id() != 0 || search_rule.sale_count() != 0 ||
         search_rule.rarity() != 0 || search_rule.search_order() != 0 || search_rule.lowest_price() != 0 ||
         search_rule.has_order() != 0;
}

void user_trade_manager::clear_client_meta_data(user* user, atframework::trade::DTradeOrderTicketMeta& meta) {
  if (meta.has_auction_order()) {
    if (!user_trade_manager::is_auction_purchase(user, meta.auction_order())) {
      // 不是自己的竞拍单 不该知道竞价方和真实ID
      meta.mutable_auction_order()->clear_bid_order_meta();
    } else if (meta.ticket_state() == atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION_ERROR) {
      // 自己的竞价单 且订单异常 掩盖
      meta.set_ticket_state(atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION);
    }
    if (!user_trade_manager::is_auction_sales(user, meta.auction_order())) {
      // 不是自己的出售单 不该知道出售方ID
      meta.mutable_auction_order()->mutable_auction_order_meta()->clear_user_key();
    }
  }
}

void user_trade_manager::trigger_ticket_heartbeat(rpc::context& ctx) {
  if (!!owner_->get_user_async_jobs_manager().is_async_jobs_task_running()) {
    return;
  }

  if (is_heartbeat_task_running()) {
    return;
  }

  if (!blob_data_cache_.login_init_confirm_data_check()) {
    return;
  }

  if (util::time::time_utility::get_now() < next_ticket_heartbeat_time_ && pending_heartbeat_ticket_.empty() &&
      (pending_heartbeat_ticket_slow_.empty() ||
       util::time::time_utility::get_now() < next_ticket_slow_heartbeat_time_)) {
    return;
  }

  auto invoke_result = rpc::async_invoke(
      ctx, "user_trade_manager.ticket_heartbeat",
      [user_ptr = owner_->shared_from_this()](rpc::context& child_ctx) -> rpc::result_code_type {
        auto reset_task = gsl::finally([&]() {
          if (task_type_trait::get_task_id(user_ptr->get_user_trade_manager().heartbeat_task_) ==
              child_ctx.get_task_context().task_id) {
            task_type_trait::reset_task(user_ptr->get_user_trade_manager().heartbeat_task_);
          }
        });
        int32_t ret = RPC_AWAIT_CODE_RESULT(user_ptr->get_user_async_jobs_manager().wait_for_async_task(child_ctx));
        if (ret != 0) {
          FCTXLOGINFO(*user_ptr, "[TRADE_MARKET] ticket_heartbeat wait_for_async_task failed ret: {}", ret);
          user_ptr->get_user_trade_manager().mark_heartbeat_retry();
          RPC_RETURN_CODE(ret);
        }

        if (util::time::time_utility::get_now() >= user_ptr->get_user_trade_manager().next_ticket_heartbeat_time_) {
          // 全量
          user_ptr->get_user_trade_manager().pending_heartbeat_ticket_.clear();
          user_ptr->get_user_trade_manager().pending_heartbeat_ticket_slow_.clear();
          user_ptr->get_user_trade_manager().next_ticket_heartbeat_time_ =
              util::time::time_utility::get_now() +
              logic_config::me()->get_logic_cfg().trade().order_ticket_subscribe_heartbeat_interval().seconds();
          google::protobuf::RepeatedPtrField<atframework::trade::DTradeOrderHeartbeatData> heartbeat_data;
          user_ptr->get_user_trade_manager().blob_data_cache_.fetch_trade_order_heartbeat_data(heartbeat_data);
          if (heartbeat_data.empty()) {
            RPC_RETURN_CODE(0);
          }
          FCTXLOGINFO(*user_ptr, "[TRADE_MARKET] ticket_heartbeat full");
          ret = RPC_AWAIT_CODE_RESULT(
              user_ptr->get_user_trade_manager().update_order_heartbeat(child_ctx, heartbeat_data));
          if (ret != 0) {
            FCTXLOGINFO(*user_ptr, "[TRADE_MARKET] update_order_heartbeat full failed ret: {}", ret);
          }
          RPC_RETURN_CODE(ret);
        }

        google::protobuf::RepeatedPtrField<atframework::trade::DTradeOrderHeartbeatData> heartbeat_data;
        for (int64_t ticket_id : user_ptr->get_user_trade_manager().pending_heartbeat_ticket_) {
          user_ptr->get_user_trade_manager().pending_heartbeat_ticket_slow_.erase(ticket_id);
          auto ptr = user_ptr->get_user_trade_manager().blob_data_cache_.fetch_order_without_dirty(ticket_id);
          if (ptr == nullptr) {
            continue;
          }
          ptr->fetch_heartbeat_data(*heartbeat_data.Add());
        }
        user_ptr->get_user_trade_manager().pending_heartbeat_ticket_.clear();

        if (util::time::time_utility::get_now() >=
            user_ptr->get_user_trade_manager().next_ticket_slow_heartbeat_time_) {
          user_ptr->get_user_trade_manager().next_ticket_slow_heartbeat_time_ =
              util::time::time_utility::get_now() + logic_config::me()
                                                        ->get_logic_cfg()
                                                        .trade()
                                                        .order_ticket_subscribe_heartbeat_failed_retry_interval()
                                                        .seconds();
          for (int64_t ticket_id : user_ptr->get_user_trade_manager().pending_heartbeat_ticket_slow_) {
            auto ptr = user_ptr->get_user_trade_manager().blob_data_cache_.fetch_order_without_dirty(ticket_id);
            if (ptr == nullptr) {
              continue;
            }
            ptr->fetch_heartbeat_data(*heartbeat_data.Add());
          }
          user_ptr->get_user_trade_manager().pending_heartbeat_ticket_slow_.clear();
        }

        if (!heartbeat_data.empty()) {
          FCTXLOGINFO(*user_ptr, "[TRADE_MARKET] ticket_heartbeat partly");
          ret = RPC_AWAIT_CODE_RESULT(
              user_ptr->get_user_trade_manager().update_order_heartbeat(child_ctx, heartbeat_data));
          if (ret != 0) {
            FCTXLOGINFO(*user_ptr, "[TRADE_MARKET] update_order_heartbeat partly failed ret: {}", ret);
          }
        }
        RPC_RETURN_CODE(ret);
      });

  if (invoke_result.is_error()) {
    FCTXLOGERROR(*owner_, "user_trade_manager ticket_heartbeat failed.res: {}({})", *invoke_result.get_error(),
                 protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));
    return;
  }
  if (invoke_result.is_success() && !task_type_trait::is_exiting(*invoke_result.get_success())) {
    heartbeat_task_ = *invoke_result.get_success();
  }
  FCTXLOGINFO(*owner_, "[TRADE_MARKET] trigger_ticket_heartbeat");
}

void user_trade_manager::mark_heartbeat_retry(int64_t trade_order_ticket_id) {
  if (trade_order_ticket_id == 0) {
    // 全量心跳重试
    next_ticket_heartbeat_time_ =
        std::min(next_ticket_heartbeat_time_,
                 util::time::time_utility::get_now() + logic_config::me()
                                                           ->get_logic_cfg()
                                                           .trade()
                                                           .order_ticket_subscribe_heartbeat_failed_retry_interval()
                                                           .seconds());
  } else {
    auto ptr = blob_data_cache_.fetch_order_without_dirty(trade_order_ticket_id);
    if (ptr == nullptr) {
      return;
    }
    ptr->mark_heartbeat_retry(owner_);
  }
}

void user_trade_manager::mark_heartbeat_retry_slow(int64_t trade_order_ticket_id) {
  auto ptr = blob_data_cache_.fetch_order_without_dirty(trade_order_ticket_id);
  if (ptr == nullptr) {
    return;
  }
  ptr->mark_heartbeat_retry_slow(owner_);
}

void user_trade_ticket_blob::mark_heartbeat_retry(user* user) {
  user->get_user_trade_manager().pending_heartbeat_ticket_.insert(meta().trade_order_ticket_id());
}

void user_trade_ticket_blob::mark_heartbeat_retry_slow(user* user) {
  user->get_user_trade_manager().next_ticket_slow_heartbeat_time_ =
      std::min(user->get_user_trade_manager().next_ticket_slow_heartbeat_time_,
               util::time::time_utility::get_now() + logic_config::me()
                                                         ->get_logic_cfg()
                                                         .trade()
                                                         .order_ticket_subscribe_heartbeat_failed_retry_interval()
                                                         .seconds());
  user->get_user_trade_manager().pending_heartbeat_ticket_slow_.insert(meta().trade_order_ticket_id());
}

void user_trade_ticket_blob::fetch_heartbeat_data(atframework::trade::DTradeOrderHeartbeatData& out) {
  auto ticket_key = out.mutable_ticket_key();
  ticket_key->set_area_code(meta().trade_product_key().area_code());
  ticket_key->set_slot_id(meta().slot_id());
  if (meta().has_auction_order()) {
    ticket_key->set_trade_order_ticket_id(meta().auction_order().auction_order_meta().auction_trade_order_ticket_id());
  } else {
    ticket_key->set_trade_order_ticket_id(meta().trade_order_ticket_id());
  }
  ticket_key->set_order_type(meta().type_case());
  out.set_event_id(meta().event_id());
}

void user_trade_ticket_blob::init_failed_order_statistics(
    util::memory::strong_rc_ptr<std::unordered_map<int32_t, int32_t>> order_statistics) {
  order_statistics_.push_back(order_statistics);
}

void user_trade_ticket_blob::on_ticket_confirm(int32_t count) {
  for (const auto& order_statistics : order_statistics_) {
    (*order_statistics)[meta().trade_product_key().trade_product_id()] -= count;
  }
}

void user_trade_ticket_blob::init_ticket_finish_waiter(
    util::memory::strong_rc_ptr<ticket_finish_waiter_priv_data> priv_data) {
  priv_datas_.push_back(priv_data);
}

void user_trade_ticket_blob::resume_ticket_finish_waiter(rpc::context& ctx) {
  if (priv_datas_.empty()) {
    return;
  }

  auto self_task = task_manager::me()->get_task(ctx.get_task_context().task_id);
  if (task_type_trait::empty(self_task)) {
    priv_datas_.clear();
    return;
  }

  std::vector<util::memory::strong_rc_ptr<ticket_finish_waiter_priv_data>> need_resume;
  for (auto& priv_data : priv_datas_) {
    if (priv_data->await_order_count <= 0) {
      continue;
    }

    --priv_data->await_order_count;
    if (priv_data->await_order_count <= 0) {
      need_resume.push_back(priv_data);
    }
  }

  if (!need_resume.empty()) {
    rpc::async_then(ctx, "ruser_trade_ticket_blobpc.resume_ticket_finish_waiter", self_task, [need_resume]() {
      for (auto& resume_task : need_resume) {
        auto task_inst = task_manager::me()->get_task(resume_task->task_id);
        if (!task_type_trait::empty(task_inst)) {
          dispatcher_resume_data_type callback_data = dispatcher_make_default<dispatcher_resume_data_type>();
          callback_data.message.message_type = reinterpret_cast<uintptr_t>(global_trade_cache_manager::me().get());
          callback_data.message.msg_addr = resume_task.get();
          callback_data.sequence = resume_task->sequence;
          rpc::custom_resume(task_inst, callback_data);
        }
      }
    });
  }

  priv_datas_.clear();
}

void user_trade_manager::fill_publish_data(
    trade_order_publish_data& publish_data, const std::string& bill_no,
    google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>&& origin_cost_item,
    const PROJECT_NAMESPACE_ID::DItemInstance& publish_cost_item, const PROJECT_NAMESPACE_ID::DItemInstance& cost_item,
    const atframework::trade::DTradeMarketProductKey& product_key) {
  publish_data.set_bill_no(bill_no);
  protobuf_move_message(*publish_data.mutable_origin_cost_item(), std::move(origin_cost_item));
  atframework::trade::user_trade_ticket_detail& trade_ticket_detail = *publish_data.mutable_ticket_detail();
  atframework::trade::DTradeOrderTicketDetail& detail_data = *trade_ticket_detail.mutable_detail();
  detail_data.mutable_publisher()->set_user_id(owner_->get_user_id());
  detail_data.mutable_publisher()->set_zone_id(owner_->get_zone_id());
  protobuf_copy_message(*detail_data.mutable_item_data(), cost_item);
  {
    // 此处清除上架的物品不需要的数据 退款时不用这个物品
    detail_data.mutable_item_data()->mutable_item_basic()->clear_position();
  }

  fill_client_profile(*detail_data.mutable_publisher_client_profile());

  atframework::trade::DUserTradeConfirmData& confirmation_data = *trade_ticket_detail.mutable_confirmation_data();
  protobuf_copy_message(*confirmation_data.mutable_cost_item(), cost_item);
  protobuf_copy_message(*confirmation_data.mutable_publish_cost_item(), publish_cost_item);

  atframework::trade::DTradeOrderTicketMeta& meta_data = *detail_data.mutable_meta();
  protobuf_copy_message(*meta_data.mutable_trade_product_key(), product_key);
  meta_data.set_ticket_state(atframework::trade::EN_TRADE_ORDER_TICKET_STATE_UNPROCESSED);
  meta_data.mutable_ticket_publish_timestamp()->set_seconds(util::time::time_utility::get_now());
}

void user_trade_manager::fill_publish_data(
    trade_order_publish_data& publish_data, const std::string& bill_no,
    google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>&& origin_cost_item,
    const PROJECT_NAMESPACE_ID::DItemInstance& publish_cost_item, const PROJECT_NAMESPACE_ID::DItemInstance& cost_item,
    const atframework::trade::DTradeMarketProductKey& product_key,
    const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasicOffset>& auto_receive) {
  fill_publish_data(publish_data, bill_no, std::move(origin_cost_item), publish_cost_item, cost_item, product_key);
  atframework::trade::user_trade_ticket_detail& trade_ticket_detail = *publish_data.mutable_ticket_detail();
  for (auto iter = auto_receive.rbegin(); iter != auto_receive.rend(); ++iter) {
    // 反向存入
    protobuf_copy_message(*trade_ticket_detail.add_auto_receive(), *iter);
  }
}

void user_trade_manager::auto_remove_order(rpc::context& ctx) {
  if (util::time::time_utility::get_now() < next_close_order_auto_removable_timestamp_) {
    return;
  }
  blob_data_cache_.auto_remove_order(ctx);
}

rpc::result_code_type user_trade_manager::auto_bid_ticket(rpc::context& ctx) {
  if (pending_auto_bid_ticket_.empty()) {
    RPC_RETURN_CODE(0);
  }

  std::vector<excel::excel_config_type_traits::shared_ptr<trade_order_publish_data>> pending_auto_bid_ticket;
  pending_auto_bid_ticket.swap(pending_auto_bid_ticket_);

  for (const auto& ticket : pending_auto_bid_ticket) {
    rpc::context::message_holder<atframework::trade::CSTradeBidOrderPublishReq> rpc_req_body{ctx};
    rpc::context::message_holder<atframework::trade::SCTradeBidOrderPublishRsp> rpc_rsp_body{ctx};
    protobuf_copy_message(*rpc_req_body->mutable_auction_ticket_key()->mutable_trade_product_key(),
                          ticket->ticket_detail().detail().meta().trade_product_key());
    rpc_req_body->mutable_auction_ticket_key()->set_slot_id(ticket->ticket_detail().detail().meta().slot_id());
    rpc_req_body->mutable_auction_ticket_key()->set_trade_order_ticket_id(
        ticket->ticket_detail().detail().meta().auction_order().auction_order_meta().auction_trade_order_ticket_id());
    rpc_req_body->set_price(
        static_cast<int32_t>(ticket->ticket_detail().detail().meta().auction_order().bid_order_meta().price()));
    RPC_AWAIT_IGNORE_RESULT(trade_bid_order_publish(ctx, *rpc_req_body, *rpc_rsp_body, true));
  }
  RPC_RETURN_CODE(0);
}

int32_t user_trade_manager::get_item_data_from_basic(
    rpc::context& /*ctx*/, const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>& basics,
    google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance>& out) {
  out.Clear();
  auto& container_group = owner_->get_user_item_container_manager();
  for (const auto& basic : basics) {
    auto container = container_group.find_item_container(basic.position().container_guid());
    if (nullptr == container) {
      return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
    }
    auto entry = container->find_entry(basic);
    if (nullptr == entry || entry->item_instance().item_basic().type_id() != basic.type_id() ||
        entry->item_instance().item_basic().guid() != basic.guid()) {
      return PROJECT_NAMESPACE_ID::EN_ERR_ITEM_NOT_FOUND;
    }
    if (basic.count() <= 0) {
      return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
    }
    // 道具属性来自容器，订单数量必须与实际扣除的数量一致。
    auto* item = out.Add();
    protobuf_copy_message(*item, entry->item_instance());
    item->mutable_item_basic()->set_count(basic.count());
  }
  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

item_operation_checked_sub_request user_trade_manager::has_order_item(rpc::context& ctx,
                                                                      const trade_order_publish_data& publish_data) {
  // 穿戴中的装备不可上架：直接按道具位置里的存储类型判定
  for (const auto& item : publish_data.origin_cost_item()) {
    if (item.position().grid_position().position_type_case() ==
        PROJECT_NAMESPACE_ID::DItemGridPosition::kCharacterEquipment) {
      return user_item_manager::make_check_sub_failed(*owner_,
                                                      PROJECT_NAMESPACE_ID::EN_ERR_TRADE_NOT_ALLOW_SELL_WEARING);
    }
  }

  item_algorithm::ItemOperationSource reason;
  reason.major_reason = PROJECT_NAMESPACE_ID::EN_ITEM_FLOW_REASON_MAJOR_TRADE;
  reason.minor_reason = PROJECT_NAMESPACE_ID::EN_ITEM_FLOW_REASON_MINOR_TRADE_SALES_COST;

  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic> cost_items;
  protobuf_copy_message(cost_items, publish_data.origin_cost_item());
  return owner_->get_user_item_manager().check_sub(ctx, std::move(cost_items), reason);
}

int32_t user_trade_manager::sub_order_item(rpc::context& ctx, item_operation_checked_sub_request&& checked) {
  auto result = checked.do_operation(ctx);
  if (result.error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] deduct order cost failed, error code {} type id {}", result.error_code,
                 result.failed_type_id);
  }
  return result.error_code;
}

void user_trade_manager::fill_client_profile(atframework::trade::DTradeClientProfile& out) {
  out.set_account_type(static_cast<int32_t>(owner_->get_account_info().account_type()));
  out.set_platform_id(static_cast<int32_t>(owner_->get_account_info().channel_id()));
  out.set_device_id(owner_->get_client_info().device_id());
}

int32_t user_trade_manager::check_order_publish(
    const atframework::trade::DTradeMarketProductKey& trade_product_key, int32_t price,
    const PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity& commodity_row) {
  if (!blob_data_cache_.login_init_confirm_data_check()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_USER_INIT;
  }

  if (trade_product_key.area_code() != get_area_code()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_AREA_NOT_MATCH;
  }

  if (price >= global_trade_cache_manager::TRADE_SYSTEM_MAX_PRICE) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRICE_INVAILD;
  }

  // 检查订单是否可以上架
  if (!commodity_row.is_on_shelf()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_ON_SHELF;
  }

  return 0;
}

bool user_trade_manager::is_trade_auction_privilege_unlock(rpc::context& ctx) {
  return ctx.logical_now() >= unlock_trade_auction_privilege_timestamp_;
}

int32_t user_trade_manager::sale_order_vaild_amount() {
  int32_t market_id = global_trade_cache_manager::me()->fetch_market_id();
  if (market_id == 0) {
    return 0;
  }

  auto market_row = excel::get_ExcelTradeMarket_by_id(market_id);
  if (market_row == nullptr) {
    return 0;
  }

  if (market_row->so_amount_limit() == 0) {
    return -1;
  }

  int32_t vaild_amount = market_row->so_amount_limit() - blob_data_cache_.vaild_sale_order_count(market_id);
  if (vaild_amount < 0) {
    vaild_amount = 0;
  }

  return vaild_amount;
}

int32_t user_trade_manager::purchase_order_vaild_amount() {
  int32_t market_id = global_trade_cache_manager::me()->fetch_market_id();
  if (market_id == 0) {
    return 0;
  }

  auto market_row = excel::get_ExcelTradeMarket_by_id(market_id);
  if (market_row == nullptr) {
    return 0;
  }

  if (market_row->po_amount_limit() == 0) {
    return -1;
  }

  int32_t vaild_amount = market_row->po_amount_limit() - blob_data_cache_.vaild_purchase_order_count(market_id);
  if (vaild_amount < 0) {
    vaild_amount = 0;
  }

  return vaild_amount;
}

void user_trade_manager::mark_logic_dirty_notify() {
  if (is_logic_dirty_) {
    return;
  }
  is_logic_dirty_ = true;
  owner_->insert_dirty_handle_if_not_exists(
      reinterpret_cast<uintptr_t>(&is_logic_dirty_), "user_trade_manager_data_cache.mark_logic_dirty_notify",
      [](rpc::context& ctx, user& user, user::dirty_message_container& dirty_message) {
        user_trade_manager& self = user.get_user_trade_manager();
        if (!self.is_logic_dirty_) {
          return;
        }

        if (!dirty_message.user_dirty) {
          dirty_message.user_dirty = gsl::make_unique<PROJECT_NAMESPACE_ID::SCUserDirtyChgSync>();
        }
        if (!dirty_message.user_dirty) {
          return;
        }

        auto output = dirty_message.user_dirty->mutable_dirty_trade_market_logic();
        if (nullptr == output) {
          FCTXLOGERROR(*self.owner_, "malloc dirty message error");
          return;
        }

        self.fetch_logic_data(ctx, *output);
      },
      [](rpc::context&, user& user) { user.get_user_trade_manager().is_logic_dirty_ = false; });
}

void user_trade_manager::random_seed() {
  random_seed_ = atfw::component::random_engine::fast_random_between<uint64_t>(0, UINT64_MAX);
}

void user_trade_manager::search_rule_log(rpc::context& ctx,
                                         const atframework::trade::DTradeOrderTicketSearchRule& search_rule) {
  if (search_rule_has_bound(search_rule)) {
    return;
  }
  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeClientSearch");
}

void user_trade_manager::search_rule_log(rpc::context& ctx,
                                         const atframework::trade::CSTradeProductSearchOrderTicketReq& search_rule) {
  const auto& filter_rule = search_rule.custom_search_rule().filter_rule();
  if (search_rule_has_bound(filter_rule.bound())) {
    return;
  }
  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeClientSearch");
}
int32_t user_trade_manager::is_real_people(rpc::context& ctx) {
  // 账号实名与风控由登录链路保证，交易行侧只做交易权限判断
  if (!is_trade_auction_privilege_unlock(ctx)) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ACCOUNT_BID_FAILED;
  }
  return 0;
}

user_trade_manager::user_trade_manager_data_cache::user_trade_manager_data_cache(user& owner)
    : owner_(&owner), login_init_confirm_data_check_(false) {
  blob_data_version_ = 0;
  confirmation_data_version_ = 0;
}

void user_trade_manager::user_trade_manager_data_cache::init_from_table_data(
    rpc::context& /*ctx*/, const PROJECT_NAMESPACE_ID::table_user& player_table) {
  blob_detail_data_.clear();
  order_type_.clear();
  auction_order_map_.clear();
  trade_order_.clear();

  confirmation_ticket_id_index_.clear();
  merged_confirmation_key_.clear();

  if (player_table.has_trade_blob_data()) {
    for (const auto& trade_ticket_detail : player_table.trade_blob_data().orders()) {
      if (trade_ticket_detail.ticket_detail().detail().meta().trade_order_ticket_id() == 0) {
        continue;
      }

      init_blob_order(trade_ticket_detail);
    }
    blob_data_version_ = player_table.trade_blob_data().data_version();
  }

  if (player_table.has_trade_confirm_blob_data()) {
    for (const auto& order : player_table.trade_confirm_blob_data().orders()) {
      if (order.detail().meta().trade_order_ticket_id() == 0) {
        continue;
      }

      auto ticket_ptr = util::memory::make_strong_rc<user_trade_ticket_blob_t>(order);
      ticket_ptr->mutable_meta()->set_event_id(0);

      init_order(order.detail().meta().trade_order_ticket_id(), ticket_ptr);
      for (const auto& iter : ticket_ptr->mutable_confirmation_data()->pending_receive()) {
        merged_confirmation_key_.insert(iter.first);
        if (iter.second.has_confirmation_data()) {
          confirmation_ticket_id_index_[iter.second.confirmation_data().confirmation().confirmation_key()] =
              order.detail().meta().trade_order_ticket_id();
        } else if (iter.second.has_refund_data()) {
          confirmation_ticket_id_index_[iter.second.refund_data().confirmation_key()] =
              order.detail().meta().trade_order_ticket_id();
        }
      }
      for (int64_t confirmation_key : order.confirmation_data().receive_all_confirmation_key()) {
        merged_confirmation_key_.insert(confirmation_key);
      }
      FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] init_order {} order success",
                   order.detail().meta().trade_order_ticket_id());
    }
    confirmation_data_version_ = player_table.trade_confirm_blob_data().data_version();
  }

  dirty_order_index_.clear();
  dirty_confirmation_index_.clear();
  dirty_confirmation_full_index_.clear();
}

void user_trade_manager::user_trade_manager_data_cache::dump(PROJECT_NAMESPACE_ID::table_user& user,
                                                             bool trade_blob_only) {
  atframework::trade::user_trade_data* trade_data = user.mutable_trade_blob_data();

  for (const auto& trade_order_iter : blob_detail_data_) {
    const auto& trade_order = trade_order_iter.second;
    protobuf_copy_message(*trade_data->mutable_orders()->Add(), *trade_order);
  }

  if (owner_->is_inited()) {
    ++blob_data_version_;
  }
  trade_data->set_data_version(blob_data_version_);

  if (!trade_blob_only) {
    atframework::trade::user_trade_confirm_data* trade_confirm_data = user.mutable_trade_confirm_blob_data();
    for (const auto& trade_order_iter : trade_order_) {
      const auto& trade_order = trade_order_iter.second;
      for (const auto& data : trade_order.purchase_data_.order_by_time_) {
        protobuf_copy_message(*trade_confirm_data->mutable_orders()->Add(), data.second->blob());
      }
      for (const auto& data : trade_order.sale_data_.order_by_time_) {
        protobuf_copy_message(*trade_confirm_data->mutable_orders()->Add(), data.second->blob());
      }
    }

    if (owner_->is_inited() && login_init_confirm_data_check_) {
      // 同步data_version
      confirmation_data_version_ = blob_data_version_;
    }
    trade_confirm_data->set_data_version(confirmation_data_version_);
  }
}

void user_trade_manager::user_trade_manager_data_cache::on_saved() {
  if (!pending_set_ttl_.empty()) {
    rpc::context ctx{rpc::context::create_without_task()};
    auto invoke_result = rpc::async_invoke(
        ctx, "user_trade_manager.user_trade_manager_data_cache on_saved set ttl",
        [user_ptr = owner_->shared_from_this()](rpc::context& child_ctx) -> rpc::result_code_type {
          std::vector<std::pair<int32_t, int64_t>> pending_set_ttl;
          pending_set_ttl.swap(user_ptr->get_user_trade_manager().blob_data_cache_.pending_set_ttl_);
          for (const auto& data : pending_set_ttl) {
            auto ttl_duration = excel::get_const_config().trade_order_detail_ttl();
            uint64_t ttl_second = ttl_duration.seconds() > 0
                                      ? static_cast<uint64_t>(ttl_duration.seconds())
                                      : static_cast<uint64_t>(util::time::time_utility::DAY_SECONDS * 7);
            int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::set_ttl(
                child_ctx, logic_config::me()->get_deployment_environment_name(), data.first, data.second, ttl_second));
            if (ret != 0 && ret != PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
              FWLOGERROR("user_trade_manager.user_trade_manager_data_cache on_saved set ttl : {}", ret);
            }
          }
          RPC_RETURN_CODE(0);
        });
    if (invoke_result.is_error()) {
      FWLOGERROR("user_trade_manager::user_trade_manager_data_cache::on_saved invoke_result error {}:{}",
                 *invoke_result.get_error(), protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));
    }
  }
}

void user_trade_manager::user_trade_manager_data_cache::login_init_remove_invalid_order(rpc::context& ctx) {
  auto_remove_order(ctx);
}

void user_trade_manager::user_trade_manager_data_cache::login_init_confirm_data_check(rpc::context& ctx) {
  // 检查Version
  if (blob_data_version_ != confirmation_data_version_) {
    FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserLoginFixData");

    FCTXLOGWARNING(*owner_, "[TRADE_MARKET] login_init_confirm_data_check data_version not match");
  }

  std::set<int64_t> fix_order_id;

  for (const auto& trade_order_iter : blob_detail_data_) {
    int64_t trade_order_ticket_id = trade_order_iter.second->ticket_detail().detail().meta().trade_order_ticket_id();
    auto iter = order_type_.find(trade_order_ticket_id);
    if (iter != order_type_.end()) {
      continue;
    }
    FCTXLOGWARNING(*owner_, "[TRADE_MARKET] login_init_confirm_data_check blob exist but confirm not exist:({})",
                   trade_order_ticket_id);
    // blob存在 但confirm里不存在的订单
    fix_order_id.insert(trade_order_ticket_id);
  }

  // 尝试补扣
  for (int64_t trade_order_ticket_id : fix_order_id) {
    auto blob_detail_data_ptr = blob_detail_data_[trade_order_ticket_id];

    // 检查是否足够
    auto has_ret = owner_->get_user_trade_manager().has_order_item(ctx, *blob_detail_data_ptr);
    if (has_ret.get_check_result().error_code == PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      // 补扣
      int32_t ret = owner_->get_user_trade_manager().sub_order_item(ctx, std::move(has_ret));
      if (ret == 0) {
        // 补扣成功 重新发布
        owner_->get_user_trade_manager().publish_order_update_cache(ctx, std::move(*blob_detail_data_ptr));
        continue;
      }
    }

    // 补扣失败
    FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserLoginFixDataFailed");

    // 清除Blob订单
    remove_blob_order(trade_order_ticket_id);
    // 设置TTL
    append_pending_set_ttl(blob_detail_data_ptr->ticket_detail().detail().meta());

    if (blob_detail_data_ptr->ticket_detail().detail().meta().has_auction_order() &&
        user_trade_manager::is_auction_purchase(
            owner_, blob_detail_data_ptr->ticket_detail().detail().meta().auction_order())) {
      // 竞拍买单不能取消
      continue;
    }
    // 强制取消订单
    auto invoke_result =
        rpc::async_invoke(ctx, "user_trade_manager.login_init_confirm_data_check",
                          [user_ptr = owner_->shared_from_this(),
                           ptr = blob_detail_data_ptr](rpc::context& child_ctx) -> rpc::result_code_type {
                            int32_t child_res = 0;
                            int32_t child_ret = RPC_AWAIT_CODE_RESULT(user_ptr->get_user_trade_manager().cancel_order(
                                child_ctx, ptr->ticket_detail().detail().meta(), child_res, false));
                            FCTXLOGWARNING(*user_ptr, "[TRADE_MARKET] login_init_confirm_data_check cancel_order:({})",
                                           ptr->ticket_detail().detail().meta().trade_order_ticket_id());
                            if (child_ret == 0) {
                              child_res = child_ret;
                            }
                            RPC_RETURN_CODE(child_ret);
                          });

    if (invoke_result.is_error()) {
      FCTXLOGERROR(*owner_, "user_trade_manager login_init_confirm_data_check failed.res: {}({})",
                   *invoke_result.get_error(), protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));
    }
  }

  for (const auto& order_iter : order_type_) {
    auto ticket_ptr = fetch_order_without_dirty(order_iter.first);
    if (ticket_ptr == nullptr) {
      continue;
    }
    // 修复性退款
    ticket_refund(ctx, ticket_ptr);
  }

  login_init_confirm_data_check_ = true;
  confirmation_data_version_ = blob_data_version_;
  owner_->get_user_trade_manager().on_login_init_confirm_data_check(ctx);
}

void user_trade_manager::user_trade_manager_data_cache::login_init_remove_limit_order(rpc::context&) {
  for (auto& trade_order_iter : trade_order_) {
    trade_order_iter.second.sale_data_.remove_limit_order(owner_, trade_order_iter.first, ticket_type::kTicketTypeSale);
    trade_order_iter.second.purchase_data_.remove_limit_order(owner_, trade_order_iter.first,
                                                              ticket_type::kTicketTypePurchase);
  }
}

user_trade_ticket_blob_ptr_t user_trade_manager::user_trade_manager_data_cache::publish_orders(
    rpc::context& /*ctx*/, trade_order_publish_data&& trade_ticket) {
  int64_t trade_order_ticket_id = trade_ticket.ticket_detail().detail().meta().trade_order_ticket_id();
  // 注册Blob
  init_blob_order(trade_ticket);
  // 注册Confirmation 且需要删除多出订单
  auto ticket_ptr =
      util::memory::make_strong_rc<user_trade_ticket_blob_t>(std::move(*trade_ticket.mutable_ticket_detail()));
  init_order(trade_order_ticket_id, ticket_ptr, true);
  // 仅有发布时需要
  mark_confirmation_full_dirty_notify(trade_order_ticket_id);
  return ticket_ptr;
}

user_trade_ticket_blob_ptr_t user_trade_manager::user_trade_manager_data_cache::fetch_order_without_dirty(
    int64_t trade_order_ticket_id) {
  auto iter = order_type_.find(trade_order_ticket_id);
  if (iter == order_type_.end()) {
    return nullptr;
  }

  auto& trade_order = trade_order_[iter->second.market_id_];
  trade_order_data* ticket_data_ptr = nullptr;
  switch (iter->second.type_) {
    case ticket_type::kTicketTypeSale: {
      ticket_data_ptr = &trade_order.sale_data_;
      break;
    }
    case ticket_type::kTicketTypePurchase: {
      ticket_data_ptr = &trade_order.purchase_data_;
      break;
    }
    default: {
      break;
    }
  }
  if (ticket_data_ptr == nullptr) {
    return nullptr;
  }

  switch (iter->second.status_) {
    case ticket_type_status::kTicketTypeStatusVaild: {
      return ticket_data_ptr->vaild_orders_[trade_order_ticket_id];
    }
    case ticket_type_status::kTicketTypeStatusClose: {
      return ticket_data_ptr->close_orders_[trade_order_ticket_id];
    }
    case ticket_type_status::kTicketTypeStatusAutoRemove: {
      return ticket_data_ptr->auto_removable_orders_[trade_order_ticket_id];
    }
    default: {
      break;
    }
  }

  return nullptr;
}

size_t user_trade_manager::user_trade_manager_data_cache::fetch_map_order_size(int64_t trade_order_ticket_id) {
  auto iter = auction_order_map_.find(trade_order_ticket_id);
  if (iter == auction_order_map_.end()) {
    return 0;
  }

  return iter->second.size();
}

user_trade_ticket_blob_ptr_t user_trade_manager::user_trade_manager_data_cache::fetch_first_map_order_without_dirty(
    int64_t trade_order_ticket_id) {
  auto iter = auction_order_map_.find(trade_order_ticket_id);
  if (iter == auction_order_map_.end()) {
    return nullptr;
  }

  if (iter->second.empty()) {
    return nullptr;
  }

  return fetch_order_without_dirty(*iter->second.begin());
}

const std::set<int64_t>& user_trade_manager::user_trade_manager_data_cache::fetch_all_map_order_without_dirty(
    int64_t trade_order_ticket_id) {
  static std::set<int64_t> empty;
  auto iter = auction_order_map_.find(trade_order_ticket_id);
  if (iter == auction_order_map_.end()) {
    return empty;
  }

  return iter->second;
}

bool user_trade_manager::user_trade_manager_data_cache::is_ticket_vaild(int64_t trade_order_ticket_id) {
  auto iter = order_type_.find(trade_order_ticket_id);
  if (iter == order_type_.end()) {
    return false;
  }

  switch (iter->second.status_) {
    case ticket_type_status::kTicketTypeStatusVaild:
    case ticket_type_status::kTicketTypeStatusClose: {
      return true;
    }
    default: {
      break;
    }
  }
  return false;
}

void trade_order_data::fetch_orders(
    user* owner_, google::protobuf::RepeatedPtrField<atframework::trade::DTradeMetaConfirmation>& order) const {
  for (const auto& data : vaild_orders_) {
    auto& ptr = *order.Add();
    protobuf_copy_message(*ptr.mutable_meta(), data.second->meta());
    protobuf_copy_message(*ptr.mutable_confirmation(), data.second->confirmation_data());
    user_trade_manager::clear_client_meta_data(owner_, *ptr.mutable_meta());
  }

  for (const auto& data : close_orders_) {
    auto& ptr = *order.Add();
    protobuf_copy_message(*ptr.mutable_meta(), data.second->meta());
    protobuf_copy_message(*ptr.mutable_confirmation(), data.second->confirmation_data());
    user_trade_manager::clear_client_meta_data(owner_, *ptr.mutable_meta());
  }

  for (const auto& data : auto_removable_orders_) {
    auto& ptr = *order.Add();
    protobuf_copy_message(*ptr.mutable_meta(), data.second->meta());
    protobuf_copy_message(*ptr.mutable_confirmation(), data.second->confirmation_data());
    user_trade_manager::clear_client_meta_data(owner_, *ptr.mutable_meta());
  }
}

void user_trade_manager::user_trade_manager_data_cache::fetch_orders(
    int32_t market_id, google::protobuf::RepeatedPtrField<atframework::trade::DTradeMetaConfirmation>& order) const {
  auto iter = trade_order_.find(market_id);
  if (iter == trade_order_.end()) {
    return;
  }

  iter->second.sale_data_.fetch_orders(owner_, order);
  iter->second.purchase_data_.fetch_orders(owner_, order);
}

bool user_trade_manager::user_trade_manager_data_cache::has_ticket_order(int64_t trade_order_ticket_id) {
  return order_type_.find(trade_order_ticket_id) != order_type_.end();
}

int32_t user_trade_manager::user_trade_manager_data_cache::ticket_delete(int64_t trade_order_ticket_id) {
  auto iter = order_type_.find(trade_order_ticket_id);
  if (iter == order_type_.end()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_CACHE_NOT_FOUND;
  }
  if (iter->second.status_ == ticket_type_status::kTicketTypeStatusVaild) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_NOT_FINSIH;
  }

  remove_order(trade_order_ticket_id);
  return 0;
}

void user_trade_manager::user_trade_manager_data_cache::ticket_try_delete(user_trade_ticket_blob_ptr_t order_ticket) {
  int32_t res = ticket_delete(order_ticket->meta().trade_order_ticket_id());
  FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] ticket_try_delete ticket {} res {}",
               order_ticket->meta().trade_order_ticket_id(), res);
  if (res != 0) {
    order_ticket->set_auto_remove(true);
  }
}

void user_trade_manager::user_trade_manager_data_cache::fetch_trade_order_heartbeat_data(
    google::protobuf::RepeatedPtrField<atframework::trade::DTradeOrderHeartbeatData>& heartbeat_data) const {
  std::map<int64_t, atframework::trade::DTradeOrderHeartbeatData> bids_heartbeat;

  for (const auto& trade_order_iter : trade_order_) {
    const auto& trade_order = trade_order_iter.second;
    for (const auto& iter : trade_order.sale_data_.vaild_orders_) {
      if (iter.second->meta().ticket_state() >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
        continue;
      }
      iter.second->fetch_heartbeat_data(*heartbeat_data.Add());
    }
    for (const auto& iter : trade_order.purchase_data_.vaild_orders_) {
      if (iter.second->meta().ticket_state() >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
        continue;
      }
      if (iter.second->meta().has_auction_order()) {
        int64_t event_id = iter.second->meta().event_id();
        auto& heartbeat =
            bids_heartbeat[iter.second->meta().auction_order().auction_order_meta().auction_trade_order_ticket_id()];
        if (heartbeat.ticket_key().trade_order_ticket_id() != 0 && heartbeat.event_id() != event_id) {
          event_id = std::min(event_id, heartbeat.event_id());
        }
        iter.second->fetch_heartbeat_data(heartbeat);
        heartbeat.set_event_id(event_id);
      } else {
        iter.second->fetch_heartbeat_data(*heartbeat_data.Add());
      }
    }
  }

  for (auto& heartbeat : bids_heartbeat) {
    protobuf_move_message(*heartbeat_data.Add(), std::move(heartbeat.second));
  }
}

void user_trade_manager::user_trade_manager_data_cache::receive_order_update_auction_meta(
    rpc::context& ctx, int64_t trade_order_ticket_id, const atframework::trade::DTradeOrderTicketMeta& meta) {
  if (meta.trade_order_ticket_id() != trade_order_ticket_id) {
    FCTXLOGERROR(*owner_,
                 "[TRADE_MARKET] receive_order_update_auction_meta meta trade_order_ticket_id not match {} : {}",
                 meta.trade_order_ticket_id(), trade_order_ticket_id);
    return;
  }

  if (user_trade_manager::is_auction_sales(owner_, meta.auction_order())) {
    // 卖单
    receive_order_update_meta(ctx, trade_order_ticket_id, meta);
  } else {
    // 买单
    auto auction_order_map_iter = auction_order_map_.find(trade_order_ticket_id);
    if (auction_order_map_iter == auction_order_map_.end()) {
      FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_update_auction_meta auction_order_map_ not found {}",
                   trade_order_ticket_id);
      return;
    }

    std::set<int64_t> bid_ids = auction_order_map_iter->second;
    for (int64_t bid_id : bid_ids) {
      auto ticket_ptr = fetch_order_without_dirty(bid_id);
      if (ticket_ptr == nullptr) {
        FCTXLOGINFO(*owner_, "[TRADE_MARKET] receive_order_update_auction_meta fetch_order_without_dirty not found {}",
                    bid_id);
        continue;
      }

      atframework::trade::DTradeOrderTicketMeta fake_meta;
      protobuf_copy_message(fake_meta, meta);
      // 自己的订单发布时间
      protobuf_copy_message(*fake_meta.mutable_ticket_publish_timestamp(),
                            ticket_ptr->meta().ticket_publish_timestamp());
      fake_meta.set_trade_order_ticket_id(bid_id);

      if (user_trade_manager::is_auction_purchase(owner_, meta.auction_order(), bid_id)) {
        // 订单竞拍成功
        // 取消自动删除
        ticket_ptr->set_auto_remove(false);
        receive_order_update_meta(ctx, bid_id, fake_meta);
      } else {
        // 失败的竞拍单 改变为过期
        protobuf_copy_message(*fake_meta.mutable_auction_order()->mutable_bid_order_meta(),
                              ticket_ptr->meta().auction_order().bid_order_meta());
        fake_meta.set_ticket_state(atframework::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION);
        receive_order_update_meta(ctx, bid_id, fake_meta, true);
      }
    }
  }
}

void user_trade_manager::user_trade_manager_data_cache::receive_order_update_auction_detail(
    rpc::context& ctx, int64_t trade_order_ticket_id, const atframework::trade::DTradeOrderTicketDetail& detail_data) {
  // 拍卖单
  if (user_trade_manager::is_auction_sales(owner_, detail_data.meta().auction_order())) {
    // 卖单
    receive_order_update_detail(ctx, trade_order_ticket_id, detail_data);
  } else {
    // 买单
    auto auction_order_map_iter = auction_order_map_.find(trade_order_ticket_id);
    if (auction_order_map_iter == auction_order_map_.end()) {
      FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_update_auction_detail auction_order_map_ not found {}",
                   trade_order_ticket_id);
      return;
    }

    std::set<int64_t> bid_ids = auction_order_map_iter->second;
    for (int64_t bid_id : bid_ids) {
      auto ticket_ptr = fetch_order_without_dirty(bid_id);
      if (ticket_ptr == nullptr) {
        FCTXLOGINFO(*owner_,
                    "[TRADE_MARKET] receive_order_update_auction_detail fetch_order_without_dirty not found {}",
                    bid_id);
        continue;
      }

      if (user_trade_manager::is_auction_purchase(owner_, detail_data.meta().auction_order(), bid_id)) {
        // 订单竞拍成功
        // 取消自动删除
        ticket_ptr->set_auto_remove(false);
        atframework::trade::DTradeOrderTicketDetail fake_snapshot;
        protobuf_copy_message(fake_snapshot, detail_data);
        // 将自己的竞拍单号填入
        fake_snapshot.mutable_meta()->set_trade_order_ticket_id(bid_id);
        // 自己的订单发布时间
        protobuf_copy_message(*fake_snapshot.mutable_meta()->mutable_ticket_publish_timestamp(),
                              ticket_ptr->meta().ticket_publish_timestamp());
        receive_order_update_detail(ctx, bid_id, fake_snapshot);
      } else {
        // 检查一下是否需要重新出价
        check_auto_recover_bid(ticket_ptr, detail_data.meta());

        // 失败的竞拍单 改变为过期
        atframework::trade::DTradeOrderTicketMeta fake_meta;
        protobuf_copy_message(fake_meta, detail_data.meta());
        protobuf_copy_message(*fake_meta.mutable_auction_order()->mutable_bid_order_meta(),
                              ticket_ptr->meta().auction_order().bid_order_meta());
        protobuf_copy_message(*fake_meta.mutable_ticket_publish_timestamp(),
                              ticket_ptr->meta().ticket_publish_timestamp());
        fake_meta.set_ticket_state(atframework::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION);
        fake_meta.set_trade_order_ticket_id(bid_id);
        receive_order_update_meta(ctx, bid_id, fake_meta);
      }
    }
  }
}

void user_trade_manager::user_trade_manager_data_cache::receive_order_update_meta(
    rpc::context& ctx, int64_t trade_order_ticket_id, const atframework::trade::DTradeOrderTicketMeta& meta,
    bool ignore_state) {
  if (meta.trade_order_ticket_id() != trade_order_ticket_id) {
    FCTXLOGERROR(*owner_,
                 "[TRADE_MARKET] receive_order_update_meta detail_data trade_order_ticket_id not match {} : {}",
                 meta.trade_order_ticket_id(), trade_order_ticket_id);
    return;
  }

  auto ticket_ptr = fetch_order_without_dirty(trade_order_ticket_id);
  if (ticket_ptr == nullptr) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_update_meta fetch_order_without_dirty not found {}",
                 trade_order_ticket_id);
    return;
  }

  if (meta.ticket_state() == atframework::trade::EN_TRADE_ORDER_TICKET_STATE_NOT_FOUND) {
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] receive_order_update_meta EN_TRADE_ORDER_TICKET_STATE_NOT_FOUND {}",
                trade_order_ticket_id);
    ticket_not_found(ctx, trade_order_ticket_id);
    return;
  }

  receive_order_update_inner(ctx, trade_order_ticket_id, meta, ignore_state);
  return;
}

void user_trade_manager::user_trade_manager_data_cache::receive_order_update_detail(
    rpc::context& ctx, int64_t trade_order_ticket_id, const atframework::trade::DTradeOrderTicketDetail& detail_data) {
  auto ticket_ptr = fetch_order_without_dirty(trade_order_ticket_id);
  if (ticket_ptr == nullptr) {
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] receive_order_update_detail fetch_order_without_dirty not found {}",
                trade_order_ticket_id);
    return;
  }

  if (detail_data.meta().trade_order_ticket_id() != trade_order_ticket_id) {
    FCTXLOGERROR(*owner_,
                 "[TRADE_MARKET] receive_order_update_detail detail_data trade_order_ticket_id not match {} : {}",
                 detail_data.meta().trade_order_ticket_id(), trade_order_ticket_id);
    return;
  }

  // 先处理成交单
  atframework::trade::EnTradeOrderTicketState ticket_state = ticket_ptr->meta().ticket_state();
  if (ticket_state >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] receive_order_update_detail ticket {} state {} already done",
                 trade_order_ticket_id, static_cast<int32_t>(ticket_state));
  } else {
    for (const auto& confirmation_data : detail_data.confirmation()) {
      receive_order_confirmation(ctx, ticket_ptr, confirmation_data.second);
    }
  }

  receive_order_update_meta(ctx, trade_order_ticket_id, detail_data.meta());
}

void user_trade_manager::user_trade_manager_data_cache::receive_order_update_event_log(
    rpc::context& ctx, user_trade_ticket_blob_ptr_t ticket_ptr,
    const atframework::trade::DTradeOrderTicketEventLog& event_data) {
  int64_t trade_order_ticket_id = ticket_ptr->meta().trade_order_ticket_id();
  if (ticket_ptr->meta().ticket_state() >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] receive_order_update_event_log ticket {} state {} already done",
                 trade_order_ticket_id, static_cast<int32_t>(ticket_ptr->meta().ticket_state()));
    return;
  }

  int64_t event_id = event_data.event_id();
  if (event_id == -1) {
    event_id = ticket_ptr->detail().meta().event_id() + 1;
  }

  if (event_data.has_state()) {
    atframework::trade::DTradeOrderTicketMeta update_data;
    protobuf_copy_message(update_data, ticket_ptr->meta());
    update_data.set_event_id(event_id);

    // 所有订单类型都支持仅状态变化
    if (!ticket_ptr->meta().has_auction_order()) {
      update_data.set_ticket_state(event_data.state().state());
    } else {
      // 竞拍特殊处理
      // 只有买方或者卖方单才能处理
      if (user_trade_manager::is_auction_sales(owner_, ticket_ptr->meta().auction_order())) {
        update_data.set_ticket_state(event_data.state().state());
      } else if (user_trade_manager::is_auction_purchase(owner_, ticket_ptr->meta().auction_order(),
                                                         trade_order_ticket_id)) {
        update_data.set_ticket_state(event_data.state().state());
      }
    }
    // 通过Log更新meta 需要一次性处理
    receive_order_update_inner(ctx, trade_order_ticket_id, update_data);
  } else if (event_data.has_confirmation()) {
    // 所有订单类型都支持成交单
    if (!ticket_ptr->meta().has_auction_order()) {
      receive_order_confirmation(ctx, ticket_ptr, event_data.confirmation().confirmation());
    } else {
      // 竞拍特殊处理
      // 只有买方或者卖方单才能处理
      if (user_trade_manager::is_auction_sales(owner_, ticket_ptr->meta().auction_order())) {
        receive_order_confirmation(ctx, ticket_ptr, event_data.confirmation().confirmation());
      } else if (user_trade_manager::is_auction_purchase(owner_, ticket_ptr->meta().auction_order(),
                                                         trade_order_ticket_id)) {
        receive_order_confirmation(ctx, ticket_ptr, event_data.confirmation().confirmation());
      }
    }

    atframework::trade::DTradeOrderTicketMeta update_data;
    protobuf_copy_message(update_data, ticket_ptr->meta());
    update_data.set_event_id(event_id);
    // 通过Log更新meta 需要一次性处理
    receive_order_update_inner(ctx, trade_order_ticket_id, update_data);
  } else if (event_data.has_auction()) {
    atframework::trade::DTradeOrderTicketMeta update_data;
    protobuf_copy_message(update_data, ticket_ptr->meta());
    update_data.set_event_id(event_id);

    // 仅竞拍支持
    if (!ticket_ptr->meta().has_auction_order()) {
      FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_update_event_log {} receive auction by order not match",
                   trade_order_ticket_id);
      return;
    }
    protobuf_copy_message(*update_data.mutable_auction_order()->mutable_bid_order_meta(),
                          event_data.auction().bid_meta());
    update_data.mutable_auction_order()->mutable_auction_order_meta()->set_current_price(
        event_data.auction().current_price());

    if (user_trade_manager::is_auction_sales(owner_, update_data.auction_order())) {
      // 自己为卖家
      receive_order_update_inner(ctx, trade_order_ticket_id, update_data);
    } else if (user_trade_manager::is_auction_purchase(owner_, update_data.auction_order(), trade_order_ticket_id)) {
      // 竞拍成功
      receive_order_update_inner(ctx, trade_order_ticket_id, update_data);
    } else {
      // 竞拍失败
      // 检查一下是否需要重新出价
      check_auto_recover_bid(ticket_ptr, update_data);
      // 复原BID数据
      protobuf_copy_message(*update_data.mutable_auction_order()->mutable_bid_order_meta(),
                            ticket_ptr->meta().auction_order().bid_order_meta());
      // 改变为过期
      update_data.set_ticket_state(atframework::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION);
      receive_order_update_inner(ctx, trade_order_ticket_id, update_data);
    }
  }
}

void user_trade_manager::user_trade_manager_data_cache::receive_order_update_event_logs(
    rpc::context& ctx, int64_t trade_order_ticket_id,
    const google::protobuf::RepeatedPtrField<atframework::trade::DTradeOrderTicketEventLog>& event_data) {
  auto auction_order_map_iter = auction_order_map_.find(trade_order_ticket_id);
  if (auction_order_map_iter == auction_order_map_.end()) {
    auto ticket_ptr = fetch_order_without_dirty(trade_order_ticket_id);
    if (ticket_ptr == nullptr) {
      FCTXLOGINFO(*owner_, "[TRADE_MARKET] receive_order_update_event_logs fetch_order_without_dirty not found {}",
                  trade_order_ticket_id);
      return;
    }
    if (ticket_ptr->meta().event_id() == 0) {
      FCTXLOGWARNING(*owner_,
                     "[TRADE_MARKET] receive_order_update_event_logs {} event_id zero, can't receive event log",
                     trade_order_ticket_id);
      ticket_ptr->mark_heartbeat_retry(owner_);
      return;
    }
    for (const auto& event_log : event_data) {
      receive_order_update_event_log(ctx, ticket_ptr, event_log);
    }
  } else {
    std::set<int64_t> bid_ids = auction_order_map_iter->second;
    for (int64_t bid_id : bid_ids) {
      auto ticket_ptr = fetch_order_without_dirty(bid_id);
      if (ticket_ptr == nullptr) {
        FCTXLOGINFO(*owner_, "[TRADE_MARKET] receive_order_update_event_logs fetch_order_without_dirty not found {}",
                    bid_id);
        continue;
      }
      if (ticket_ptr->meta().event_id() == 0) {
        FCTXLOGWARNING(*owner_,
                       "[TRADE_MARKET] receive_order_update_event_logs {} event_id zero, can't receive event log",
                       bid_id);
        ticket_ptr->mark_heartbeat_retry(owner_);
        continue;
      }
      for (const auto& event_log : event_data) {
        receive_order_update_event_log(ctx, ticket_ptr, event_log);
      }
    }
  }
}

void user_trade_manager::user_trade_manager_data_cache::ticket_not_found(rpc::context& ctx,
                                                                         int64_t trade_order_ticket_id) {
  auto ticket_ptr = fetch_order_without_dirty(trade_order_ticket_id);
  if (ticket_ptr == nullptr) {
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] ticket_not_found fetch_order_without_dirty not found {}",
                trade_order_ticket_id);
    return;
  }

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserOrderNotFound");

  atframework::trade::DTradeOrderTicketEventLog event_log;
  event_log.set_event_id(-1);
  event_log.mutable_state()->set_bid_order_ticket_id(trade_order_ticket_id);
  event_log.mutable_state()->set_state(atframework::trade::EN_TRADE_ORDER_TICKET_STATE_NOT_FOUND);
  receive_order_update_event_log(ctx, ticket_ptr, event_log);
}

void user_trade_manager::user_trade_manager_data_cache::ticket_clear_event_id(rpc::context& ctx,
                                                                              int64_t trade_order_ticket_id) {
  auto ticket_ptr = fetch_order_without_dirty(trade_order_ticket_id);
  if (ticket_ptr == nullptr) {
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] receive_order_update ticket_clear_event_id not found {}",
                trade_order_ticket_id);
    return;
  }

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserOrderClearEventId");

  ticket_ptr->mutable_meta()->set_event_id(0);
}

int32_t user_trade_manager::user_trade_manager_data_cache::vaild_sale_order_count(int32_t market_id) const {
  auto iter = trade_order_.find(market_id);
  if (iter == trade_order_.end()) {
    return 0;
  }
  return static_cast<int32_t>(iter->second.sale_data_.vaild_orders_.size() +
                              iter->second.sale_data_.close_orders_.size());
}

int32_t user_trade_manager::user_trade_manager_data_cache::vaild_purchase_order_count(int32_t market_id) const {
  auto iter = trade_order_.find(market_id);
  if (iter == trade_order_.end()) {
    return 0;
  }
  return static_cast<int32_t>(iter->second.purchase_data_.vaild_orders_.size() +
                              iter->second.purchase_data_.close_orders_.size());
}

void trade_order_data::auto_remove_order(user* owner_, int32_t market_id) {
  std::vector<user_trade_ticket_blob_ptr_t> update_tickets;
  time_t now = util::time::time_utility::get_now();

  if (util::time::time_utility::get_now() >= close_order_auto_removable_timestamp_) {
    close_order_auto_removable_timestamp_ = INT64_MAX;
    // 寻找每个订单
    for (const auto& order : close_orders_) {
      if (now < order.second->auto_removable_timestamp()) {
        // 还没过期
        // 直接用缓存更新
        close_order_auto_removable_timestamp_ =
            std::min(close_order_auto_removable_timestamp_, order.second->auto_removable_timestamp());
        continue;
      }
      update_tickets.push_back(order.second);
    }
  }
  owner_->get_user_trade_manager().next_close_order_auto_removable_timestamp_ =
      std::min(owner_->get_user_trade_manager().next_close_order_auto_removable_timestamp_,
               close_order_auto_removable_timestamp_);

  for (const auto& ticket : update_tickets) {
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] auto_remove_order market {} update order {}", market_id,
                ticket->meta().trade_order_ticket_id());
    owner_->get_user_trade_manager().blob_data_cache_.update_order_status(ticket);
  }
  FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] auto_remove_order current:{} total:{}", close_order_auto_removable_timestamp_,
               owner_->get_user_trade_manager().next_close_order_auto_removable_timestamp_);
}

void user_trade_manager::user_trade_manager_data_cache::auto_remove_order(rpc::context&) {
  owner_->get_user_trade_manager().next_close_order_auto_removable_timestamp_ = INT64_MAX;

  for (auto& order_datas : trade_order_) {
    order_datas.second.sale_data_.auto_remove_order(owner_, order_datas.first);
    order_datas.second.purchase_data_.auto_remove_order(owner_, order_datas.first);
  }
}

void trade_order_data::remove_limit_order(user* owner_, int32_t market_id, ticket_type type) {
  size_t order_history_limit = 0;
  auto market_row = excel::get_ExcelTradeMarket_by_id(market_id);
  order_history_limit = static_cast<size_t>(excel::get_const_config().trade_market_user_max_history_order());
  if (market_row) {
    if (type == ticket_type::kTicketTypeSale) {
      order_history_limit = static_cast<size_t>(market_row->so_amount_limit());
    } else {
      order_history_limit = static_cast<size_t>(market_row->po_amount_limit());
    }
  }

  if (order_by_time_.size() > order_history_limit) {
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] remove_limit_order history overflow size: {} order_history_limit: {}",
                order_by_time_.size(), order_history_limit);
    // 清理多余数据
    auto iter = order_by_time_.begin();
    while (order_by_time_.size() > order_history_limit && iter != order_by_time_.end() &&
           !auto_removable_orders_.empty()) {
      int64_t trade_order_ticket_id = iter->second->meta().trade_order_ticket_id();
      if (auto_removable_orders_.find(trade_order_ticket_id) == auto_removable_orders_.end()) {
        ++iter;
        continue;
      }

      if (!owner_->get_user_trade_manager().blob_data_cache_.is_ticket_close(*iter->second)) {
        FCTXLOGERROR(*owner_, "[TRADE_MARKET] remove_limit_order remove order but ticket not close {}",
                     trade_order_ticket_id);
        ++iter;
        continue;
      }
      ++iter;
      owner_->get_user_trade_manager().blob_data_cache_.remove_order(trade_order_ticket_id);
    }
  }
}

void user_trade_manager::user_trade_manager_data_cache::check_auto_recover_bid(
    const user_trade_ticket_blob_ptr_t& ticket_ptr, const atframework::trade::DTradeOrderTicketMeta& update_meta) {
  if (update_meta.event_id() <= ticket_ptr->meta().event_id()) {
    return;
  }

  if (!ticket_ptr->meta().has_auction_order() ||
      !user_trade_manager::is_auction_purchase(owner_, ticket_ptr->meta().auction_order())) {
    return;
  }

  if (ticket_ptr->meta().ticket_state() >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION ||
      ticket_ptr->meta().ticket_state() < atframework::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE) {
    return;
  }

  if (ticket_ptr->meta().auction_order().bid_order_meta().price() >
      update_meta.auction_order().bid_order_meta().price()) {
    // 自己的竞拍单之前领先
    // 更新进来的价格比自己低
    // 出现数据回滚 尝试重新出价
    auto ticket_iter = blob_detail_data_.find(ticket_ptr->meta().trade_order_ticket_id());
    if (ticket_iter != blob_detail_data_.end()) {
      FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] check_auto_recover_bid auto recover bid {} auction {}",
                   ticket_iter->second->ticket_detail().detail().meta().trade_order_ticket_id(),
                   ticket_iter->second->ticket_detail()
                       .detail()
                       .meta()
                       .auction_order()
                       .auction_order_meta()
                       .auction_trade_order_ticket_id());
      owner_->get_user_trade_manager().pending_auto_bid_ticket_.push_back(ticket_iter->second);
    }
  }
}

void user_trade_manager::user_trade_manager_data_cache::mark_order_dirty_notify(int64_t trade_order_ticket_id) {
  bool need_setup_handle = dirty_order_index_.empty();
  dirty_order_index_.insert(trade_order_ticket_id);
  FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] mark_order_dirty_notify insert {}", trade_order_ticket_id);
  if (!need_setup_handle) {
    return;
  }

  owner_->insert_dirty_handle_if_not_exists(
      reinterpret_cast<uintptr_t>(&dirty_order_index_), "user_trade_manager_data_cache.mark_order_dirty_notify",
      [](rpc::context& /*ctx*/, user& user, user::dirty_message_container& dirty_message) {
        user_trade_manager& self = user.get_user_trade_manager();
        if (self.blob_data_cache_.dirty_order_index_.empty()) {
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

        for (int64_t order_id : self.blob_data_cache_.dirty_order_index_) {
          auto ptr = self.blob_data_cache_.fetch_order_without_dirty(order_id);
          if (ptr == nullptr) {
            FCTXLOGDEBUG(user, "[TRADE_MARKET] mark_order_dirty_notify add_delete_orders {}", order_id);
            output->add_delete_order(order_id);
          } else {
            FCTXLOGDEBUG(user, "[TRADE_MARKET] mark_order_dirty_notify add_dirty_orders {}", order_id);
            auto& order_ptr = *output->add_dirty_order();
            protobuf_copy_message(order_ptr, ptr->meta());
            user_trade_manager::clear_client_meta_data(&user, order_ptr);
          }
        }
      },
      [](rpc::context&, user& user) { user.get_user_trade_manager().blob_data_cache_.dirty_order_index_.clear(); });
}

void user_trade_manager::user_trade_manager_data_cache::append_pending_set_ttl(
    const atframework::trade::DTradeOrderTicketMeta& meta_data) {
  if (!meta_data.has_auction_order() || user_trade_manager::is_auction_sales(owner_, meta_data.auction_order())) {
    pending_set_ttl_.push_back(
        std::pair<int32_t, int64_t>(meta_data.trade_product_key().area_code(), meta_data.trade_order_ticket_id()));
  }
}

void user_trade_manager::user_trade_manager_data_cache::init_blob_order(const trade_order_publish_data& data) {
  blob_detail_data_[data.ticket_detail().detail().meta().trade_order_ticket_id()] =
      excel::excel_config_type_traits::make_shared<trade_order_publish_data>(data);
}

void user_trade_manager::user_trade_manager_data_cache::init_blob_order(trade_order_publish_data&& data) {
  blob_detail_data_[data.ticket_detail().detail().meta().trade_order_ticket_id()] =
      excel::excel_config_type_traits::make_shared<trade_order_publish_data>(std::move(data));
}

void user_trade_manager::user_trade_manager_data_cache::update_order(
    const atframework::trade::DTradeOrderTicketMeta& meta) {
  user_trade_ticket_blob_ptr_t ptr = fetch_order_without_dirty(meta.trade_order_ticket_id());
  if (ptr == nullptr) {
    return;
  }

  atframework::trade::DTradeOrderTicketMeta old_meta;
  old_meta.Swap(ptr->mutable_meta());

  protobuf_copy_message(*ptr->mutable_meta(), meta);
  bool need_remove = ptr->auto_remove() && is_ticket_close(*ptr);
  // 删除需要旧数据
  ptr->mutable_meta()->Swap(&old_meta);
  if (need_remove) {
    // 可以删除了
    remove_order(meta.trade_order_ticket_id());
    return;
  }
  remove_order(meta.trade_order_ticket_id(), true);

  // 注册需要新数据
  ptr->mutable_meta()->Swap(&old_meta);
  init_order(meta.trade_order_ticket_id(), ptr);
  FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] update_order {} order success", meta.trade_order_ticket_id());
}

void user_trade_manager::user_trade_manager_data_cache::update_order_status(user_trade_ticket_blob_ptr_t ticket_ptr) {
  int64_t trade_order_ticket_id = ticket_ptr->meta().trade_order_ticket_id();
  if (ticket_ptr->auto_remove() && is_ticket_close(*ticket_ptr)) {
    // 可以删除了
    remove_order(trade_order_ticket_id);
    return;
  }

  remove_order(trade_order_ticket_id, true);
  init_order(trade_order_ticket_id, ticket_ptr);
  FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] update_order_status {} order success", trade_order_ticket_id);
}

void user_trade_manager::user_trade_manager_data_cache::remove_order(int64_t trade_order_ticket_id, bool only_index) {
  auto iter = order_type_.find(trade_order_ticket_id);
  if (iter == order_type_.end()) {
    return;
  }

  auto trade_order_iter = trade_order_.find(iter->second.market_id_);
  if (trade_order_iter == trade_order_.end()) {
    return;
  }

  auto& trade_order = trade_order_iter->second;

  std::pair<time_t, int64_t> key;
  key.second = trade_order_ticket_id;
  user_trade_ticket_blob_ptr_t ticket_ptr = nullptr;

  trade_order_data* trade_order_data_ptr = nullptr;
  switch (iter->second.type_) {
    case ticket_type::kTicketTypeSale: {
      trade_order_data_ptr = &trade_order.sale_data_;
      break;
    }
    case ticket_type::kTicketTypePurchase: {
      trade_order_data_ptr = &trade_order.purchase_data_;
      break;
    }
  }

  switch (iter->second.status_) {
    case ticket_type_status::kTicketTypeStatusVaild: {
      ticket_ptr = trade_order_data_ptr->vaild_orders_[trade_order_ticket_id];
      key.first = ticket_ptr->meta().ticket_publish_timestamp().seconds();
      trade_order_data_ptr->vaild_orders_.erase(trade_order_ticket_id);
      break;
    }
    case ticket_type_status::kTicketTypeStatusClose: {
      ticket_ptr = trade_order_data_ptr->close_orders_[trade_order_ticket_id];
      key.first = ticket_ptr->meta().ticket_publish_timestamp().seconds();
      trade_order_data_ptr->close_orders_.erase(trade_order_ticket_id);
      break;
    }
    case ticket_type_status::kTicketTypeStatusAutoRemove: {
      ticket_ptr = trade_order_data_ptr->auto_removable_orders_[trade_order_ticket_id];
      key.first = ticket_ptr->meta().ticket_publish_timestamp().seconds();
      trade_order_data_ptr->auto_removable_orders_.erase(trade_order_ticket_id);
      break;
    }
  }

  if (iter->second.map_ticket_key_ != 0) {
    remove_order_map(trade_order_ticket_id);
  }
  order_type_.erase(trade_order_ticket_id);
  auto order_iter = trade_order_data_ptr->order_by_time_.find(key);
  if (order_iter == trade_order_data_ptr->order_by_time_.end()) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] remove_order order_by_time_ not found ticket:{} time:{}", key.second,
                 key.first);
  } else {
    trade_order_data_ptr->order_by_time_.erase(order_iter);
  }

  if (!only_index) {
    for (int64_t receive_all_confirmation_key : ticket_ptr->confirmation_data().receive_all_confirmation_key()) {
      confirmation_ticket_id_index_.erase(receive_all_confirmation_key);
      merged_confirmation_key_.erase(receive_all_confirmation_key);
      mark_confirmation_dirty_notify(receive_all_confirmation_key);
    }
    mark_order_dirty_notify(trade_order_ticket_id);
    remove_blob_order(trade_order_ticket_id);
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] remove_order: {}", trade_order_ticket_id);
  }
}

void user_trade_manager::user_trade_manager_data_cache::remove_blob_order(int64_t trade_order_ticket_id) {
  blob_detail_data_.erase(trade_order_ticket_id);
  FCTXLOGINFO(*owner_, "[TRADE_MARKET] remove_blob_order {}", trade_order_ticket_id);
}

void user_trade_manager::user_trade_manager_data_cache::remove_order_map(int64_t trade_order_ticket_id) {
  auto& data = order_type_[trade_order_ticket_id];
  if (data.map_ticket_key_ != 0) {
    auto auction_order_map_iter = auction_order_map_.find(data.map_ticket_key_);
    if (auction_order_map_iter != auction_order_map_.end()) {
      auction_order_map_iter->second.erase(trade_order_ticket_id);
      if (auction_order_map_iter->second.empty()) {
        auction_order_map_.erase(auction_order_map_iter);
      }
    } else {
      FCTXLOGERROR(*owner_, "[TRADE_MARKET] remove_order_map {} map_ticket_key_ {} not found", trade_order_ticket_id,
                   data.map_ticket_key_);
    }
    data.map_ticket_key_ = 0;
  }
}

void user_trade_manager::user_trade_manager_data_cache::receive_order_update_inner(
    rpc::context& ctx, int64_t trade_order_ticket_id, const atframework::trade::DTradeOrderTicketMeta& meta_data,
    bool ignore_state) {
  if (meta_data.trade_order_ticket_id() != trade_order_ticket_id) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_update detail_data trade_order_ticket_id not match {} : {}",
                 meta_data.trade_order_ticket_id(), trade_order_ticket_id);
    return;
  }

  auto ticket_ptr = fetch_order_without_dirty(meta_data.trade_order_ticket_id());
  if (ticket_ptr == nullptr) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_update fetch_order_without_dirty not match {}",
                 trade_order_ticket_id);
    return;
  }

  if (meta_data.event_id() <= ticket_ptr->meta().event_id()) {
    // Meta 不符合
    FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] receive_order_update {} event_id recive {}, local {}", trade_order_ticket_id,
                 meta_data.event_id(), ticket_ptr->meta().event_id());
    return;
  }

  if (ticket_ptr->meta().ticket_state() >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION &&
      !ignore_state) {
    // 已撮合完成 不从远端更新Meta
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] receive_order_update already done {} state {}", trade_order_ticket_id,
                static_cast<int32_t>(ticket_ptr->meta().ticket_state()));
    return;
  }

  int32_t old_state = ticket_ptr->meta().ticket_state();
  bool already_finish = old_state >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION;

  update_order(meta_data);

  if (meta_data.ticket_state() < atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    return;
  }

  if (already_finish) {
    return;
  }

  // 转为成交

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserOrderStateClose");

  // 通知设置TTL
  append_pending_set_ttl(meta_data);

  // 重新获得订单
  ticket_ptr = fetch_order_without_dirty(meta_data.trade_order_ticket_id());
  assert(ticket_ptr);
  ticket_refund(ctx, ticket_ptr);

  // 触发await
  ticket_ptr->resume_ticket_finish_waiter(ctx);
}

void user_trade_manager::user_trade_manager_data_cache::ticket_refund(rpc::context& ctx,
                                                                      user_trade_ticket_blob_ptr_t ticket_ptr) {
  if (ticket_ptr == nullptr) {
    FCTXLOGDEBUG(*owner_, "[TRADE_MARKET] ticket_refund ticket_ptr nullptr");
    return;
  }

  const auto& meta_data = ticket_ptr->meta();
  int64_t trade_order_ticket_id = meta_data.trade_order_ticket_id();
  if (ticket_ptr->refund() || meta_data.ticket_state() < atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    return;
  }

  int64_t confirmation_key = meta_data.trade_order_ticket_id();
  if (merged_confirmation_key_.find(confirmation_key) != merged_confirmation_key_.end()) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] ticket_refund {} refund but already merge key {}", trade_order_ticket_id,
                 confirmation_key);
    ticket_ptr->set_refund();
    return;
  }

  const auto& confirm_data = ticket_ptr->confirmation_data();

  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance> left_items;
  bool ticket_confirmation = meta_data.ticket_state() == atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION;
  if (meta_data.ticket_state() == atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION_ERROR &&
      ticket_ptr->ace_clone()) {
    // 如果订单异常 且ACE制裁
    if (meta_data.has_auction_order() && user_trade_manager::is_auction_purchase(owner_, meta_data.auction_order())) {
      // 是自己的竞价单 正常成交
      ticket_confirmation = true;
    }
  }

  do {
    if (ticket_confirmation) {
      // 只有全成交才考虑 不退物品
      if (meta_data.has_purchase_order()) {
        // 购买单
        auto market_row = excel::get_ExcelTradeMarket_by_id(meta_data.trade_product_key().trade_market_id());
        if (market_row != nullptr && !market_row->return_price_difference()) {
          // 不退物品
          break;
        }
      }
    }
    // 订单退剩下的物品
    FCTXLOGINFO(*owner_, "[TRADE_MARKET] ticket_refund {} state {} confirmation_id {}", trade_order_ticket_id,
                static_cast<int32_t>(meta_data.ticket_state()), trade_order_ticket_id);

    // 把剩余未成交的生成一个refund
    do {
      // 退售卖物品
      PROJECT_NAMESPACE_ID::DItemInstance left_item;
      int32_t left_count = 0;
      protobuf_copy_message(left_item, confirm_data.cost_item());
      if (meta_data.has_purchase_order()) {
        // 预购 退回价格
        left_count = static_cast<int32_t>(meta_data.purchase_order().left_price());
      } else if (meta_data.has_sales_order()) {
        // 出售 退回剩余物品
        left_count = static_cast<int32_t>(meta_data.sales_order().left_item_count());
      } else if (meta_data.has_auction_order()) {
        // 拍卖
        if (ticket_confirmation) {
          // 成交
          if (user_trade_manager::is_auction_purchase(owner_, meta_data.auction_order())) {
            // 竞价单 退暗价差价
            left_count = static_cast<int32_t>(meta_data.auction_order().bid_order_meta().price() -
                                              meta_data.auction_order().auction_order_meta().current_price());
          } else if (user_trade_manager::is_auction_sales(owner_, meta_data.auction_order())) {
            // 出售单 没东西可退
            break;
          } else {
            FCTXLOGERROR(*owner_, "[TRADE_MARKET] ticket_refund {} order data notfound", trade_order_ticket_id);
          }
        } else {
          // 未成交
          if (user_trade_manager::is_auction_purchase(owner_, meta_data.auction_order())) {
            left_count = static_cast<int32_t>(meta_data.auction_order().bid_order_meta().price());
          } else if (user_trade_manager::is_auction_sales(owner_, meta_data.auction_order())) {
            left_count = static_cast<int32_t>(confirm_data.cost_item().item_basic().count());
          } else {
            FCTXLOGERROR(*owner_, "[TRADE_MARKET] ticket_refund {} order data notfound", trade_order_ticket_id);
          }
        }
      } else {
        FCTXLOGERROR(*owner_, "[TRADE_MARKET] ticket_refund {} order data notfound", trade_order_ticket_id);
      }

      if (left_count > confirm_data.cost_item().item_basic().count()) {
        FCTXLOGERROR(*owner_, "[TRADE_MARKET] ticket_refund {} order cost item not match, {} > {}",
                     trade_order_ticket_id, left_count, confirm_data.cost_item().item_basic().count());
        left_count = static_cast<int32_t>(confirm_data.cost_item().item_basic().count());
      }
      if (left_count <= 0) {
        break;
      }
      left_item.mutable_item_basic()->set_count(left_count);
      protobuf_copy_message(*left_items.Add(), left_item);
    } while (false);
    do {
      // 退发布费用
      PROJECT_NAMESPACE_ID::DItemInstance left_item;
      int32_t left_count = 0;
      protobuf_copy_message(left_item, confirm_data.publish_cost_item());

      if (meta_data.has_purchase_order()) {
      } else if (meta_data.has_sales_order()) {
        // 出售
        if (ticket_confirmation) {
          // 成交
          left_count = 0;
        } else {
          // 未成交
          left_count = static_cast<int32_t>(confirm_data.publish_cost_item().item_basic().count());
        }
      } else if (meta_data.has_auction_order()) {
        // 拍卖
        if (ticket_confirmation) {
          // 成交
          left_count = 0;
        } else {
          // 未成交
          left_count = static_cast<int32_t>(confirm_data.publish_cost_item().item_basic().count());
        }
      } else {
        FCTXLOGERROR(*owner_, "[TRADE_MARKET] ticket_refund {} order data notfound", trade_order_ticket_id);
      }

      if (left_count <= 0) {
        break;
      }
      left_item.mutable_item_basic()->set_count(left_count);
      protobuf_copy_message(*left_items.Add(), left_item);
    } while (false);
  } while (false);
  // 即使为空 也要插入 更新blob内的插入数据
  atframework::trade::DTradeTicketRefund refund_data;
  refund_data.set_confirmation_key(confirmation_key);
  protobuf_copy_message(*refund_data.mutable_refund_item(), left_items);
  receive_order_refund(ctx, ticket_ptr, refund_data);
}

void user_trade_manager::user_trade_manager_data_cache::init_order(int64_t trade_order_ticket_id,
                                                                   user_trade_ticket_blob_ptr_t ptr,
                                                                   bool remove_limit) {
  int32_t market_id = ptr->meta().trade_product_key().trade_market_id();
  ticket_type type;
  ticket_type_status status = ticket_type_status::kTicketTypeStatusVaild;
  int64_t map_ticket_key = 0;

  time_t auto_removable_timestamp = 0;
  do {
    if (ptr->meta().has_auction_order() &&
        user_trade_manager::is_auction_purchase(owner_, ptr->meta().auction_order())) {
      map_ticket_key = ptr->meta().auction_order().auction_order_meta().auction_trade_order_ticket_id();
    }

    switch (ptr->meta().type_case()) {
      case atframework::trade::DTradeOrderTicketMeta::kSalesOrder: {
        type = ticket_type::kTicketTypeSale;
        break;
      }
      case atframework::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
        type = ticket_type::kTicketTypePurchase;
        break;
      }
      case atframework::trade::DTradeOrderTicketMeta::kAuctionOrder: {
        if (user_trade_manager::is_auction_purchase(owner_, ptr->meta().auction_order())) {
          type = ticket_type::kTicketTypePurchase;
          if (ptr->meta().ticket_state() == ::atframework::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION) {
            // 除了竞拍失败要延迟删除 其余都可以自动删除
            auto_removable_timestamp = ptr->meta().valid_end_timestamp().seconds();
          }
        } else if (user_trade_manager::is_auction_sales(owner_, ptr->meta().auction_order())) {
          type = ticket_type::kTicketTypeSale;
        } else {
          FCTXLOGERROR(*owner_, "[TRADE_MARKET] init_order {} order data notfound", trade_order_ticket_id);
          return;
        }
        break;
      }
      default: {
        FCTXLOGERROR(*owner_, "[TRADE_MARKET] init_order {} order data notfound", trade_order_ticket_id);
        return;
      }
    }
  } while (false);

  if (util::time::time_utility::get_now() >= auto_removable_timestamp) {
    auto_removable_timestamp = 0;
  }

  ptr->set_auto_removable_timestamp(auto_removable_timestamp);

  if (is_ticket_close(*ptr)) {
    if (auto_removable_timestamp == 0) {
      status = ticket_type_status::kTicketTypeStatusAutoRemove;
    } else {
      status = ticket_type_status::kTicketTypeStatusClose;
    }
  }

  if (ptr->auto_remove() && status != ticket_type_status::kTicketTypeStatusVaild) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] init_order {} order should be removed", trade_order_ticket_id);
  }

  auto& trade_order = trade_order_[market_id];
  trade_order_data* ticket_data_ptr = nullptr;
  switch (type) {
    case ticket_type::kTicketTypeSale: {
      ticket_data_ptr = &trade_order.sale_data_;
      break;
    }
    case ticket_type::kTicketTypePurchase: {
      ticket_data_ptr = &trade_order.purchase_data_;
      break;
    }
  }
  switch (status) {
    case ticket_type_status::kTicketTypeStatusVaild: {
      ticket_data_ptr->vaild_orders_[trade_order_ticket_id] = ptr;
      break;
    }
    case ticket_type_status::kTicketTypeStatusClose: {
      ticket_data_ptr->close_orders_[trade_order_ticket_id] = ptr;
      if (auto_removable_timestamp != 0) {
        ticket_data_ptr->close_order_auto_removable_timestamp_ =
            std::min(ticket_data_ptr->close_order_auto_removable_timestamp_, auto_removable_timestamp);
        owner_->get_user_trade_manager().next_close_order_auto_removable_timestamp_ =
            std::min(owner_->get_user_trade_manager().next_close_order_auto_removable_timestamp_,
                     ticket_data_ptr->close_order_auto_removable_timestamp_);
      }
      break;
    }
    case ticket_type_status::kTicketTypeStatusAutoRemove: {
      ticket_data_ptr->auto_removable_orders_[trade_order_ticket_id] = ptr;
      break;
    }
    default: {
      FCTXLOGERROR(*owner_, "[TRADE_MARKET] init_order {} order data notfound", trade_order_ticket_id);
      return;
    }
  }

  auto& type_data = order_type_[trade_order_ticket_id];
  type_data.market_id_ = market_id;
  type_data.type_ = type;
  type_data.status_ = status;
  type_data.map_ticket_key_ = map_ticket_key;
  if (map_ticket_key != 0) {
    auction_order_map_[map_ticket_key].insert(trade_order_ticket_id);
  }
  std::pair<time_t, int64_t> key;
  key.first = ptr->meta().ticket_publish_timestamp().seconds();
  key.second = ptr->meta().trade_order_ticket_id();
  ticket_data_ptr->order_by_time_[key] = ptr;
  mark_order_dirty_notify(trade_order_ticket_id);

  if (remove_limit) {
    ticket_data_ptr->remove_limit_order(owner_, market_id, type);
  }
}

void user_trade_manager::user_trade_manager_data_cache::receive_order_refund(
    rpc::context& ctx, user_trade_ticket_blob_ptr_t ticket_ptr, atframework::trade::DTradeTicketRefund& refund_data) {
  int64_t trade_order_ticket_id = ticket_ptr->meta().trade_order_ticket_id();
  if (ticket_ptr->refund()) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_refund {} already refund", trade_order_ticket_id);
    return;
  }

  const atframework::trade::DTradeOrderTicketMeta& meta_data = ticket_ptr->meta();

  if (merged_confirmation_key_.find(refund_data.confirmation_key()) != merged_confirmation_key_.end()) {
    FCTXLOGERROR(*owner_, "[TRADE_MARKET] receive_order_refund {} merged_confirmation_key_ found {}",
                 trade_order_ticket_id, refund_data.confirmation_key());
    return;
  }

  auto market_row = excel::get_ExcelTradeMarket_by_id(meta_data.trade_product_key().trade_market_id());

  merged_confirmation_key_.insert(refund_data.confirmation_key());
  ticket_ptr->set_refund();

  if (refund_data.refund_item().empty()) {
    FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserReceiveRefund");

    receive_confirmation_item_over(ctx, ticket_ptr, refund_data.confirmation_key());
    return;
  }

  do {
    if (market_row == nullptr) {
      FCTXLOGERROR(*owner_,
                   "[TRADE_MARKET] receive_order_refund {} get_ExcelTradeMarket_by_id failed {}, not auto refund",
                   trade_order_ticket_id, refund_data.confirmation_key());
      break;
    }

    // 判断是否自动退回流程
    bool auto_return = false;
    if (meta_data.has_purchase_order() || meta_data.has_auction_order()) {
      // 购买 自动退款
      auto_return = true;
    }

    if (!auto_return) {
      break;
    }

    int32_t currency_type = market_row->currency_type();
    google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance> left_items;
    for (const auto& refund_item : refund_data.refund_item()) {
      // 挂单消耗不自动领
      if (currency_type != refund_item.item_basic().type_id()) {
        protobuf_copy_message(*left_items.Add(), refund_item);
        continue;
      }
      // 退回货币
      // 直接收取
      google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance> items;
      auto& item = *items.Add();
      protobuf_copy_message(item, refund_item);

      if (!owner_->get_user_item_manager().find_position(ctx, items)) {
        FCTXLOGERROR(ctx,
                     "[TRADE_MARKET] receive_order_refund {} auto receive confirmation find position failed "
                     "item:({}:{}) ret:({})",
                     trade_order_ticket_id, refund_data.confirmation_key(), item.item_basic().type_id(),
                     item.item_basic().count());
        protobuf_copy_message(*left_items.Add(), refund_item);
        continue;
      }

      item_algorithm::ItemOperationSource refund_reason;
      refund_reason.major_reason = PROJECT_NAMESPACE_ID::EN_ITEM_FLOW_REASON_MAJOR_TRADE;
      refund_reason.minor_reason = PROJECT_NAMESPACE_ID::EN_ITEM_FLOW_REASON_MINOR_TRADE_AUTO_REFUND;
      refund_reason.reason_param = trade_order_ticket_id;

      auto refund_checked = owner_->get_user_item_manager().check_add(ctx, std::move(items), refund_reason);
      if (refund_checked.get_check_result().error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
        FCTXLOGERROR(ctx,
                     "[TRADE_MARKET] receive_order_refund {} auto receive confirmation {} check item failed "
                     "item:({}:{}) ret:({})",
                     trade_order_ticket_id, refund_data.confirmation_key(), item.item_basic().type_id(),
                     item.item_basic().count(), refund_checked.get_check_result().error_code);
        protobuf_copy_message(*left_items.Add(), refund_item);
        continue;
      }

      auto refund_result = refund_checked.do_operation(ctx);
      if (refund_result.error_code != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
        FCTXLOGERROR(ctx,
                     "[TRADE_MARKET] receive_order_refund {} auto receive confirmation {} add item failed "
                     "item:({}:{}) ret:({})",
                     trade_order_ticket_id, refund_data.confirmation_key(), item.item_basic().type_id(),
                     item.item_basic().count(), refund_result.error_code);
      }
      FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserReceiveRefund");
    }
    refund_data.mutable_refund_item()->Swap(&left_items);
  } while (false);

  if (refund_data.refund_item().empty()) {
    FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserReceiveRefund");

    receive_confirmation_item_over(ctx, ticket_ptr, refund_data.confirmation_key());
    return;
  }

  confirmation_ticket_id_index_[refund_data.confirmation_key()] = trade_order_ticket_id;
  auto& ticket_confirmation_data = *ticket_ptr->mutable_confirmation_data();
  auto& user_confirmation_data = (*ticket_confirmation_data.mutable_pending_receive())[refund_data.confirmation_key()];
  user_confirmation_data.set_trade_order_ticket_id(trade_order_ticket_id);
  protobuf_copy_message(*user_confirmation_data.mutable_refund_data(), refund_data);

  FCTXLOGINFO(ctx, "[TRADE_MARKET] telemetry event={}", *owner_, "TradeUserReceiveRefund");

  mark_confirmation_dirty_notify(refund_data.confirmation_key());
}

bool user_trade_manager::user_trade_manager_data_cache::is_ticket_close(const user_trade_ticket_blob_t& ticket) {
  return ticket.meta().ticket_state() >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION &&
         ticket.confirmation_data().pending_receive().empty() && ticket.refund();
}

bool user_trade_manager::user_trade_manager_data_cache::is_ticket_finish(const user_trade_ticket_blob_t& ticket) {
  return ticket.meta().ticket_state() >= atframework::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION;
}

std::pair<bool, int32_t> user_trade_manager::is_quick_pruchase_order_sharding(
    atframework::trade::DTradeMarketProductKey product_key) {
  util::lock::read_lock_holder<util::lock::spin_rw_lock> lock_guard{
      user_trade_manager::metrics_product_sales_order_count_lock_};
  auto trade_product_quick_purchase_default_sharding_node_count =
      logic_config::me()
          ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
          .trade()
          .trade_product_quick_purchase_sharding_node_count();
  auto trade_product_quick_purchase_max_sharding_node_count =
      logic_config::me()
          ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
          .trade()
          .trade_product_quick_purchase_max_sharding_node_count();

  auto iter = metrics_product_sales_order_count_map_.find(product_key);
  if (iter == metrics_product_sales_order_count_map_.end()) {
    FWLOGDEBUG("SHARDING fail to get product metrics {}:{}:{} metrics_product_sales_order_count_map_ size {}",
               product_key.area_code(), product_key.trade_market_id(), product_key.trade_product_id(),
               metrics_product_sales_order_count_map_.size());
    for (auto& count_info : metrics_product_sales_order_count_map_) {
      FWLOGDEBUG("SHARDING {}:{}:{} count {}", count_info.first.area_code(), count_info.first.trade_market_id(),
                 count_info.first.trade_product_id(), count_info.second);
    }
    // 没有统计信息默认也进行SHARDING
    return {true, trade_product_quick_purchase_default_sharding_node_count};
  }

  auto trade_product_quick_purchase_sharding_sales_count =
      logic_config::me()
          ->get_server_instance_config<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>()
          .trade()
          .trade_product_quick_purchase_sharding_sales_count();
  if (trade_product_quick_purchase_sharding_sales_count <= 0) {
    trade_product_quick_purchase_sharding_sales_count = 3000;
  }

  FWLOGDEBUG("SHARDING {}:{}:{} count {} cfg_count {}", product_key.area_code(), product_key.trade_market_id(),
             product_key.trade_product_id(), iter->second, trade_product_quick_purchase_sharding_sales_count);
  if (iter->second >= trade_product_quick_purchase_sharding_sales_count) {
    int32_t need_sharding_count =
        static_cast<int32_t>(iter->second / trade_product_quick_purchase_sharding_sales_count);
    if (iter->second % trade_product_quick_purchase_sharding_sales_count >
        trade_product_quick_purchase_sharding_sales_count / 4) {
      need_sharding_count++;
    }
    if (need_sharding_count > trade_product_quick_purchase_max_sharding_node_count) {
      need_sharding_count = trade_product_quick_purchase_max_sharding_node_count;
    }
    return {true, need_sharding_count};
  }

  if (iter->second <= 1) {
    // 卖单基本上没有时，也进行SHARDING
    return {true, trade_product_quick_purchase_default_sharding_node_count};
  }
  return {false, 1};
}
