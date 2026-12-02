// Copyright 2026 atframework
// Created by owent on 2026-11-30

#include "data/order_ticket.h"

#include <common/string_oprs.h>
#include <log/log_wrapper.h>
#include <time/time_utility.h>

//clang-format off
#include <config/compiler/protobuf_prefix.h>
//clang-format on

#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/config/com.const.config.pb.h>
#include <protocol/config/trade_order.config.pb.h>
#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>
#include <protocol/pbdesc/svr.const.pb.h>
#include <protocol/pbdesc/svr.local.table.pb.h>
#include <protocol/pbdesc/trade_order_service.pb.h>

//clang-format off
#include <config/compiler/protobuf_suffix.h>
//clang-format on

#include <utility/protobuf_mini_dumper.h>
#include <utility/random_engine.h>
#include <utility/tls_buffers.h>

#include <config/logic_config.h>

// #include <rpc/db/async_jobs.h>
#include <rpc/db/uuid.h>
// #include <rpc/lobby/lobbysvrservice.atfw.gen.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_common_types.h>
#include <rpc/rpc_utils.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>

#include <config/excel/config_easy_api.h>
#include <config/excel/config_set_ExcelTradeCommodity.h>
#include <config/excel/config_set_ExcelTradeMarket.h>
#include <config/excel_config_const_index.h>

#include <memory/object_allocator.h>

#include <rpc/trade/order.h>
#include <trade/sharding.h>
#include <trade/trade_algorithm.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <utility>

#include "data/order_ticket_subscriber.h"
#include "data/order_utility.h"
#include "logic/global_order_manager.h"

#ifdef max
#  undef max
#endif

#ifdef min
#  undef min
#endif

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
#  define PROJECT_TRADE_DEBUG_TRACE_ORDER 1
#else
#  define PROJECT_TRADE_DEBUG_TRACE_ORDER 0
#endif

namespace {
constexpr std::size_t kOrderDetailMaxBlobBytes = 1024 * 1024;
}

rpc::result_code_type order_ticket::manager_accessor::make_readable(rpc::context& ctx, order_ticket& obj) {
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(obj.make_readable(ctx)));
}

rpc::result_code_type order_ticket::manager_accessor::make_writeable(rpc::context& ctx, order_ticket& obj) {
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(obj.make_writeable(ctx, false)));
}

void order_ticket::manager_accessor::downgrade_to_readable(rpc::context& /*ctx*/, order_ticket& obj) {
  if (obj.data_state_ == object_state::kWritable) {
    obj.data_state_ = object_state::kReadable;
  }
}

void order_ticket::manager_accessor::set_stored_slot_product_key(
    order_ticket& obj, const atfw::trade::DTradeMarketProductKey& product_key) {
  obj.stored_slot_product_key_ = product_key;
}

void order_ticket::manager_accessor::set_stored_slot_timer(order_ticket& obj, std::pair<time_t, int64_t> timeout) {
  obj.stored_slot_timer_ = timeout;
}

void order_ticket::manager_accessor::set_stored_slot_price_index(
    order_ticket& obj, atfw::trade_api::trade_order_ticket_price_index_key price_index) {
  obj.stored_slot_price_index_ = price_index;
}

void order_ticket::manager_accessor::set_stored_slot_fixed_price_index(
    order_ticket& obj, atfw::trade_api::trade_order_ticket_price_index_key price_index) {
  obj.stored_slot_fixed_price_index_ = price_index;
}

void order_ticket::manager_accessor::set_stored_global_current_price_index(
    order_ticket& obj, atfw::trade_api::trade_order_ticket_price_index_key price_index) {
  obj.stored_global_current_price_index_ = price_index;
}

void order_ticket::manager_accessor::set_stored_global_fixed_price_index(
    order_ticket& obj, atfw::trade_api::trade_order_ticket_price_index_key price_index) {
  obj.stored_global_fixed_price_index_ = price_index;
}

void order_ticket::manager_accessor::set_stored_global_current_price_custom_index(order_ticket& obj, int32_t index_type,
                                                                                  bool value) {
  if (value) {
    obj.stored_global_current_price_custom_index_.insert(index_type);
  } else {
    obj.stored_global_current_price_custom_index_.erase(index_type);
  }
}

void order_ticket::manager_accessor::set_stored_global_fixed_price_custom_index(order_ticket& obj, int32_t index_type,
                                                                                bool value) {
  if (value) {
    obj.stored_global_fixed_price_custom_index_.insert(index_type);
  } else {
    obj.stored_global_fixed_price_custom_index_.erase(index_type);
  }
}

void order_ticket::manager_accessor::set_stored_global_recommend_custom_index(order_ticket& obj, int32_t index_type,
                                                                              bool value) {
  if (value) {
    obj.stored_global_recommend_custom_index_.insert(index_type);
  } else {
    obj.stored_global_recommend_custom_index_.erase(index_type);
  }
}

void order_ticket::manager_accessor::set_stored_global_recommend_view_index_key(
    order_ticket& obj, const atfw::trade_api::trade_order_ticket_recommend_score_index_key& price) {
  obj.stored_global_recommend_view_index_key_ = price;
}

void order_ticket::manager_accessor::set_stored_global_recommend_score_index(
    order_ticket& obj, atfw::trade_api::trade_order_ticket_recommend_score_index_key sp_index) {
  obj.stored_global_recommend_score_index_ = sp_index;
}

void order_ticket::manager_accessor::set_stored_global_recommend_rarity_index(order_ticket& obj, int32_t rarity_index) {
  obj.stored_global_recommend_rarity_index_ = rarity_index;
}

void order_ticket::manager_accessor::set_stored_global_recommend_new_index(order_ticket& obj,
                                                                           recommend_publish_new_info new_index) {
  obj.stored_global_recommend_new_index_ = new_index;
}

void order_ticket::manager_accessor::set_db_operation_protect_timepoint(order_ticket& obj, time_t timepoint) {
  obj.db_operation_protect_time_ = timepoint;
}

order_ticket::order_ticket(order_ticket_ctor_helper_type&, const atfw::trade::trade_order_ticket_key& key)
    : data_state_(object_state::kKey),
      event_id_alloc_(0),
      db_overflow_count_(0),
      db_record_version_(0),
      db_save_sequence_next_(0),
      db_save_sequence_done_(0),
      db_dirty_sequence_current_{0},
      db_dirty_sequence_saved_{0},
      db_save_waiting_counter_{0},
      db_operation_protect_time_{0},
      db_read_previous_failed_{false},
      db_save_previous_failed_{false},
      db_save_interval_dirty_{false},
      db_save_next_inverval_time_{0},
      db_fix_mode_{db_fix_mode::kNone},
      stored_slot_timer_{get_invalid_timer_timeout()},
      stored_slot_price_index_{get_invalid_price_index()},
      stored_slot_fixed_price_index_{get_invalid_price_index()},
      stored_global_current_price_index_{get_invalid_price_index()},
      stored_global_fixed_price_index_{get_invalid_price_index()},
      stored_global_recommend_view_index_key_{get_invalid_sp_index()},
      current_global_recommend_score_index_{get_invalid_sp_index()},
      stored_global_recommend_score_index_{get_invalid_sp_index()},
      stored_global_recommend_rarity_index_{-1},
      stored_global_recommend_new_index_{},
      delay_delay_ticket_state_{atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNKNOWN},
      final_finish_timepoint_{atfw::util::time::time_utility::now()},
      memory_created_timepoint_{atfw::util::time::time_utility::now()} {
  meta_.mutable_trade_product_key()->set_area_code(key.area_code());
  meta_.set_slot_id(key.slot_id());
  meta_.set_trade_order_ticket_id(key.trade_order_ticket_id());

  if (key.order_type() == atfw::trade::DTradeOrderTicketMeta::kSalesOrder) {
    meta_.mutable_sales_order();
  } else if (key.order_type() == atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder) {
    meta_.mutable_purchase_order();
  } else if (key.order_type() == atfw::trade::DTradeOrderTicketMeta::kAuctionOrder) {
    meta_.mutable_auction_order();
  }

  wal_publisher_ = create_order_ticket_publisher(*this);

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
  FWLOGINFO("{} instance created", *this);
#else
  FWLOGTRACE("{} instance created", *this);
#endif
  global_order_manager::me()->global_metrics_increase_order_ticket_constructor_counter(meta_.type_case());
}

std::pair<time_t, int64_t> order_ticket::get_invalid_timer_timeout() noexcept { return {0, 0}; }

atfw::trade_api::trade_order_ticket_price_index_key order_ticket::get_invalid_price_index() noexcept {
  return atfw::trade_api::trade_order_ticket_price_index_key::get_invalid_instance();
}

atfw::trade_api::trade_order_ticket_recommend_score_index_key order_ticket::get_invalid_sp_index() noexcept {
  return atfw::trade_api::trade_order_ticket_recommend_score_index_key::get_invalid_instance();
}

order_ticket::order_ticket(order_ticket_ctor_helper_type&, atfw::trade::DTradeOrderTicketMeta&& meta)
    : data_state_(object_state::kReadable),
      event_id_alloc_(0),
      db_overflow_count_(0),
      db_record_version_(0),
      db_save_sequence_next_(0),
      db_save_sequence_done_(0),
      db_dirty_sequence_current_{0},
      db_dirty_sequence_saved_{0},
      db_save_waiting_counter_{0},
      db_operation_protect_time_{0},
      db_read_previous_failed_{false},
      db_save_previous_failed_{false},
      db_save_interval_dirty_{false},
      db_save_next_inverval_time_{0},
      db_fix_mode_{db_fix_mode::kNone},
      stored_slot_timer_{0, 0},
      stored_slot_price_index_{get_invalid_price_index()},
      stored_slot_fixed_price_index_{get_invalid_price_index()},
      stored_global_current_price_index_{get_invalid_price_index()},
      stored_global_fixed_price_index_{get_invalid_price_index()},
      stored_global_recommend_view_index_key_{get_invalid_sp_index()},
      current_global_recommend_score_index_{get_invalid_sp_index()},
      stored_global_recommend_score_index_{get_invalid_sp_index()},
      stored_global_recommend_rarity_index_{-1},
      stored_global_recommend_new_index_{},
      delay_delay_ticket_state_{atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNKNOWN},
      final_finish_timepoint_{atfw::util::time::time_utility::now()},
      memory_created_timepoint_{atfw::util::time::time_utility::now()} {
  protobuf_copy_message(meta_, meta);

  wal_publisher_ = create_order_ticket_publisher(*this);

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
  FWLOGINFO("{} instance created", *this);
#else
  FWLOGTRACE("{} instance created", *this);
#endif
  global_order_manager::me()->global_metrics_increase_order_ticket_constructor_counter(meta_.type_case());
}

order_ticket::~order_ticket() {
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
  FWLOGINFO(
      "{} instance destroyed, DB dirty: {}, record version: {}, db_dirty_sequence(current: {}, saved: {}), "
      "db_save_sequence(next: {}, done: {}, pending process: {})",
      *this, is_db_dirty() ? "yes" : "no", db_record_version_, db_dirty_sequence_current_, db_dirty_sequence_saved_,
      db_save_sequence_next_, db_save_sequence_done_, db_save_interval_dirty_ ? "yes" : "no");
#else
  FWLOGTRACE(
      "{} instance destroyed, DB dirty: {}, record version: {}, db_dirty_sequence(current: {}, saved: {}), "
      "db_save_sequence(next: {}, done: {}, pending process: {})",
      *this, is_db_dirty() ? "yes" : "no", db_record_version_, db_dirty_sequence_current_, db_dirty_sequence_saved_,
      db_save_sequence_next_, db_save_sequence_done_, db_save_interval_dirty_ ? "yes" : "no");
#endif
  global_order_manager::me()->global_metrics_increase_order_ticket_destructor_counter(meta_.type_case());
}

order_ticket::ptr_type order_ticket::create(const atfw::trade::trade_order_ticket_key& key) {
  order_ticket_ctor_helper_type helper;
  return atfw::memory::object_allocator::make_strong_rc<order_ticket>(helper, key);
}

order_ticket::ptr_type order_ticket::create(atfw::trade::DTradeOrderTicketMeta&& meta) {
  order_ticket_ctor_helper_type helper;
  return atfw::memory::object_allocator::make_strong_rc<order_ticket>(helper, std::move(meta));
}

bool order_ticket::is_io_task_running() const noexcept {
  if (task_type_trait::empty(io_task_)) {
    return false;
  }

  if (task_type_trait::is_exiting(io_task_)) {
    task_type_trait::reset_task(const_cast<order_ticket*>(this)->io_task_);
    return false;
  }

  return true;
}

rpc::result_code_type order_ticket::load_readable_details(rpc::context& ctx) {
  if (data_state_ == object_state::kWritable) {
    RPC_RETURN_CODE(0);
  }

  if (data_state_ == object_state::kReadable && db_record_version_ > 0) {
    RPC_RETURN_CODE(0);
  }

  if (data_state_ == object_state::kNotFound) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND);
  }

  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(make_writeable(ctx, true)));
}

bool order_ticket::check_cache(const atfw::trade::trade_order_ticket_key& key) const noexcept {
  // Change key
  if (0 != key.order_type() && get_order_type() != key.order_type()) {
    return false;
  }

  if (0 != key.slot_id() && get_slot_id() != key.slot_id()) {
    return false;
  }

  if (0 != key.area_code() && get_area_code() != key.area_code()) {
    return false;
  }

  if (0 != key.trade_order_ticket_id() && get_order_ticket_id() != key.trade_order_ticket_id()) {
    return false;
  }

  return true;
}

bool order_ticket::check_cache(const atfw::trade::DTradeOrderTicketMeta& meta) const noexcept {
  // Change key
  if (get_order_type() != meta.type_case()) {
    return false;
  }

  if (0 != meta.slot_id() && get_slot_id() != 0 && get_slot_id() != meta.slot_id()) {
    return false;
  }

  if (0 != meta.trade_product_key().area_code() && get_area_code() != meta.trade_product_key().area_code()) {
    return false;
  }

  if (0 != meta.trade_order_ticket_id() && get_order_ticket_id() != meta.trade_order_ticket_id()) {
    return false;
  }

  return true;
}

bool order_ticket::is_finished() const noexcept {
  return is_final_finished() || delay_delay_ticket_state_ >= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION;
}

bool order_ticket::is_final_finished() const noexcept {
  if (meta_.ticket_state() >= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    return true;
  }

  return false;
}

rpc::result_code_type order_ticket::await_io_task_running(rpc::context& ctx) {
  if (!is_io_task_running()) {
    RPC_RETURN_CODE(0);
  }

  auto task_id = task_type_trait::get_task_id(io_task_);
  rpc::result_code_type::value_type ret = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, io_task_));

  if (ret >= 0) {
    reset_io_task(task_id);
  }

  RPC_RETURN_CODE(ret);
}

void order_ticket::reset_io_task(task_type_trait::id_type checked_task_id) noexcept {
  if (!task_type_trait::empty(io_task_)) {
    if (checked_task_id == task_type_trait::get_task_id(io_task_) || task_type_trait::is_exiting(io_task_)) {
      task_type_trait::reset_task(io_task_);
    }
  }
}

atfw::trade::trade_order_ticket_key order_ticket::get_ticket_key() const noexcept {
  return atfw::trade_api::trade_ticket_meta_to_key(meta_);
}

int32_t order_ticket::load(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& meta, bool overwrite_meta) {
  if (data_state_ == object_state::kNotFound) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND;
  }

  if (data_state_ == object_state::kWritable) {
    return 0;
  }

  if (overwrite_meta || data_state_ != object_state::kReadable) {
    // Key相关的数据不能变更
    atfw::trade::DTradeMarketProductKey product_key = meta_.trade_product_key();
    int32_t slot_id = get_slot_id();
    int64_t order_ticket_id = get_order_ticket_id();
    bool recover_product_key = is_readable();

    protobuf_copy_message(meta_, meta);
    if (is_final_finished()) {
      final_finish_timepoint_ = ctx.logical_now();
    }

    if (recover_product_key) {
      *meta_.mutable_trade_product_key() = product_key;
      if (slot_id != 0) {
        meta_.set_slot_id(slot_id);
      }
      if (order_ticket_id != 0) {
        meta_.set_trade_order_ticket_id(order_ticket_id);
      }
    }

    // 更新推荐系数
    update_recommend_score_index(ctx);

    data_state_ = object_state::kReadable;
  }

  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

int32_t order_ticket::load(rpc::context& ctx,
                           const atfw::trade::table_trade_order_ticket_detail_immutable_blob_data& immutable_db_data,
                           const atfw::trade::table_trade_order_ticket_detail_mutable_blob_data& mutable_db_data) {
  if (!wal_publisher_) {
    wal_publisher_ = create_order_ticket_publisher(*this);
  }
  if (!wal_publisher_) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
  }

  if (nullptr == wal_publisher_->get_private_data()) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
  }

  atframework::distributed_system::transaction_participator_handle::snapshot_type transaction_storage;
  if (transaction_participator_handle_) {
    if (!mutable_db_data.transaction_storage().type_url().empty() &&
        !mutable_db_data.transaction_storage().UnpackTo(&transaction_storage)) {
      FCTXLOGERROR(ctx, "{} unpack transaction storage failed, msg: {}", *this,
                   transaction_storage.InitializationErrorString());
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }
  }

  {
    // Key相关的数据不能变更
    atfw::trade::DTradeMarketProductKey product_key = meta_.trade_product_key();
    int32_t slot_id = get_slot_id();
    int64_t order_ticket_id = get_order_ticket_id();
    bool recover_product_key = is_readable();

    protobuf_copy_message(meta_, mutable_db_data.order_ticket_data_mutable().meta());
    if (is_final_finished()) {
      final_finish_timepoint_ = ctx.logical_now();
    }

    if (recover_product_key) {
      *meta_.mutable_trade_product_key() = product_key;
      if (slot_id != 0) {
        meta_.set_slot_id(slot_id);
      }
      if (order_ticket_id != 0) {
        meta_.set_trade_order_ticket_id(order_ticket_id);
      }
    }

    // 更新推荐系数
    update_recommend_score_index(ctx);
  }

  protobuf_copy_message(item_, immutable_db_data.order_ticket_data_immutable().item_data());
  protobuf_copy_message(publisher_, immutable_db_data.order_ticket_data_immutable().publisher());
  // Patch meta中的发布者数据
  patch_publisher_in_meta();

  // 统计数据
  protobuf_copy_message(product_profile_, mutable_db_data.order_ticket_data_mutable().product_profile());
  protobuf_copy_message(publisher_client_profile_,
                        mutable_db_data.order_ticket_data_mutable().publisher_client_profile());
  protobuf_copy_message(other_client_profile_, mutable_db_data.order_ticket_data_mutable().other_client_profile());

  checked_confirmation_.clear();
  checked_confirmation_.reserve(static_cast<size_t>(mutable_db_data.order_ticket_data_mutable().confirmation_size()));
  for (auto& confirmation : mutable_db_data.order_ticket_data_mutable().confirmation()) {
    if (confirmation.first != 0) {
      protobuf_copy_message(checked_confirmation_[confirmation.first], confirmation.second);
    }
  }
  unchecked_confirmation_.clear();
  unchecked_confirmation_.reserve(static_cast<size_t>(mutable_db_data.unchecked_confirmation_size()));
  for (auto& confirmation : mutable_db_data.unchecked_confirmation()) {
    if (confirmation.first != 0) {
      atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_confirmation> confirmation_ptr =
          atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_order_confirmation>();
      if (!confirmation_ptr) {
        continue;
      }

      protobuf_copy_message(*confirmation_ptr, confirmation.second);
      unchecked_confirmation_[confirmation.first] = confirmation_ptr;
    }
  }
  delay_delay_ticket_state_ = mutable_db_data.delay_ticket_state();
  process_confirmation_checking(ctx);
  update_next_confirmation_checkpoint(ctx);

  auction_confirmation_key_ = mutable_db_data.order_ticket_data_mutable().auction_confirmation_key();

  protobuf_copy_message(label_, immutable_db_data.order_ticket_data_immutable().label());
  atfw::trade_api::normalize(label_);

  meta_.set_label_cache_rarity(label_.rarity());
  meta_.set_recommend_score(label_.recommend_score());

  // 装备部位一旦设置，不允许变更。这样可以减少索引检查开销
  if (label_custom_index_.empty() && immutable_db_data.order_ticket_data_immutable().custom_index_type_size() > 0) {
    label_custom_index_.reserve(
        static_cast<size_t>(immutable_db_data.order_ticket_data_immutable().custom_index_type_size()));

    for (const auto& custom_index : immutable_db_data.order_ticket_data_immutable().custom_index_type()) {
      auto& data = label_custom_index_[custom_index.type_id()];
      data.clear();
      data.reserve(static_cast<size_t>(custom_index.type_value_size()));
      for (const auto& tag_value : custom_index.type_value()) {
        data.emplace_back(tag_value);
      }
    }
  }

  std::vector<order_ticket_wal_publisher_type::log_pointer> storage;
  storage.reserve(static_cast<size_t>(mutable_db_data.event_logs_size()));
  for (auto& log : mutable_db_data.event_logs()) {
    auto log_ptr = order_ticket_wal_publisher_log_operator::make_strong<order_ticket_wal_publisher_type::log_type>();
    if (!log_ptr) {
      break;
    }
    protobuf_copy_message(*log_ptr, log);
    storage.emplace_back(std::move(log_ptr));
  }

  // Sort
  std::sort(storage.begin(), storage.end(),
            [](const order_ticket_wal_publisher_type::log_pointer& l,
               const order_ticket_wal_publisher_type::log_pointer& r) { return l->event_id() < r->event_id(); });
  wal_publisher_->assign_logs(storage);

  // All load operation flush broadcast bound
  if (!storage.empty()) {
    wal_publisher_->set_broadcast_key_bound((*storage.rbegin())->event_id());
  }

  // Load last removed log key
  if (mutable_db_data.last_removed_log_event_id() > 0) {
    wal_publisher_->get_log_manager().set_last_removed_key(mutable_db_data.last_removed_log_event_id());
  } else {
    wal_publisher_->get_log_manager().set_last_removed_key(1);
  }

  int32_t ret = PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  // WAL
  order_ticket_storege_type wal_storage{mutable_db_data};
  order_ticket_wal_publisher_context wal_ctx{ctx, ret, logic_config::me()->get_local_server_id(), nullptr};
  wal_publisher_->load(wal_storage, wal_ctx);
  if (ret < 0) {
    return ret;
  }

  // 事务 Load
  if (transaction_participator_handle_) {
    transaction_participator_handle_->load(transaction_storage);
  }
  protobuf_copy_message(lock_, mutable_db_data.lock());
  protobuf_copy_message(fetch_lock_, mutable_db_data.fetch_lock());

  event_id_alloc_ = mutable_db_data.event_id_allocator();
  db_dirty_sequence_current_ = mutable_db_data.order_ticket_data_mutable().data_version();
  db_dirty_sequence_saved_ = db_dirty_sequence_current_;
  db_save_interval_dirty_ = false;
  db_save_next_inverval_time_ = atfw::util::time::time_utility::get_now();

  FCTXLOGDEBUG(ctx, "slot {}:{} order id {} load. event_id_alloc_ {}", get_area_code(), get_slot_id(),
               get_order_ticket_id(), event_id_alloc_);

  // 故障恢复优化
  int64_t reset_event_id_start =
      atfw::util::time::time_utility::get_sys_now() * 1000 + atfw::util::time::time_utility::get_now_usec() / 1000;
  if (reset_event_id_start > event_id_alloc_) {
    event_id_alloc_ = reset_event_id_start;

    FCTXLOGDEBUG(ctx, "slot {}:{} order id {} load reset. event_id_alloc_ {}", get_area_code(), get_slot_id(),
                 get_order_ticket_id(), event_id_alloc_);
  }

  data_state_ = object_state::kWritable;

  // 恢复订阅者
  if (wal_publisher_) {
    auto conf_interval = protobuf_to_system_clock(
        logic_config::me()->get_logic_cfg().trade().order_ticket_subscribe_heartbeat_interval());
    auto expire_duration = conf_interval;
    expire_duration *= 25;
    expire_duration /= 10;
    expire_duration += std::chrono::seconds{60};
    auto now = ctx.logical_now();

    for (auto& subscriber_data : mutable_db_data.subscriber()) {
      auto last_heartbeat = protobuf_to_system_clock(subscriber_data.last_heartbeat_time_point());
      if (now >= last_heartbeat + expire_duration) {
        continue;
      }

      if (subscriber_data.user_key().zone_id() == 0 || subscriber_data.user_key().user_id() == 0 ||
          subscriber_data.server_instance_id() == 0) {
        continue;
      }

      order_ticket_subscriber::ptr_type subscriber;
      if (wal_publisher_) {
        // Use find_subscriber to trigger expired when need
        auto sub = wal_publisher_->find_subscriber(subscriber_data.user_key(), wal_ctx);
        if (sub != nullptr) {
          subscriber = sub->get_private_data().data;
        }
      }

      if (subscriber) {
        subscriber->update_heartbeat(subscriber_data.server_instance_id());
        if (wal_publisher_) {
          wal_publisher_->receive_subscribe_request(subscriber_data.user_key(), get_last_event_id(), last_heartbeat,
                                                    wal_ctx);
        }
      } else {
        FCTXLOGDEBUG(ctx, "{} create subscriber for {}:{} (from server id {}) with event id {}", *this,
                     subscriber_data.user_key().zone_id(), subscriber_data.user_key().user_id(),
                     subscriber_data.server_instance_id(), get_last_event_id());
        subscriber = order_ticket_subscriber::create(*this, subscriber_data.user_key(), wal_ctx, last_heartbeat,
                                                     get_last_event_id(), subscriber_data.server_instance_id());
        if (!subscriber) {
          FCTXLOGERROR(ctx, "{} order_ticket_subscriber::create failed", *this);
        }
      }
    }
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t order_ticket::dump_meta(rpc::context& /*ctx*/, atfw::trade::DTradeOrderTicketMeta& meta) {
  protobuf_copy_message(meta, meta_);

  meta.set_event_id(get_last_event_id());
  meta.set_recommend_score(stored_global_recommend_score_index_.recommend_score);
  meta.set_recommend_price_mode(stored_global_recommend_score_index_.price_mode);
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t order_ticket::dump_mutable(rpc::context& ctx,
                                   atfw::trade::table_trade_order_ticket_detail_mutable_blob_data& mutable_db_data) {
  atfw::trade::table_trade_order_ticket_detail_immutable_blob_data immutable_db_data;
  return dump(ctx, mutable_db_data, immutable_db_data, false);
}

int32_t order_ticket::dump_mutable(rpc::context& ctx, atfw::trade::DTradeOrderTicketDetailMutable& mutable_detail) {
  dump_meta(ctx, *mutable_detail.mutable_meta());

  // 统计数据
  protobuf_copy_message(*mutable_detail.mutable_product_profile(), product_profile_);
  protobuf_copy_message(*mutable_detail.mutable_publisher_client_profile(), publisher_client_profile_);
  protobuf_copy_message(*mutable_detail.mutable_other_client_profile(), other_client_profile_);

  mutable_detail.mutable_confirmation()->clear();
  // 系统同质化订单不需要dump数据，否则数量比较大可能超过存储上限
  if (is_auction_order() || (publisher_.zone_id() > 0 && publisher_.user_id() > 0)) {
    mutable_detail.mutable_confirmation()->insert(checked_confirmation_.begin(), checked_confirmation_.end());
  }
  mutable_detail.set_auction_confirmation_key(auction_confirmation_key_);

  mutable_detail.set_data_version(db_dirty_sequence_current_);
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t order_ticket::dump_immutable(atfw::trade::DTradeOrderTicketDetailImmutable& immutable_detail) {
  protobuf_copy_message(*immutable_detail.mutable_item_data(), item_);
  protobuf_copy_message(*immutable_detail.mutable_label(), label_);
  protobuf_copy_message(*immutable_detail.mutable_publisher(), publisher_);
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t order_ticket::dump_snapshot(rpc::context& ctx, atfw::trade::DTradeOrderTicketDetail& detail) {
  // immutable
  protobuf_copy_message(*detail.mutable_item_data(), item_);
  protobuf_copy_message(*detail.mutable_label(), label_);
  protobuf_copy_message(*detail.mutable_publisher(), publisher_);

  // mutable
  dump_meta(ctx, *detail.mutable_meta());
  // 统计数据
  protobuf_copy_message(*detail.mutable_product_profile(), product_profile_);
  protobuf_copy_message(*detail.mutable_publisher_client_profile(), publisher_client_profile_);
  protobuf_copy_message(*detail.mutable_other_client_profile(), other_client_profile_);

  detail.mutable_confirmation()->clear();
  // 系统同质化订单不需要dump数据，否则数量比较大可能超过存储上限
  if (is_auction_order() || (publisher_.zone_id() > 0 && publisher_.user_id() > 0)) {
    detail.mutable_confirmation()->insert(checked_confirmation_.begin(), checked_confirmation_.end());
  }
  detail.set_auction_confirmation_key(auction_confirmation_key_);

  detail.set_data_version(db_dirty_sequence_current_);

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t order_ticket::dump(rpc::context& ctx, atfw::trade::DTradeOrderTicketDetailMutable& mutable_detail,
                           atfw::trade::DTradeOrderTicketDetailImmutable& immutable_detail, bool need_immutable) {
  if (need_immutable) {
    dump_immutable(immutable_detail);
  }

  dump_mutable(ctx, mutable_detail);
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t order_ticket::dump(rpc::context& ctx,
                           atfw::trade::table_trade_order_ticket_detail_mutable_blob_data& mutable_db_data,
                           atfw::trade::table_trade_order_ticket_detail_immutable_blob_data& immutable_db_data,
                           bool need_immutable) {
  if (!wal_publisher_) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
  }

  if (nullptr == wal_publisher_->get_private_data()) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
  }

  int32_t ret = dump(ctx, *mutable_db_data.mutable_order_ticket_data_mutable(),
                     *immutable_db_data.mutable_order_ticket_data_immutable(), need_immutable);
  if (ret < 0) {
    return ret;
  }
  for (auto& confirmation : unchecked_confirmation_) {
    if (!confirmation.second) {
      continue;
    }
    protobuf_copy_message((*mutable_db_data.mutable_unchecked_confirmation())[confirmation.first],
                          *confirmation.second);
  }
  mutable_db_data.set_delay_ticket_state(delay_delay_ticket_state_);

  mutable_db_data.set_event_id_allocator(event_id_alloc_);

  FCTXLOGDEBUG(ctx, "{} save. event_id_alloc_ {}", *this, event_id_alloc_);

  {
    const int64_t* last_removed_key = wal_publisher_->get_log_manager().get_last_removed_key();
    if (nullptr != last_removed_key) {
      mutable_db_data.set_last_removed_log_event_id(*last_removed_key);
    }
  }

  mutable_db_data.mutable_event_logs()->Reserve(
      static_cast<int>(wal_publisher_->get_log_manager().get_all_logs().size()));
  for (auto& log : wal_publisher_->get_log_manager().get_all_logs()) {
    if (log) {
      protobuf_copy_message(*mutable_db_data.add_event_logs(), *log);
    }
  }

  order_ticket_storege_type wal_storage{mutable_db_data};
  order_ticket_wal_publisher_context wal_ctx{ctx, ret, logic_config::me()->get_local_server_id(), nullptr};
  wal_publisher_->dump(wal_storage, wal_ctx);
  if (ret < 0) {
    return ret;
  }

  atframework::distributed_system::transaction_participator_handle::snapshot_type transaction_storage;
  if (transaction_participator_handle_) {
    transaction_participator_handle_->dump(transaction_storage);
    if (!mutable_db_data.mutable_transaction_storage()->PackFrom(transaction_storage)) {
      FCTXLOGDEBUG(ctx, "{} pack transaction storage failed, msg: {}", *this,
                   transaction_storage.InitializationErrorString());
      return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
    }
  }

  protobuf_copy_message(*mutable_db_data.mutable_lock(), lock_);
  protobuf_copy_message(*mutable_db_data.mutable_fetch_lock(), fetch_lock_);

  // Dump subscribers
  if (wal_publisher_) {
    auto subscriber_range = wal_publisher_->subscriber_all_range();
    for (; subscriber_range.first != subscriber_range.second; ++subscriber_range.first) {
      if (!(*subscriber_range.first).second) {
        continue;
      }

      if (!(*subscriber_range.first).second->get_private_data().data) {
        continue;
      }

      uint64_t server_instance_id = (*subscriber_range.first).second->get_private_data().data->get_server_instance_id();
      if (0 == server_instance_id) {
        continue;
      }

      auto dump_subscriber = mutable_db_data.add_subscriber();
      if (nullptr == dump_subscriber) {
        continue;
      }
      auto last_heartbeat = (*subscriber_range.first).second->get_last_heartbeat_time_point().time_since_epoch();

      protobuf_copy_message(*dump_subscriber->mutable_user_key(), (*subscriber_range.first).first);
      dump_subscriber->set_server_instance_id(server_instance_id);
      dump_subscriber->mutable_last_heartbeat_time_point()->set_seconds(
          static_cast<int64_t>(std::chrono::duration_cast<std::chrono::seconds>(last_heartbeat).count()));
      dump_subscriber->mutable_last_heartbeat_time_point()->set_nanos(static_cast<int32_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(last_heartbeat).count() % 1000000000));
    }
  }

  mutable_db_data.set_last_process_order_server_id(logic_config::me()->get_local_server_id());
  return ret;
}

rpc::result_code_type order_ticket::save(rpc::context& ctx) {
  if (!is_writeable()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE);
  }

  rpc::result_code_type::value_type ret = 0;
  int32_t db_save_sequence = ++db_save_sequence_next_;

  while (is_io_task_running()) {
    ++db_save_waiting_counter_;
    ret = RPC_AWAIT_CODE_RESULT(await_io_task_running(ctx));
    --db_save_waiting_counter_;
    if (ret < 0) {
      RPC_RETURN_CODE(ret);
    }

    if (db_save_sequence_done_ >= db_save_sequence) {
      RPC_RETURN_CODE(ret);
    }
  }

  auto self = shared_from_this();
  auto invoke_result = rpc::async_invoke(
      ctx, "order_ticket.save", [self, db_save_sequence](rpc::context& child_ctx) -> rpc::result_code_type {
        {
          auto reset_task = gsl::finally([&]() {
            if (task_type_trait::get_task_id(self->io_task_) == child_ctx.get_task_context().task_id) {
              task_type_trait::reset_task(self->io_task_);
            }
          });

          FCTXLOGDEBUG(child_ctx, "{} start dump to DB", *self);
          rpc::shared_message<tgf_trade_storage::order_detail> db_table{child_ctx};
          int32_t db_record_version = self->db_record_version_;
          db_table->set_area_code(self->get_area_code());
          db_table->set_trade_order_tick_id(self->get_order_ticket_id());

          // replace时使用 order_detail_unstable_blob_data
          self->dump_mutable(child_ctx, *db_table->mutable_order_detail_unstable_blob_data());

          int32_t order_ticket_db_overflow_retry_times =
              tradesvr_order_get_service_cfg().order_ticket_db_overflow_retry_times();
          bool skip_save_overflow = false;
          // 数据量过大则中断此订单的落地，防止反复重试影响其他订单
          auto db_table_byte_size_long = db_table->ByteSizeLong();
          if (order_ticket_db_overflow_retry_times > 0 &&
              self->db_overflow_count_ > order_ticket_db_overflow_retry_times) {
            if (db_table_byte_size_long > kOrderDetailMaxBlobBytes) {
              self->refresh_feature_limit(child_ctx);
              ++self->db_overflow_count_;
              skip_save_overflow = true;
            } else {
              self->db_overflow_count_ = 0;
            }
          }

          int32_t before_record_version = db_record_version;
          int64_t db_dirty_sequence = self->db_dirty_sequence_current_;

          if (self->db_save_previous_failed_) {
            global_order_manager::me()->global_metrics_increase_order_ticket_db_save_retry_counter();
          }

          // 先设置为无需再保存，以防循环设置保存任务
          self->db_save_interval_dirty_ = false;
          int32_t res = PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
          if (!skip_save_overflow) {
            res = RPC_AWAIT_CODE_RESULT(tgf_trade_storage::replace_mutable(child_ctx, *db_table, db_record_version));
          }
          if (res < 0) {
            self->db_save_previous_failed_ = true;

            FCTXLOGERROR(child_ctx, "{} save failed, result: {}({})", *self, res,
                         protobuf_mini_dumper_get_error_msg(res));
            // 过大溢出,试几次都失败则放弃保存，转为纯内存模式
            if (db_table_byte_size_long > kOrderDetailMaxBlobBytes) {
              self->refresh_feature_limit(child_ctx);
              ++self->db_overflow_count_;
            }

            if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
              global_order_manager::me()->add_io_event_busy();
              self->is_last_save_timeout_ = true;
            } else if (db_table_byte_size_long > 60000) {
              // TODO(owentou): 调试日志：订单数据过大
              rpc::shared_message<tgf_trade_storage::order_detail> debug_db_table{child_ctx};
              debug_db_table->set_area_code(self->get_area_code());
              debug_db_table->set_trade_order_tick_id(self->get_order_ticket_id());

              // replace时使用 order_detail_unstable_blob_data
              self->dump_mutable(child_ctx, *debug_db_table->mutable_order_detail_unstable_blob_data());
              FWLOGWARNING("{} DB blob too large:\n{}", *self, debug_db_table->DebugString());
            }

            bool need_reset_timer = false;
            if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND ||
                res == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
              if (self->data_state_ == object_state::kWritable || self->data_state_ == object_state::kReadable) {
                need_reset_timer = true;
              }
              self->clear_data(object_state::kNotFound);
            } else if (res == PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION) {
              FCTXLOGERROR(child_ctx, "{} old version, except: {}", *self, before_record_version);
              if (self->data_state_ == object_state::kWritable || self->data_state_ == object_state::kReadable) {
                if (self->is_last_save_timeout_) {
                  rpc::shared_message<tgf_trade_storage::order_detail> tmp_db_table{child_ctx};
                  db_record_version = 0;
                  rpc::result_code_type::value_type tmp_res = RPC_AWAIT_CODE_RESULT(
                      tgf_trade_storage::get(child_ctx, {self->get_area_code(), self->get_order_ticket_id()},
                                             tmp_db_table, &db_record_version));
                  if (tmp_res == 0) {
                    if (tmp_db_table->order_detail_unstable_blob_data().last_process_order_server_id() ==
                        logic_config::me()->get_local_server_id()) {
                      //
                      // 因为前一次的save超时，tcaplus版本其实已经更新，这里用的新的版本号立即保存一次
                      self->dump_mutable(child_ctx, *tmp_db_table->mutable_order_detail_unstable_blob_data());
                      res = RPC_AWAIT_CODE_RESULT(
                          tgf_trade_storage::replace_mutable(child_ctx, *tmp_db_table, db_record_version));
                      if (res != 0) {
                        // 保存失败，这里强制覆盖本地的版本号，等待下一次save，不做其他的处理
                        self->db_record_version_ = db_record_version;
                        self->db_save_interval_dirty_ = true;
                        need_reset_timer = true;
                        FCTXLOGERROR(
                            child_ctx,
                            "{} TABLE_TRADE_ORDER_TICKET_DETAIL set version save version:{} is_timeout:{} res:{}",
                            *self, self->db_record_version_, self->is_last_save_timeout_, res);

                      } else {
                        FCTXLOGINFO(child_ctx,
                                    "{} TABLE_TRADE_ORDER_TICKET_DETAIL save version:{} is_timeout:{} res:{}", *self,
                                    db_record_version, self->is_last_save_timeout_, res);
                      }

                    } else {
                      self->clear_data(object_state::kKey);
                      self->db_fix_mode_ = db_fix_mode::kOldVersion;

                      need_reset_timer = true;
                      FCTXLOGINFO(child_ctx, "{} TABLE_TRADE_ORDER_TICKET_DETAIL server change {} != {}", *self,
                                  tmp_db_table->order_detail_unstable_blob_data().last_process_order_server_id(),
                                  logic_config::me()->get_local_server_id());
                    }
                  } else {
                    if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND ||
                        res == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
                      self->clear_data(object_state::kNotFound);
                      need_reset_timer = true;
                    }
                    FCTXLOGERROR(child_ctx, "{} TABLE_TRADE_ORDER_TICKET_DETAIL get order detail failed res: {}", *self,
                                 res);
                  }
                } else {
                  self->clear_data(object_state::kKey);
                  self->db_fix_mode_ = db_fix_mode::kOldVersion;

                  need_reset_timer = true;
                  FCTXLOGINFO(child_ctx, "{} TABLE_TRADE_ORDER_TICKET_DETAIL already in server", *self);
                }
                // self->clear_data(object_state::kKey);
                // self->db_fix_mode_ = db_fix_mode::kOldVersion;

                // need_reset_timer = true;
              }
            } else {
              self->db_save_interval_dirty_ = self->db_dirty_sequence_saved_ != self->db_dirty_sequence_current_;
              need_reset_timer = self->db_save_interval_dirty_;
            }

            // 错误流程要立刻触发定时器，指定索引移出。
            // 如果当前节点已移出，则不需要后续操作了。
            // 如果当前节点仍在服务，需要触发重新拉取的流程后重新插入索引。
            if (need_reset_timer) {
              if (task_type_trait::get_task_id(self->io_task_) == child_ctx.get_task_context().task_id) {
                task_type_trait::reset_task(self->io_task_);
              }
              global_order_manager::me()->force_trigger_order_ticket_timer(child_ctx, self);
            }

            if (res != 0) {
              RPC_RETURN_CODE(res);
            } else {
              // old version错误已纠正，继续后面的逻辑
              // 如果订单已结束，刷新TTL
              if (self->is_final_finished()) {
                int64_t ttl_ms = excel::get_const_config().trade_order_detail_ttl_hour() *
                                 atfw::util::time::time_utility::HOUR_SECONDS * 1000;
                if (ttl_ms <= 0) {
                  ttl_ms = atfw::util::time::time_utility::DAY_SECONDS * 7000;
                }
                RPC_AWAIT_IGNORE_RESULT(tgf_trade_storage::set_ttl(child_ctx,
                                                                   {self->get_area_code(), self->get_order_ticket_id()},
                                                                   static_cast<uint64_t>(ttl_ms), false));
              }
            }
          }
          if (!skip_save_overflow) {
            self->db_save_previous_failed_ = false;
            self->db_overflow_count_ = 0;
          }

          self->is_last_save_timeout_ = false;
          // 移除之后由gamesvr负责删除，要确保挂单方获取到了数据后才能TTL删除
          if (skip_save_overflow) {
            FCTXLOGINFO(child_ctx, "{} skip save to DB because db_overflow, version={}", *self, db_record_version);
          } else {
            FCTXLOGINFO(child_ctx, "{} save to DB success, version={}", *self, db_record_version);
          }

          if (self->db_save_sequence_done_ < db_save_sequence) {
            self->db_save_sequence_done_ = db_save_sequence;
          }
          if (self->db_dirty_sequence_saved_ < db_dirty_sequence) {
            self->db_dirty_sequence_saved_ = db_dirty_sequence;
          }
          self->db_record_version_ = db_record_version;

          if (self->db_dirty_sequence_saved_ != self->db_dirty_sequence_current_ && !self->db_save_interval_dirty_) {
            self->db_save_interval_dirty_ = true;
            self->db_save_next_inverval_time_ = atfw::util::time::time_utility::get_now();

            // 如果上次保存之后又有新的变化，再次设置保存定时器
            global_order_manager::me()->force_trigger_order_ticket_timer(child_ctx, self);
          }
        }

        // 发送 async job 通知，一般不会特别多。暂时不用并行
        int64_t send_snapshot_count = 0;
        while (!self->notify_async_job_snapshot_.empty()) {
          auto iter = self->notify_async_job_snapshot_.begin();
          uint32_t player_zone_id = (*iter).zone_id();
          uint64_t player_user_id = (*iter).user_id();
          self->notify_async_job_snapshot_.erase(iter);
          ++send_snapshot_count;

          rpc::shared_message<PROJECT_NAMESPACE_ID::table_user_async_jobs_blob_data> job_data{child_ctx};
          protobuf_copy_message(*job_data->mutable_trade_order()->mutable_data()->mutable_ticket_key(),
                                self->get_ticket_key());
          job_data->mutable_trade_order()->mutable_data()->set_ticket_martet_id(self->get_trade_market_id());
          self->dump_snapshot(child_ctx, *job_data->mutable_trade_order()->mutable_data()->mutable_snapshot());
          RPC_AWAIT_IGNORE_RESULT(rpc::db::async_jobs::add_jobs(child_ctx, PROJECT_NAMESPACE_ID::EN_PAJT_TRADE,
                                                                player_user_id, player_zone_id, *job_data, false));
        }

        if (send_snapshot_count > 0 && !global_order_manager::is_instance_destroyed()) {
          global_order_manager::me()->global_metrics_increase_order_ticket_dump_wal_snapshot_counter(
              send_snapshot_count);
        }

        RPC_RETURN_CODE(0);
      });

  if (invoke_result.is_error()) {
    FCTXLOGERROR(ctx, "{} start save to DB failed, res: {}({})", *this, *invoke_result.get_error(),
                 protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));
    RPC_RETURN_CODE(*invoke_result.get_error());
  }

  if (invoke_result.is_success() && !task_type_trait::is_exiting(*invoke_result.get_success())) {
    io_task_ = *invoke_result.get_success();
  }

  ret = RPC_AWAIT_CODE_RESULT(await_io_task_running(ctx));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  ret = task_type_trait::get_result(*invoke_result.get_success());
  RPC_RETURN_CODE(ret);
}

void order_ticket::refresh_feature_limit(rpc::context& ctx) {
  // 执行带确认成交单
  process_confirmation_checking(ctx);
  update_next_confirmation_checkpoint(ctx);

  // 清理无效的订阅者
  auto now = ctx.logical_now();

  // WAL
  if (wal_publisher_) {
    int32_t result_code = 0;
    order_ticket_wal_publisher_context wal_ctx{ctx, result_code, logic_config::me()->get_local_server_id(), nullptr};
    wal_publisher_->tick(now, wal_ctx);
  }

  // 清理过多且过期的事件日志
  cleanup_event_logs();

  // 可能是自动保存触发的refresh，先广播一波日志
  broadcast_event_logs(ctx);

  // 事务 Tick
  if (transaction_participator_handle_) {
    transaction_participator_handle_->tick(ctx, now);
  }

  while (!transaction_participator_data_cache_expire_timepoint_.empty()) {
    if (transaction_participator_data_cache_expire_timepoint_.begin()->first >= now) {
      break;
    }
    transaction_participator_data_cache_.erase(transaction_participator_data_cache_expire_timepoint_.begin()->second);
    transaction_participator_data_cache_expire_timepoint_.erase(
        transaction_participator_data_cache_expire_timepoint_.begin());
  }
}

gsl::string_view order_ticket::get_status_name() const noexcept {
  if (data_state_ == object_state::kKey) {
    return "key";
  }

  if (data_state_ == object_state::kNotFound) {
    return "not found";
  }

  if (data_state_ == object_state::kReadable) {
    if (is_pending()) {
      return "readable+pending";
    } else if (is_trading()) {
      return "readable+trading";
    } else if (is_final_finished()) {
      return "readable+finished";
    } else if (is_finished()) {
      return "readable+finishing";
    }
    return "readable";
  }

  if (data_state_ == object_state::kWritable) {
    if (is_pending()) {
      return "writable+pending";
    } else if (is_trading()) {
      return "writable+trading";
    } else if (is_final_finished()) {
      return "writable+finished";
    } else if (is_finished()) {
      return "writable+finishing";
    }
    return "writable";
  }

  return "UNKNOWN";
}

order_ticket_wal_publisher_type& order_ticket::get_wal_publisher() noexcept { return *wal_publisher_; }

const order_ticket_wal_publisher_type& order_ticket::get_wal_publisher() const noexcept { return *wal_publisher_; }

void order_ticket::broadcast_event_logs(::rpc::context& ctx) {
  // WAL
  if (wal_publisher_) {
    int32_t result_code = 0;
    order_ticket_wal_publisher_context wal_ctx{ctx, result_code, logic_config::me()->get_local_server_id(), nullptr};
    wal_publisher_->broadcast(wal_ctx);
  }

  cleanup_event_logs();
}

int64_t order_ticket::alloc_event_id() noexcept {
  if (event_id_alloc_ < 2) {
    event_id_alloc_ = 2;

    wal_publisher_->get_log_manager().set_last_removed_key(1);

    // 故障恢复优化
    int64_t reset_event_id_start =
        atfw::util::time::time_utility::get_sys_now() * 1000 + atfw::util::time::time_utility::get_now_usec() / 1000;
    if (reset_event_id_start > event_id_alloc_) {
      event_id_alloc_ = reset_event_id_start;
    }
  }

  return ++event_id_alloc_;
}

bool order_ticket::subscribable(const PROJECT_NAMESPACE_ID::DUserIDKey& user_key) const noexcept {
  if (user_key.zone_id() == 0 || user_key.user_id() == 0) {
    return false;
  }

  if (user_key.zone_id() == publisher_.zone_id() && user_key.user_id() == publisher_.user_id()) {
    return true;
  }

  if (is_auction_order()) {
    if (user_key.zone_id() == meta_.auction_order().auction_order_meta().user_key().zone_id() &&
        user_key.user_id() == meta_.auction_order().auction_order_meta().user_key().user_id()) {
      return true;
    }
    if (user_key.zone_id() == meta_.auction_order().bid_order_meta().user_key().zone_id() &&
        user_key.user_id() == meta_.auction_order().bid_order_meta().user_key().user_id()) {
      return true;
    }
  }

  return false;
}

void order_ticket::subscribe(rpc::context& ctx, uint64_t server_inst_id,
                             const PROJECT_NAMESPACE_ID::DUserIDKey& user_key,
                             const atfw::trade::DTradeOrderHeartbeatData& req) {
  subscribe(ctx, server_inst_id, user_key, req.event_id());
}

void order_ticket::subscribe(rpc::context& ctx, uint64_t server_inst_id,
                             const PROJECT_NAMESPACE_ID::DUserIDKey& user_key, int64_t event_id) {
  if (user_key.zone_id() == 0 || user_key.user_id() == 0) {
    return;
  }

  int32_t result_code = 0;
  order_ticket_wal_publisher_context wal_ctx{ctx, result_code, logic_config::me()->get_local_server_id(), &user_key};

  order_ticket_subscriber::ptr_type subscriber;
  atfw::util::distributed_system::wal_time_point now = ctx.logical_now();
  if (wal_publisher_) {
    // Use find_subscriber to trigger expired when need
    auto sub = wal_publisher_->find_subscriber(user_key, wal_ctx);
    if (sub != nullptr) {
      subscriber = sub->get_private_data().data;
    }
  }

  if (subscriber) {
    subscriber->update_heartbeat(server_inst_id);
    if (wal_publisher_) {
      wal_publisher_->receive_subscribe_request(user_key, event_id, now, wal_ctx);
    }
  } else {
    FCTXLOGDEBUG(ctx, "{} create subscriber for {}:{} (from server id {}) with event id {}", *this, user_key.zone_id(),
                 user_key.user_id(), server_inst_id, event_id);
    subscriber = order_ticket_subscriber::create(*this, user_key, wal_ctx, now, event_id, server_inst_id);
    if (!subscriber) {
      FCTXLOGERROR(ctx, "order_ticket_subscriber::create failed");
      return;
    }
  }
}

void order_ticket::unsubscribe(rpc::context& ctx, const PROJECT_NAMESPACE_ID::DUserIDKey& user_key) {
  int32_t result_code = 0;
  order_ticket_wal_publisher_context wal_ctx{ctx, result_code, logic_config::me()->get_local_server_id(), nullptr};

  // 移除WAL订阅
  if (wal_publisher_) {
    wal_publisher_->remove_subscriber(user_key, atfw::util::distributed_system::wal_unsubscribe_reason::kClientRequest,
                                      wal_ctx);
  }
}

int64_t order_ticket::get_current_price() const noexcept {
  switch (meta_.type_case()) {
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
      return meta_.sales_order().unit_price();
      break;
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder:
      return meta_.purchase_order().current_unit_price();
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder:
      return std::max(meta_.auction_order().auction_order_meta().origin_price(),
                      meta_.auction_order().auction_order_meta().current_price());
    default:
      break;
  }

  return -1;
}

int64_t order_ticket::get_fixed_price() const noexcept {
  switch (meta_.type_case()) {
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
      return meta_.sales_order().unit_price();
      break;
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder:
      return meta_.purchase_order().current_unit_price();
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder:
      return meta_.auction_order().auction_order_meta().fixed_price();
    default:
      break;
  }

  return -1;
}

bool order_ticket::check_price(atfw::trade::EnTradePriceMode price_mode, int64_t min_price,
                               int64_t max_price) const noexcept {
  int64_t price;
  if (atfw::trade::EN_TRADE_PRICE_MODE_FIXED == price_mode) {
    price = get_fixed_price();

    // 拍卖的一口价搜索如果不允许一口价则跳过
    if (price <= 0 && is_auction_order()) {
      return false;
    }
  } else {
    price = get_current_price();
  }

  return price >= min_price && (max_price < 0 || price <= max_price);
}

atfw::trade_api::trade_order_ticket_price_index_key order_ticket::get_current_price_index() const noexcept {
  if (is_finished()) {
    return get_invalid_price_index();
  }

  if (is_pending()) {
    return {atfw::trade::EN_TRADE_PRICE_MODE_CURRENT,
            atfw::trade_api::trade_order_ticket_price_index_key::get_invalid_instance().price, get_order_ticket_id()};
  }

  return {atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, get_current_price(), get_order_ticket_id()};
}

atfw::trade_api::trade_order_ticket_price_index_key order_ticket::get_fixed_price_index() const noexcept {
  if (is_pending()) {
    return {atfw::trade::EN_TRADE_PRICE_MODE_FIXED,
            atfw::trade_api::trade_order_ticket_price_index_key::get_invalid_instance().price, get_order_ticket_id()};
  }

  return {atfw::trade::EN_TRADE_PRICE_MODE_FIXED, get_fixed_price(), get_order_ticket_id()};
}

atfw::trade_api::trade_order_ticket_recommend_score_index_key order_ticket::get_recommend_score_index() const noexcept {
  if (is_finished()) {
    return get_invalid_sp_index();
  }

  if (is_pending()) {
    atfw::trade_api::trade_order_ticket_recommend_score_index_key invalid_instance =
        atfw::trade_api::trade_order_ticket_recommend_score_index_key::get_invalid_instance();
    invalid_instance.order_ticket_id = get_order_ticket_id();
    return invalid_instance;
  }

  return current_global_recommend_score_index_;
}

void order_ticket::update_recommend_score_index(rpc::context& ctx) {
  // 如果还在数据加载阶段，key是不完整的
  if (!is_readable()) {
    return;
  }

  auto& key = get_product_key();
  auto sp_info = global_order_manager::me()->get_current_product_sp_info_by_product_key(key);
  if (!sp_info) {
    FCTXLOGERROR(ctx, "get_current_product_sp_info_by_product_key failed by product_key:{}:{}:{}", key.area_code(),
                 key.trade_market_id(), key.trade_product_id());
    return;
  }

  if (label_equipment_rating_ > 0) {
    int64_t use_price = get_fixed_price();
    auto current_recommend_score_index_price_mode = atfw::trade::EnTradePriceMode::EN_TRADE_PRICE_MODE_FIXED;
    if (use_price <= 0) {
      use_price = get_current_price();
      current_recommend_score_index_price_mode = atfw::trade::EnTradePriceMode::EN_TRADE_PRICE_MODE_CURRENT;
    }
    current_global_recommend_score_index_ = atfw::trade_api::trade_order_ticket_recommend_score_index_key{
        label_equipment_rating_, use_price, get_order_ticket_id(), get_label_rarity(),
        current_recommend_score_index_price_mode};
  } else {
    // 临时兼容老逻辑
    constexpr const int64_t ratio = 1000000;

    // 按照现在的需求，推荐分为装备强度价值评分，不会超过 int32
    atfw::trade_api::trade_order_ticket_price_index_key price_index = get_current_price_index();
    if (!price_index.is_valid()) {
      current_global_recommend_score_index_ = atfw::trade_api::trade_order_ticket_recommend_score_index_key{
          0, 0, get_order_ticket_id(), get_label_rarity(), price_index.price_type};
      return;
    }

    int64_t sp = sp_info->total_sp_info().standard_price();
    if (sp <= 0) {
      sp = 1000;
    }
    current_global_recommend_score_index_ = {price_index.price * ratio / sp, price_index.price, get_order_ticket_id(),
                                             get_label_rarity(), price_index.price_type};
  }
}

std::pair<int64_t, int32_t> order_ticket::get_onsale_price() const noexcept {
  switch (meta_.type_case()) {
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
      return {meta_.sales_order().unit_price() * meta_.sales_order().unit_count(),
              meta_.sales_order().left_item_count()};
      break;
    default:
      break;
  }

  return {0, 0};
}

bool order_ticket::is_pending() const noexcept {
  if (is_finished()) {
    return false;
  }

  return get_effective_timepoint().first > atfw::util::time::time_utility::get_now();
}

bool order_ticket::is_trading() const noexcept {
  if (!is_readable()) {
    return false;
  }

  return meta_.ticket_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING;
}

order_ticket::global_price_index_mode order_ticket::get_global_price_index_mode() const noexcept {
  if (is_sales_order() || is_purchase_order()) {
    return global_price_index_mode::kBasic;
  }

  return global_price_index_mode::kAll;
}

bool order_ticket::is_global_recommand_index_available() const noexcept {
  return !is_sales_order() && !is_purchase_order();
}

bool order_ticket::create_confirm(rpc::context& ctx, uint64_t operator_server_id,
                                  const PROJECT_NAMESPACE_ID::DUserIDKey* operator_user_key) {
  if (!is_writeable()) {
    FCTXLOGERROR(ctx, "{} should not call this function without check writable", *this);
    return false;
  }

  bool ret = false;
  if (meta_.ticket_state() <= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNPROCESSED) {
    if (is_pending()) {
      switch_state_to(ctx, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE);
    } else {
      switch_state_to(ctx, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
    }

    ret = true;

    if (wal_publisher_) {
      wal_publisher_->get_log_manager().set_last_removed_key(1);
    }

    write_oss_publish_order(ctx);
  }

  // auto subscribe
  do {
    if (operator_server_id == 0 || nullptr == operator_user_key) {
      break;
    }
    if (operator_user_key->zone_id() == 0 || operator_user_key->user_id() == 0) {
      break;
    }

    subscribe(ctx, operator_server_id, *operator_user_key, 0);
  } while (false);

  return ret;
}

bool order_ticket::start_trading(rpc::context& ctx) {
  if (!is_writeable()) {
    FCTXLOGERROR(ctx, "{} should not call this function without check writable", *this);
    return false;
  }

  if (meta_.ticket_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING) {
    return false;
  }

  if (is_finished() || is_pending()) {
    return false;
  }

  switch_state_to(ctx, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
  return true;
}

int32_t order_ticket::close_trading(rpc::context& ctx, atfw::trade::EnTradeOrderTicketState to_state) {
  return close_trading(ctx, to_state, false);
}

int32_t order_ticket::confirm_trading(rpc::context& ctx) {
  if (meta_.ticket_state() >= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION ||
      delay_delay_ticket_state_ >= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED;
  }

  if (!is_writeable()) {
    FCTXLOGERROR(ctx, "{} should not call this function without check writable", *this);
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE;
  }

  if (!lockable(ctx)) {
    if (global_order_manager::me()->is_open_pressure_test()) {
      FWLOGWARNING("order {} is_purchase {} locked by {} {}", meta_.trade_order_ticket_id(), meta_.has_purchase_order(),
                   lock_.lock_by_server_id(), lock_.lock_by_server_name());
    }
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED;
  }

  if (is_auction_order()) {
    if (!meta_.auction_order().has_bid_order_meta() || !meta_.auction_order().bid_order_meta().has_user_key() ||
        meta_.auction_order().bid_order_meta().bid_trade_order_ticket_id() == 0) {
      return close_trading(ctx, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION);
    }

    rpc::context::message_holder<atfw::trade::trade_order_confirmation> unchecked_confirmation{ctx};

    auto market_cfg = excel::get_ExcelTradeMarket_by_id(meta_.trade_product_key().trade_market_id());

    unchecked_confirmation->set_confirmation_key(auction_confirmation_key_);
    unchecked_confirmation->set_confirmation_type(atfw::trade::EN_TRADE_CONFIRMATION_TYPE_SYSTEM_CONFIRM);
    unchecked_confirmation->mutable_confirm_timepoint()->set_seconds(atfw::util::time::time_utility::get_now());

    protobuf_copy_message(*unchecked_confirmation->mutable_product_profile(), product_profile_);

    protobuf_copy_message(*unchecked_confirmation->mutable_sales_item_data(), item_);
    protobuf_copy_message(*unchecked_confirmation->mutable_sales_client_profile(), publisher_client_profile_);

    protobuf_copy_message(*unchecked_confirmation->mutable_purchase_client_profile(), other_client_profile_);

    protobuf_copy_message(*unchecked_confirmation->mutable_sales_server_profile()->mutable_user_key(),
                          meta_.auction_order().auction_order_meta().user_key());
    protobuf_copy_message(*unchecked_confirmation->mutable_purchase_server_profile()->mutable_user_key(),
                          meta_.auction_order().bid_order_meta().user_key());

    if (market_cfg) {
      unchecked_confirmation->mutable_purchase_item_data()->mutable_basic()->set_type_id(market_cfg->currency_type());
    }
    unchecked_confirmation->mutable_purchase_item_data()->mutable_basic()->set_count(
        meta_.auction_order().auction_order_meta().current_price());

    make_unchecked_confirmation(ctx, *unchecked_confirmation, item_.basic().count());
  }

  close_trading(ctx, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, true);
  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

bool order_ticket::auto_confirm_trading(rpc::context& ctx) {
  if (!is_auction_order()) {
    return false;
  }

  if (!is_writeable() || !lockable(ctx) || is_finished()) {
    return false;
  }

  int32_t fixed_price = meta_.auction_order().auction_order_meta().fixed_price();
  if (fixed_price > 0 && meta_.auction_order().auction_order_meta().current_price() >= fixed_price) {
    return confirm_trading(ctx) >= 0;
  }

  return false;
}

bool order_ticket::lockable(rpc::context& ctx, uint64_t ignore_server_id,
                            gsl::string_view ignore_server_name) const noexcept {
  if (lock_.lock_by_server_id() == 0 && lock_.lock_by_server_name().empty()) {
    return true;
  }

  if (lock_.lock_by_server_id() != 0 && ignore_server_id == lock_.lock_by_server_id()) {
    return true;
  }

  if (!lock_.lock_by_server_name().empty() && ignore_server_name == lock_.lock_by_server_name()) {
    return true;
  }

  auto timeout = protobuf_to_system_clock(lock_.lock_timeout());
  if (timeout >= ctx.logical_now()) {
    return false;
  } else {
    const_cast<atfw::trade::trade_order_ticket_key*>(&lock_)->Clear();
    return true;
  }
}

bool order_ticket::unlock(rpc::context& ctx, uint64_t expected_server_id,
                          gsl::string_view expected_server_name) noexcept {
  if (!is_writeable()) {
    return false;
  }

  bool allowed = false;
  if (expected_server_id == 0 && expected_server_name.empty()) {
    allowed = true;
  } else if (expected_server_id != 0 && expected_server_id == lock_.lock_by_server_id()) {
    allowed = true;
  } else if (!expected_server_name.empty() && expected_server_name == lock_.lock_by_server_name()) {
    allowed = true;
  }

  if (allowed) {
    if (lock_.lock_by_server_id() != 0 || !lock_.lock_by_server_name().empty()) {
      make_db_new_dirty(ctx);
    }

    lock_.Clear();

    auto_confirm_trading(ctx);
  }
  return allowed;
}

void order_ticket::mark_snapshot_sync(const PROJECT_NAMESPACE_ID::DUserIDKey& user_key) {
  if (user_key.zone_id() == 0 || user_key.user_id() == 0) {
    return;
  }

  notify_async_job_snapshot_.insert(user_key);
}

int32_t order_ticket::lock(rpc::context& ctx, const atfw::trade::trade_order_ticket_key& transaction_data) {
  if (!is_writeable()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE;
  }

  if (transaction_data.lock_by_server_id() == 0 || transaction_data.lock_by_server_name().empty()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  auto timeout = protobuf_to_system_clock(transaction_data.lock_timeout());
  if (timeout <= ctx.logical_now()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCK_TIMEOUT;
  }

  if (!lockable(ctx, transaction_data.lock_by_server_id(), transaction_data.lock_by_server_name())) {
    if (global_order_manager::me()->is_open_pressure_test()) {
      FWLOGWARNING("order {} is_purchase {} locked by {} {}. failed to new lock {} {}", meta_.trade_order_ticket_id(),
                   meta_.has_purchase_order(), lock_.lock_by_server_id(), lock_.lock_by_server_name(),
                   transaction_data.lock_by_server_id(), transaction_data.lock_by_server_name());
    }
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED;
  }

  if (transaction_data.lock_by_server_id() != lock_.lock_by_server_id() ||
      transaction_data.lock_by_server_name() != lock_.lock_by_server_name() ||
      transaction_data.lock_timeout().seconds() != lock_.lock_timeout().seconds() ||
      transaction_data.lock_timeout().nanos() != lock_.lock_timeout().nanos()) {
    protobuf_copy_message(lock_, transaction_data);
    make_db_new_dirty(ctx);
  }
  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

std::pair<time_t, int64_t> order_ticket::get_effective_timepoint() const noexcept {
  if (!is_readable()) {
    return {0, 0};
  }

  return {meta_.valid_begin_timestamp().seconds(), get_order_ticket_id()};
}

std::pair<time_t, int64_t> order_ticket::get_expire_timepoint() const noexcept {
  if (!is_readable()) {
    return {0, 0};
  }

  return {meta_.valid_end_timestamp().seconds(), get_order_ticket_id()};
}

std::pair<time_t, int64_t> order_ticket::get_lock_timeout() const noexcept {
  if (!is_writeable()) {
    return {0, 0};
  }

  time_t timeout = lock_.lock_timeout().seconds();
  if (lock_.lock_timeout().nanos() > 0) {
    ++timeout;
  }
  return {timeout, get_order_ticket_id()};
}

std::pair<time_t, int64_t> order_ticket::get_next_confirmation_checkpoint() const noexcept {
  if (!is_readable()) {
    return {0, 0};
  }

  if (!meta_.has_next_confirmation_checkpoint()) {
    return {0, 0};
  }

  return {meta_.next_confirmation_checkpoint().seconds(), get_order_ticket_id()};
}

std::pair<time_t, int64_t> order_ticket::get_db_operation_protect_timepoint() const noexcept {
  return {db_operation_protect_time_, get_order_ticket_id()};
}

std::pair<time_t, int64_t> order_ticket::get_db_save_interval_dirty_timeout() const noexcept {
  if (!is_writeable()) {
    return {0, 0};
  }

  // db定时间隔保存
  time_t timeout =
      db_save_next_inverval_time_ +
      tradesvr_order_get_service_cfg().order_ticket_db_save_interval_base().seconds();

  return {timeout, get_order_ticket_id()};
}

bool order_ticket::is_in_any_stored_index() const noexcept {
  if (stored_slot_product_key_.trade_product_id() > 0 || stored_slot_product_key_.trade_market_id() > 0) {
    return true;
  }

  if (stored_slot_price_index_.is_valid()) {
    return true;
  }

  if (stored_slot_fixed_price_index_.is_valid()) {
    return true;
  }

  if (stored_global_current_price_index_.is_valid()) {
    return true;
  }

  if (stored_global_current_price_wearing_part_index_) {
    return true;
  }

  if (stored_global_current_price_gear_equip_sub_type_index_) {
    return true;
  }

  if (stored_global_current_price_affix_gear_set_index_) {
    return true;
  }

  if (stored_global_current_price_career_index_) {
    return true;
  }

  if (stored_global_fixed_price_index_.is_valid()) {
    return true;
  }

  if (stored_global_fixed_price_wearing_part_index_) {
    return true;
  }

  if (stored_global_fixed_price_gear_equip_sub_type_index_) {
    return true;
  }

  if (stored_global_fixed_price_affix_gear_set_index_) {
    return true;
  }

  if (stored_global_fixed_price_career_index_) {
    return true;
  }

  if (stored_global_recommend_wearing_part_index_) {
    return true;
  }

  if (stored_global_recommend_gear_equip_sub_type_index_) {
    return true;
  }

  if (stored_global_recommend_affix_gear_set_index_) {
    return true;
  }

  if (stored_global_recommend_career_index_) {
    return true;
  }

  if (stored_global_recommend_view_index_key_.is_valid()) {
    return true;
  }

  if (stored_global_recommend_score_index_.is_valid()) {
    return true;
  }

  if (stored_global_recommend_rarity_index_ >= 0) {
    return true;
  }

  if (stored_global_recommend_new_index_.recommend_score_key.is_valid()) {
    return true;
  }

  return false;
}

std::pair<time_t, int64_t> order_ticket::get_stored_slot_timer() const noexcept { return stored_slot_timer_; }

atfw::trade_api::trade_order_ticket_price_index_key order_ticket::get_stored_slot_price_index() const noexcept {
  return stored_slot_price_index_;
}

atfw::trade_api::trade_order_ticket_price_index_key order_ticket::get_stored_slot_fixed_price_index() const noexcept {
  return stored_slot_fixed_price_index_;
}

atfw::trade_api::trade_order_ticket_price_index_key order_ticket::get_stored_global_current_price_index()
    const noexcept {
  return stored_global_current_price_index_;
}

atfw::trade_api::trade_order_ticket_price_index_key order_ticket::get_stored_global_fixed_price_index() const noexcept {
  return stored_global_fixed_price_index_;
}

atfw::trade_api::trade_order_ticket_recommend_score_index_key order_ticket::get_stored_global_recommend_score_index()
    const noexcept {
  return stored_global_recommend_score_index_;
}

int32_t order_ticket::get_stored_global_recommend_rarity_index() const noexcept {
  return stored_global_recommend_rarity_index_;
}

const order_ticket::recommend_publish_new_info& order_ticket::get_stored_global_recommend_new_index() const noexcept {
  return stored_global_recommend_new_index_;
}

time_t order_ticket::get_current_publish_timepoint() const noexcept {
  time_t timepoint_unit = excel::get_const_config().trade_order_publish_new_unit().seconds();
  if (timepoint_unit <= 0) {
    timepoint_unit = 60;
  }
  return meta_.ticket_publish_timestamp().seconds() / timepoint_unit;
}

order_ticket::recommend_publish_new_info order_ticket::get_current_global_recommend_new_index() const noexcept {
  recommend_publish_new_info ret;
  ret.recommend_score_key = get_recommend_score_index();
  if (ret.recommend_score_key == order_ticket::get_invalid_sp_index()) {
    ret.timepoint = -1;
    ret.rarity = 0;
    return ret;
  }

  ret.timepoint = get_current_publish_timepoint();
  ret.rarity = get_label_rarity();

  return ret;
}

void order_ticket::patch_publisher_in_meta() {
  if (publisher_.zone_id() == 0 || publisher_.user_id() == 0) {
    return;
  }

  if (is_purchase_order()) {
    if (!meta_.purchase_order().has_user_key() || meta_.purchase_order().user_key().zone_id() == 0 ||
        meta_.purchase_order().user_key().user_id()) {
      protobuf_copy_message(*meta_.mutable_purchase_order()->mutable_user_key(), publisher_);
    }
  } else if (is_sales_order()) {
    if (!meta_.sales_order().has_user_key() || meta_.sales_order().user_key().zone_id() == 0 ||
        meta_.sales_order().user_key().user_id()) {
      protobuf_copy_message(*meta_.mutable_sales_order()->mutable_user_key(), publisher_);
    }
  } else if (is_auction_order()) {
    if (!meta_.auction_order().auction_order_meta().has_user_key() ||
        meta_.auction_order().auction_order_meta().user_key().zone_id() == 0 ||
        meta_.auction_order().auction_order_meta().user_key().user_id()) {
      protobuf_copy_message(*meta_.mutable_auction_order()->mutable_auction_order_meta()->mutable_user_key(),
                            publisher_);
    }
  }
}

void order_ticket::update_next_confirmation_checkpoint(rpc::context& ctx) {
  if (!is_writeable()) {
    return;
  }

  if (unchecked_confirmation_.empty()) {
    if (meta_.has_next_confirmation_checkpoint()) {
      meta_.clear_next_confirmation_checkpoint();
    }

    if (get_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING &&
        delay_delay_ticket_state_ >= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
      switch_state_to(ctx, delay_delay_ticket_state_);
      make_db_new_dirty(ctx);
    }
    return;
  }

  // 未检查的订单通常不会很多，一般1-2个，所以直接枚举查找即可
  time_t next_timepoint = (*unchecked_confirmation_.begin()).second->next_checkpoint().seconds();
  for (auto& confirmation : unchecked_confirmation_) {
    if (confirmation.second->next_checkpoint().seconds() < next_timepoint) {
      next_timepoint = confirmation.second->next_checkpoint().seconds();
    }
  }

  if (next_timepoint <= 0) {
    next_timepoint = 1;
  }

  meta_.mutable_next_confirmation_checkpoint()->set_seconds(next_timepoint);
}

void order_ticket::process_confirmation_checking(rpc::context& ctx) {
  if (!is_writeable()) {
    return;
  }

  if (unchecked_confirmation_.empty()) {
    return;
  }

  time_t now = ctx.logical_now();

  // Copy checking confirmation, the element in unchecked_confirmation_ may be destroyed when iterating.
  std::unordered_map<int64_t, atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_confirmation>>
      unchecked_confirmation;
  unchecked_confirmation.reserve(unchecked_confirmation_.size());
  bool need_async_invoke = false;
  for (auto& confirmation : unchecked_confirmation_) {
    if (now >= confirmation.second->next_checkpoint().seconds()) {
      need_async_invoke = true;
      unchecked_confirmation[confirmation.first] = confirmation.second;
    }
  }

  if (!need_async_invoke) {
    return;
  }

  const auto& server_cfg = tradesvr_order_get_service_cfg();
  int64_t retry_interval_base =
      server_cfg.order_ticket_confirmation_retry_interval_base().seconds();
  int64_t retry_interval_random = server_cfg.order_ticket_confirmation_retry_interval_random()
                                      .seconds();
  if (retry_interval_base <= 0) {
    retry_interval_base = 5;
  }

  auto self = shared_from_this();

  for (auto& confirmation : unchecked_confirmation) {
    if (now < confirmation.second->next_checkpoint().seconds()) {
      continue;
    }
    int64_t retry_interval = retry_interval_base;
    retry_interval += retry_interval_random > 0
                          ? atfw::util::random_engine::fast_random_between<int64_t>(0, retry_interval_random + 1)
                          : 0;
    confirmation.second->mutable_next_checkpoint()->set_seconds(now + retry_interval);

    atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_confirmation> confirmation_ptr = confirmation.second;
    auto invoke_result = rpc::async_invoke(ctx, "order_ticket.process_confirmation_checking",
                                           [self, confirmation_ptr](rpc::context& child_ctx) -> rpc::result_code_type {
                                             rpc::result_code_type::value_type ret = RPC_AWAIT_CODE_RESULT(
                                                 self->check_confirmation(child_ctx, confirmation_ptr));
                                             RPC_RETURN_CODE(ret);
                                           });
    if (invoke_result.is_error()) {
      FCTXLOGERROR(ctx, "{} start process checking of confirmation {}, res: {}({})", *this,
                   confirmation_ptr->confirmation_key(), *invoke_result.get_error(),
                   protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));
    }
  }
}

void order_ticket::make_unchecked_confirmation(rpc::context& ctx,
                                               const atfw::trade::trade_order_confirmation& confirmation,
                                               int32_t fix_sales_item_count) {
  if (confirmation.confirmation_key() <= 0) {
    FCTXLOGERROR(ctx, "{} try to make invalid confirmation {}", *this, confirmation.DebugString());
    return;
  }

  atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_confirmation>& confirmation_ptr =
      unchecked_confirmation_[confirmation.confirmation_key()];
  if (!confirmation_ptr) {
    confirmation_ptr = atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_order_confirmation>();
  }
  if (!confirmation_ptr) {
    unchecked_confirmation_.erase(confirmation.confirmation_key());
    FCTXLOGERROR(ctx, "{} try to malloc confirmation failed {}", *this, confirmation.DebugString());
    return;
  }
  protobuf_copy_message(*confirmation_ptr, confirmation);
  confirmation_ptr->mutable_sales_item_data()->mutable_basic()->set_count(fix_sales_item_count);

  time_t now = ctx.logical_now();
  if (!meta_.has_next_confirmation_checkpoint() || meta_.next_confirmation_checkpoint().seconds() > now) {
    meta_.mutable_next_confirmation_checkpoint()->set_seconds(now);
  }

  FCTXLOGDEBUG(ctx, "{} make unchecked confirmation {}", *this, confirmation.confirmation_key());

  make_db_new_dirty(ctx);
}

rpc::result_code_type order_ticket::check_confirmation_for_auction(
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_confirmation>& confirmation_ptr,
    make_confirmation_options& options) {
  if (!confirmation_ptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  // 忽略系统订单
  if (publisher_.zone_id() == 0 && publisher_.user_id() == 0) {
    RPC_RETURN_CODE(0);
  }

  // ACE检查
  int32_t ace_ignore_percent = logic_config::me()->get_logic().trade().ace().auction_judge_deal_check_ignore_percent();
  // TODO (kermitliu): 可能接入七彩石？两个取大的值
  if (ace_ignore_percent >= 100) {
    FCTXLOGDEBUG(ctx, "{} ignore check confirmation {}, because auction_judge_deal_check_ignore_percent={}", *this,
                 confirmation_ptr->confirmation_key(), ace_ignore_percent);
    RPC_RETURN_CODE(0);
  }

  if (ace_ignore_percent > 0) {
    // 忽略比例
    int32_t random_factor = atfw::util::random_engine::fast_random_between<int32_t>(0, 100);
    if (random_factor < ace_ignore_percent) {
      FCTXLOGDEBUG(ctx, "{} ignore check confirmation {}, because auction_judge_deal_check_ignore_percent={}/{}", *this,
                   confirmation_ptr->confirmation_key(), ace_ignore_percent, random_factor);
      RPC_RETURN_CODE(0);
    }
  }

  // 未配置则忽略
  if (!logic_config::me()->get_logic().ace().enable_http() || logic_config::me()->get_logic().ace().game_id() <= 0 ||
      logic_config::me()->get_logic().ace().base_url().empty()) {
    FCTXLOGDEBUG(ctx, "{} ignore check confirmation {}, because ACE configure not set", *this,
                 confirmation_ptr->confirmation_key());
    RPC_RETURN_CODE(0);
  }

  // TODO(any): 接入安全组件，订单成交

  if (ret == PROJECT_NAMESPACE_ID::err::EN_ACE_SERVICE_NOT_CONFIGURE ||
      ret == PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM) {
    FCTXLOGWARNING(ctx, "{} check confirmation {} failed but ignored, result: {}({})", *this,
                   confirmation_ptr->confirmation_key(), ret, protobuf_mini_dumper_get_error_msg(ret));
    RPC_RETURN_CODE(0);
  }

  if (ret < 0) {
    FCTXLOGERROR(ctx, "{} check confirmation {} failed, result: {}({})", *this, confirmation_ptr->confirmation_key(),
                 ret, protobuf_mini_dumper_get_error_msg(ret));
    RPC_RETURN_CODE(0);
  }

  if (rsp_body->err_code() != 0 || !rsp_body->err_msg().empty()) {
    FCTXLOGINFO(ctx, "{} check confirmation {} with error, code: {}, message: {}", *this,
                confirmation_ptr->confirmation_key(), rsp_body->err_code(), rsp_body->err_msg());
  }

  if (rsp_body->data().sus_type() != 0) {
    FCTXLOGDEBUG(ctx, "{} check confirmation {} with error, code: {}, message: {}", *this,
                 confirmation_ptr->confirmation_key(), rsp_body->err_code(), rsp_body->err_msg());
    if (rsp_body->data().sus_type() == PROJECT_NAMESPACE_ID::ace::EN_ACE_AUCTION_JUDGE_DCS_TRANSFER_MONEY) {
      confirmation_ptr->set_confirmation_type(atfw::trade::EN_TRADE_CONFIRMATION_TYPE_ACE_CLONE);
      options.final_state = atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION_ERROR;
    }
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type order_ticket::check_confirmation(
    rpc::context& ctx,
    atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_confirmation> unchecked_confirmation_ptr) {
  if (!unchecked_confirmation_ptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }
  FCTXLOGDEBUG(ctx, "{} check confirmation {}", *this, unchecked_confirmation_ptr->confirmation_key());

  make_confirmation_options options;
  options.final_state = atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION;

  // 实际执行检查，错误次数过多则视为放过
  int32_t max_check_times = logic_config::me()->get_logic().trade().order_ticket_confirmation_max_check_times();
  if (max_check_times <= 0) {
    max_check_times = 3;
  }
  if (unchecked_confirmation_ptr->checking_times() < max_check_times) {
    if (is_auction_order()) {
      rpc::result_code_type::value_type res =
          RPC_AWAIT_CODE_RESULT(check_confirmation_for_auction(ctx, unchecked_confirmation_ptr, options));
      if (res < 0) {
        RPC_RETURN_CODE(res);
      }
    }

    unchecked_confirmation_ptr->set_checking_times(unchecked_confirmation_ptr->checking_times() + 1);
  }

  int32_t prealloc_uuid = 0;
  bool reset_confirmation_key = false;
  auto commodity_row = ::excel::get_ExcelTradeCommodity_by_id_market_id(meta_.trade_product_key().trade_product_id(),
                                                                        meta_.trade_product_key().trade_market_id());

  // 如果对方是系统挂单，我们总是需要重置UUID
  if (is_sales_order()) {
    if (unchecked_confirmation_ptr->purchase_item_data().basic().guid() != 0 &&
        ((commodity_row && PROJECT_NAMESPACE_ID::trade::will_product_confirmation_reset_guid(*commodity_row)) ||
         (unchecked_confirmation_ptr->purchase_server_profile().user_key().zone_id() == 0 &&
          unchecked_confirmation_ptr->purchase_server_profile().user_key().user_id() == 0))) {
      prealloc_uuid = unchecked_confirmation_ptr->purchase_item_data().basic().count();
      if (prealloc_uuid <= 0) {
        prealloc_uuid = 1;
      }
      reset_confirmation_key = prealloc_uuid > 1;
    }
  } else if (is_purchase_order()) {
    if (unchecked_confirmation_ptr->sales_item_data().basic().guid() != 0 &&
        ((commodity_row && PROJECT_NAMESPACE_ID::trade::will_product_confirmation_reset_guid(*commodity_row)) ||
         (unchecked_confirmation_ptr->sales_server_profile().user_key().zone_id() == 0 &&
          unchecked_confirmation_ptr->sales_server_profile().user_key().user_id() == 0))) {
      prealloc_uuid = unchecked_confirmation_ptr->sales_item_data().basic().count();
      if (prealloc_uuid <= 0) {
        prealloc_uuid = 1;
      }
      reset_confirmation_key = prealloc_uuid > 1;
    }
  } else if (is_auction_order()) {
    // 买方是系统无需重置，因为直接丢弃了，不需要存储
    if (unchecked_confirmation_ptr->sales_item_data().basic().guid() != 0 &&
        ((commodity_row && PROJECT_NAMESPACE_ID::trade::will_product_confirmation_reset_guid(*commodity_row)) ||
         (unchecked_confirmation_ptr->sales_server_profile().user_key().zone_id() == 0 &&
          unchecked_confirmation_ptr->sales_server_profile().user_key().user_id() == 0))) {
      prealloc_uuid = unchecked_confirmation_ptr->sales_item_data().basic().count();
      if (prealloc_uuid <= 0) {
        prealloc_uuid = 1;
      }
      reset_confirmation_key = prealloc_uuid > 1;
    }
  }

  if (0 == prealloc_uuid &&
      unchecked_confirmation_ptr->confirmation_type() == atfw::trade::EN_TRADE_CONFIRMATION_TYPE_ACE_CLONE) {
    if (is_purchase_order() && unchecked_confirmation_ptr->sales_item_data().basic().guid() != 0) {
      prealloc_uuid = 1;
    } else if (is_auction_order() && unchecked_confirmation_ptr->sales_item_data().basic().guid() != 0) {
      prealloc_uuid = 1;
    }

    options.final_state = atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION_ERROR;
  }

  if (prealloc_uuid > 0) {
    options.reset_item_uuid.reserve(static_cast<size_t>(prealloc_uuid));
    for (int32_t i = 0; i < prealloc_uuid; ++i) {
      make_confirmation_reset_guid_option reset_option;
      int32_t ret = RPC_AWAIT_CODE_RESULT(item_algorithm::generate_item_guid_only(ctx, reset_option.item_guid));
      if (ret != 0) {
        RPC_RETURN_CODE(ret);
      }

      if (reset_confirmation_key) {
        // 第一个订单不用重置key
        if (i > 0) {
          ret = RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::alloc_ticket_id(ctx, reset_option.confirmation_key));
          if (ret != 0) {
            FWLOGWARNING("rpc::trade_common_api::alloc_ticket_id fail");
            RPC_RETURN_CODE(ret);
          }
        } else {
          reset_option.confirmation_key = 0;
        }

        reset_option.item_count = 1;
      } else {
        reset_option.item_count = 0;
        reset_option.confirmation_key = 0;
      }

      options.reset_item_uuid.push_back(reset_option);
    }
  }

  // 移入已检查列表，生成WAL
  do {
    auto iter = unchecked_confirmation_.find(unchecked_confirmation_ptr->confirmation_key());
    if (iter == unchecked_confirmation_.end()) {
      break;
    }

    if (is_sales_order()) {
      make_confirmation_checked_for_sales(ctx, *unchecked_confirmation_ptr, options);
    } else if (is_purchase_order()) {
      make_confirmation_checked_for_purchase(ctx, *unchecked_confirmation_ptr, options);
    } else if (is_auction_order()) {
      make_confirmation_checked_for_auction(ctx, *unchecked_confirmation_ptr, options);
    }

    unchecked_confirmation_.erase(iter);
  } while (false);

  if (unchecked_confirmation_.empty() && get_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING) {
    close_trading(ctx, options.final_state, true);
  }

  RPC_RETURN_CODE(0);
}

namespace {
static void fill_confirmation_virtual_fields(atfw::trade::DTradeConfirmation& confirmation,
                                             int64_t origin_trace_confirmation_key, size_t slice_size,
                                             bool first_slice) {
  if (slice_size <= 1) {
    confirmation.set_virtual_total_price(confirmation.total_price());
    confirmation.set_virtual_final_price(confirmation.final_price());
    confirmation.set_virtual_unit_price(confirmation.unit_price());
    confirmation.set_virtual_trade_count(confirmation.trade_count());
  } else {
    int64_t slice_total_price = confirmation.total_price() / static_cast<int64_t>(slice_size);
    int64_t slice_final_price = confirmation.final_price() / static_cast<int64_t>(slice_size);
    int32_t slice_trade_count = confirmation.trade_count() / static_cast<int32_t>(slice_size);
    if (first_slice) {
      confirmation.set_virtual_total_price(confirmation.total_price() -
                                           slice_total_price * (static_cast<int64_t>(slice_size) - 1));
      confirmation.set_virtual_final_price(confirmation.final_price() -
                                           slice_final_price * (static_cast<int64_t>(slice_size) - 1));
      confirmation.set_virtual_trade_count(confirmation.trade_count() -
                                           slice_trade_count * (static_cast<int32_t>(slice_size) - 1));
    } else {
      confirmation.set_virtual_total_price(slice_total_price);
      confirmation.set_virtual_final_price(slice_final_price);
      confirmation.set_virtual_trade_count(slice_trade_count);
    }
    if (confirmation.virtual_trade_count() <= 0) {
      confirmation.set_virtual_unit_price(0);
    } else {
      confirmation.set_virtual_unit_price(confirmation.virtual_total_price() / confirmation.virtual_trade_count());
    }
  }
  confirmation.set_virtual_refer_confirmation_key(origin_trace_confirmation_key);
}
}  // namespace

void order_ticket::make_confirmation_checked_for_sales(rpc::context& ctx,
                                                       const atfw::trade::trade_order_confirmation& confirmation,
                                                       const make_confirmation_options& options) {
  int32_t result_code = 0;
  order_ticket_wal_publisher_context wal_ctx{ctx, result_code, logic_config::me()->get_local_server_id(), nullptr};

  order_ticket_wal_publisher_type::log_pointer wal_log = get_wal_publisher().allocate_log(
      ctx.logical_now(), atfw::trade::DTradeOrderTicketEventLog::kConfirmation, wal_ctx);
  if (!wal_log) {
    FCTXLOGWARNING(ctx, "{} malloc checked confirmation failed", *this);
    return;
  }

  make_confirmation_reset_guid_option reset_item_uuids_life_time[1];
  reset_item_uuids_life_time[0].item_guid = 0;
  reset_item_uuids_life_time[0].item_count = 0;
  reset_item_uuids_life_time[0].confirmation_key = 0;

  gsl::span<const make_confirmation_reset_guid_option> reset_item_uuids = reset_item_uuids_life_time;
  if (!options.reset_item_uuid.empty()) {
    reset_item_uuids = options.reset_item_uuid;
  }

  int64_t origin_unit_price;
  if (confirmation.sales_item_data().basic().count() > 0) {
    origin_unit_price =
        confirmation.purchase_item_data().basic().count() / confirmation.sales_item_data().basic().count();
  } else {
    origin_unit_price = confirmation.purchase_item_data().basic().count();
  }
  int64_t origin_total_price = confirmation.purchase_item_data().basic().count();
  int64_t origin_final_price = confirmation.purchase_item_data().basic().count();
  auto commodity_row = excel::get_ExcelTradeCommodity_by_id_market_id(meta_.trade_product_key().trade_product_id(),
                                                                      meta_.trade_product_key().trade_market_id());
  if (commodity_row) {
    int32_t tax = commodity_row->tax_percentage();
    int32_t left_price_percentage = 100 - tax;
    origin_final_price = origin_final_price * left_price_percentage / 10;
    int64_t point_price = origin_final_price % 10;
    if (point_price < 5) {
      // 四舍
      origin_final_price = (origin_final_price - point_price) / 10;
    } else {
      // 五入
      origin_final_price = (origin_final_price - point_price) / 10 + 1;
    }
  }
  int32_t origin_trade_count = confirmation.sales_item_data().basic().count();

  bool has_changed = false;
  bool first_slice = true;
  for (const make_confirmation_reset_guid_option& reset_item_option : reset_item_uuids) {
    auto confirmation_wal = wal_log->mutable_confirmation()->mutable_confirmation();
    if (nullptr != confirmation_wal) {
      confirmation_wal->set_confirmation_key(confirmation.confirmation_key());
      confirmation_wal->set_confirmation_type(confirmation.confirmation_type());
      confirmation_wal->mutable_confirm_timepoint()->set_seconds(atfw::util::time::time_utility::get_now());

      confirmation_wal->set_unit_price(origin_unit_price);
      confirmation_wal->set_total_price(origin_total_price);
      confirmation_wal->set_final_price(origin_final_price);
      confirmation_wal->set_trade_count(origin_trade_count);
      confirmation_wal->set_sale_type(confirmation.sale_type());

      // 卖单copy买单数据
      protobuf_copy_message(*confirmation_wal->mutable_item_data(), confirmation.purchase_item_data());
      confirmation_wal->mutable_item_data()->mutable_basic()->set_count(static_cast<int32_t>(origin_final_price));

      // 重置UUID，数量，订单ID
      if (reset_item_option.item_guid != 0 && confirmation_wal->has_item_data() &&
          confirmation_wal->item_data().basic().guid() != 0) {
        telemetry_oss_player_information player_info;
        char openid_str[64] = {0};

        atfw::util::string::int2str(openid_str, sizeof(openid_str) - 1, publisher_.user_id());
        player_info.openid = openid_str;
        player_info.zone_id = publisher_.zone_id();

        item_algorithm::generate_item_guid(
            ctx, *confirmation_wal->mutable_item_data(), reset_item_option.item_guid,
            item_algorithm::generate_guid_sender{player_info},
            item_algorithm::generate_guid_reason{PROJECT_NAMESPACE_ID::EN_ICMT_TRADE,
                                                 PROJECT_NAMESPACE_ID::EN_ICST_TRADE_SALES_COST, 0},
            item_algorithm::generate_guid_peer_key{confirmation.purchase_server_profile().user_key().zone_id(),
                                                   confirmation.purchase_server_profile().user_key().user_id()});
      }
      if (reset_item_option.item_count != 0 && confirmation_wal->has_item_data()) {
        confirmation_wal->mutable_item_data()->mutable_basic()->set_count(reset_item_option.item_count);
      }
      if (reset_item_option.confirmation_key != 0) {
        confirmation_wal->set_confirmation_key(reset_item_option.confirmation_key);
      }
      fill_confirmation_virtual_fields(*confirmation_wal, confirmation.trace_confirmation_key(),
                                       reset_item_uuids.size(), first_slice);
      first_slice = false;

      checked_confirmation_[confirmation_wal->confirmation_key()] = *confirmation_wal;

      has_changed = true;

      // update deal info to local sale slot
      uint32_t unit_price = confirmation.sales_item_data().basic().count() > 0
                                ? static_cast<uint32_t>(confirmation.purchase_item_data().basic().count() /
                                                        confirmation.sales_item_data().basic().count())
                                : static_cast<uint32_t>(confirmation.purchase_item_data().basic().count());
      global_order_manager::me()->update_product_deal_info(ctx, get_area_code(), get_slot_id(), shared_from_this(),
                                                           confirmation.purchase_item_data().basic().count(),
                                                           confirmation.sales_item_data().basic().count(), unit_price);

      // OSS Log
      write_oss_new_confirmation(ctx, *confirmation_wal, confirmation.trace_confirmation_key(),
                                 confirmation.sales_client_profile().role_guid(),
                                 confirmation.purchase_server_profile().user_key().zone_id(),
                                 confirmation.purchase_server_profile().user_key().user_id(),
                                 confirmation.purchase_client_profile().role_guid());
    }

    // 系统订单不需要产生log，否则数量比较大可能超过存储上限
    if (publisher_.zone_id() > 0 && publisher_.user_id() > 0) {
      get_wal_publisher().emplace_back_log(std::move(wal_log), wal_ctx);
    }
  }

  if (has_changed) {
    make_db_new_dirty(ctx);
    global_order_manager::me()->update_product_onsale_info(ctx, shared_from_this(), EnProductOnSaleUpdateType::kUpdate);
  }
}

void order_ticket::make_confirmation_checked_for_purchase(rpc::context& ctx,
                                                          const atfw::trade::trade_order_confirmation& confirmation,
                                                          const make_confirmation_options& options) {
  int32_t result_code = 0;
  order_ticket_wal_publisher_context wal_ctx{ctx, result_code, logic_config::me()->get_local_server_id(), nullptr};

  make_confirmation_reset_guid_option reset_item_uuids_life_time[1];
  reset_item_uuids_life_time[0].item_guid = 0;
  reset_item_uuids_life_time[0].item_count = 0;
  reset_item_uuids_life_time[0].confirmation_key = 0;

  gsl::span<const make_confirmation_reset_guid_option> reset_item_uuids = reset_item_uuids_life_time;
  if (!options.reset_item_uuid.empty()) {
    reset_item_uuids = options.reset_item_uuid;
  }

  bool has_changed = false;
  int64_t origin_unit_price;
  if (confirmation.sales_item_data().basic().count() > 0) {
    origin_unit_price =
        confirmation.purchase_item_data().basic().count() / confirmation.sales_item_data().basic().count();
  } else {
    origin_unit_price = confirmation.purchase_item_data().basic().count();
  }
  int64_t origin_total_price = confirmation.purchase_item_data().basic().count();
  int64_t origin_final_price = confirmation.purchase_item_data().basic().count();
  auto commodity_row = excel::get_ExcelTradeCommodity_by_id_market_id(meta_.trade_product_key().trade_product_id(),
                                                                      meta_.trade_product_key().trade_market_id());
  if (commodity_row) {
    int32_t tax = commodity_row->tax_percentage();
    int32_t left_price_percentage = 100 - tax;
    origin_final_price = origin_final_price * left_price_percentage / 10;
    int64_t point_price = origin_final_price % 10;
    if (point_price < 5) {
      // 四舍
      origin_final_price = (origin_final_price - point_price) / 10;
    } else {
      // 五入
      origin_final_price = (origin_final_price - point_price) / 10 + 1;
    }
  }
  int32_t origin_trade_count = confirmation.sales_item_data().basic().count();

  bool first_slice = true;
  for (const make_confirmation_reset_guid_option& reset_item_option : reset_item_uuids) {
    order_ticket_wal_publisher_type::log_pointer wal_log = get_wal_publisher().allocate_log(
        ctx.logical_now(), atfw::trade::DTradeOrderTicketEventLog::kConfirmation, wal_ctx);
    if (!wal_log) {
      FCTXLOGWARNING(ctx, "{} malloc checked confirmation failed", *this);
      return;
    }

    auto confirmation_wal = wal_log->mutable_confirmation()->mutable_confirmation();
    if (nullptr != confirmation_wal) {
      confirmation_wal->set_confirmation_key(confirmation.confirmation_key());
      confirmation_wal->set_confirmation_type(confirmation.confirmation_type());
      confirmation_wal->mutable_confirm_timepoint()->set_seconds(atfw::util::time::time_utility::get_now());

      confirmation_wal->set_unit_price(origin_unit_price);
      confirmation_wal->set_total_price(origin_total_price);
      confirmation_wal->set_final_price(origin_final_price);
      confirmation_wal->set_trade_count(origin_trade_count);
      confirmation_wal->set_sale_type(confirmation.sale_type());

      // 买单copy卖单数据
      protobuf_copy_message(*confirmation_wal->mutable_item_data(), confirmation.sales_item_data());

      // 重置UUID，数量，订单ID
      if (reset_item_option.item_guid != 0 && confirmation_wal->has_item_data() &&
          confirmation_wal->item_data().basic().guid() != 0) {
        telemetry_oss_player_information player_info;
        char openid_str[64] = {0};

        atfw::util::string::int2str(openid_str, sizeof(openid_str) - 1, publisher_.user_id());
        player_info.openid = openid_str;
        player_info.zone_id = publisher_.zone_id();

        item_algorithm::generate_item_guid(
            ctx, *confirmation_wal->mutable_item_data(), reset_item_option.item_guid,
            item_algorithm::generate_guid_sender{player_info},
            item_algorithm::generate_guid_reason{PROJECT_NAMESPACE_ID::EN_ICMT_TRADE,
                                                 PROJECT_NAMESPACE_ID::EN_ICST_TRADE_PURCHASE_COST, 0},
            item_algorithm::generate_guid_peer_key{confirmation.sales_server_profile().user_key().zone_id(),
                                                   confirmation.sales_server_profile().user_key().user_id()});
      }
      if (reset_item_option.item_count != 0 && confirmation_wal->has_item_data()) {
        confirmation_wal->mutable_item_data()->mutable_basic()->set_count(reset_item_option.item_count);
      }
      if (reset_item_option.confirmation_key != 0) {
        confirmation_wal->set_confirmation_key(reset_item_option.confirmation_key);
      }
      fill_confirmation_virtual_fields(*confirmation_wal, confirmation.trace_confirmation_key(),
                                       reset_item_uuids.size(), first_slice);
      first_slice = false;

      checked_confirmation_[confirmation_wal->confirmation_key()] = *confirmation_wal;
      has_changed = true;

      // OSS Log
      write_oss_new_confirmation(
          ctx, *confirmation_wal, confirmation.trace_confirmation_key(),
          confirmation.purchase_client_profile().role_guid(), confirmation.sales_server_profile().user_key().zone_id(),
          confirmation.sales_server_profile().user_key().user_id(), confirmation.sales_client_profile().role_guid());
    }

    // 系统订单不需要产生log，否则数量比较大可能超过存储上限
    if (publisher_.zone_id() > 0 && publisher_.user_id() > 0) {
      get_wal_publisher().emplace_back_log(std::move(wal_log), wal_ctx);
    }
  }

  if (has_changed) {
    make_db_new_dirty(ctx);
    global_order_manager::me()->update_product_onsale_info(ctx, shared_from_this(), EnProductOnSaleUpdateType::kUpdate);
  }
}

void order_ticket::make_confirmation_checked_for_auction(rpc::context& ctx,
                                                         const atfw::trade::trade_order_confirmation& confirmation,
                                                         const make_confirmation_options& options) {
  int32_t result_code = 0;
  order_ticket_wal_publisher_context wal_ctx{ctx, result_code, logic_config::me()->get_local_server_id(), nullptr};

  make_confirmation_reset_guid_option reset_item_uuids_life_time[1];
  reset_item_uuids_life_time[0].item_guid = 0;
  reset_item_uuids_life_time[0].item_count = 0;
  reset_item_uuids_life_time[0].confirmation_key = 0;

  gsl::span<const make_confirmation_reset_guid_option> reset_item_uuids = reset_item_uuids_life_time;
  if (!options.reset_item_uuid.empty()) {
    reset_item_uuids = options.reset_item_uuid;
  }

  int64_t origin_unit_price = confirmation.purchase_item_data().basic().count();
  int64_t origin_total_price = confirmation.purchase_item_data().basic().count();
  int64_t origin_final_price = origin_total_price;
  auto commodity_row = excel::get_ExcelTradeCommodity_by_id_market_id(meta_.trade_product_key().trade_product_id(),
                                                                      meta_.trade_product_key().trade_market_id());
  if (commodity_row) {
    int32_t tax = commodity_row->tax_percentage();
    int32_t left_price_percentage = 100 - tax;
    origin_final_price = origin_final_price * left_price_percentage / 10;
    int64_t point_price = origin_final_price % 10;
    if (point_price < 5) {
      // 四舍
      origin_final_price = (origin_final_price - point_price) / 10;
    } else {
      // 五入
      origin_final_price = (origin_final_price - point_price) / 10 + 1;
    }
  }
  int32_t origin_trade_count = confirmation.sales_item_data().basic().count();

  bool has_changed = false;
  bool first_slice = true;
  for (const make_confirmation_reset_guid_option& reset_item_option : reset_item_uuids) {
    order_ticket_wal_publisher_type::log_pointer wal_log = get_wal_publisher().allocate_log(
        ctx.logical_now(), atfw::trade::DTradeOrderTicketEventLog::kConfirmation, wal_ctx);
    if (!wal_log) {
      FCTXLOGWARNING(ctx, "{} malloc checked confirmation failed", *this);
      return;
    }

    wal_log->mutable_confirmation()->set_bid_order_ticket_id(
        meta_.auction_order().bid_order_meta().bid_trade_order_ticket_id());
    auto confirmation_wal = wal_log->mutable_confirmation()->mutable_confirmation();
    if (nullptr != confirmation_wal) {
      confirmation_wal->set_confirmation_key(confirmation.confirmation_key());
      confirmation_wal->set_confirmation_type(confirmation.confirmation_type());
      confirmation_wal->mutable_confirm_timepoint()->set_seconds(atfw::util::time::time_utility::get_now());

      protobuf_copy_message(*confirmation_wal->mutable_item_data(), confirmation.sales_item_data());

      confirmation_wal->set_unit_price(origin_unit_price);
      confirmation_wal->set_total_price(origin_total_price);
      confirmation_wal->set_final_price(origin_final_price);
      confirmation_wal->set_trade_count(origin_trade_count);
      confirmation_wal->set_sale_type(confirmation.sale_type());

      // 重置UUID，数量，订单ID
      if (reset_item_option.item_guid != 0 && confirmation_wal->has_item_data() &&
          confirmation_wal->item_data().basic().guid() != 0) {
        telemetry_oss_player_information player_info;
        char openid_str[64] = {0};

        atfw::util::string::int2str(openid_str, sizeof(openid_str) - 1, publisher_.user_id());
        player_info.openid = openid_str;
        player_info.zone_id = publisher_.zone_id();

        item_algorithm::generate_item_guid(
            ctx, *confirmation_wal->mutable_item_data(), reset_item_option.item_guid,
            item_algorithm::generate_guid_sender{player_info},
            item_algorithm::generate_guid_reason{PROJECT_NAMESPACE_ID::EN_ICMT_TRADE,
                                                 PROJECT_NAMESPACE_ID::EN_ICST_TRADE_AUCTION_COST, 0},
            item_algorithm::generate_guid_peer_key{confirmation.purchase_server_profile().user_key().zone_id(),
                                                   confirmation.purchase_server_profile().user_key().user_id()});
      }
      if (reset_item_option.item_count != 0 && confirmation_wal->has_item_data()) {
        confirmation_wal->mutable_item_data()->mutable_basic()->set_count(reset_item_option.item_count);
      }
      if (reset_item_option.confirmation_key != 0) {
        confirmation_wal->set_confirmation_key(reset_item_option.confirmation_key);
      }
      fill_confirmation_virtual_fields(*confirmation_wal, confirmation.trace_confirmation_key(),
                                       reset_item_uuids.size(), first_slice);
      first_slice = false;

      checked_confirmation_[confirmation_wal->confirmation_key()] = *confirmation_wal;
      has_changed = true;

      uint32_t unit_price = confirmation.sales_item_data().basic().count() > 0
                                ? static_cast<uint32_t>(confirmation.purchase_item_data().basic().count() /
                                                        confirmation.sales_item_data().basic().count())
                                : static_cast<uint32_t>(confirmation.purchase_item_data().basic().count());
      global_order_manager::me()->on_stat_product_auction_order_deal(
          ctx, get_area_code(), get_slot_id(), shared_from_this(), get_auction_meta(),
          confirmation.purchase_item_data().basic().count(), confirmation.sales_item_data().basic().count(),
          unit_price);

      // OSS Log
      write_oss_new_confirmation(ctx, *confirmation_wal, confirmation.trace_confirmation_key(),
                                 confirmation.sales_client_profile().role_guid(),
                                 confirmation.purchase_server_profile().user_key().zone_id(),
                                 confirmation.purchase_server_profile().user_key().user_id(),
                                 confirmation.purchase_client_profile().role_guid());
    }

    // 通知买家snapshot，卖家有event log通知
    if (meta_.auction_order().bid_order_meta().user_key().zone_id() != 0 &&
        meta_.auction_order().bid_order_meta().user_key().user_id() != 0) {
      mark_snapshot_sync(meta_.auction_order().bid_order_meta().user_key());
    }

    get_wal_publisher().emplace_back_log(std::move(wal_log), wal_ctx);
  }

  if (has_changed) {
    make_db_new_dirty(ctx);
    global_order_manager::me()->update_product_onsale_info(ctx, shared_from_this(), EnProductOnSaleUpdateType::kUpdate);
  }
}

int32_t order_ticket::close_trading(rpc::context& ctx, atfw::trade::EnTradeOrderTicketState to_state, bool force) {
  if (meta_.ticket_state() >= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED;
  }

  if (to_state < atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    FCTXLOGERROR(ctx, "this function is called with invalid state {}", static_cast<int32_t>(to_state));
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  if (!force && !is_writeable()) {
    FCTXLOGERROR(ctx, "{} should not call this function without check writable", *this);
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE;
  }

  if (!force && !lockable(ctx)) {
    if (global_order_manager::me()->is_open_pressure_test()) {
      FWLOGWARNING("order {} is_purchase {} locked by {} {}", meta_.trade_order_ticket_id(), meta_.has_purchase_order(),
                   lock_.lock_by_server_id(), lock_.lock_by_server_name());
    }
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED;
  }

  // 如果有未完成检查的成交单，要先进入 CONFIRMING 状态
  if (!unchecked_confirmation_.empty()) {
    if (delay_delay_ticket_state_ >= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
      return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED;
    }
    delay_delay_ticket_state_ = to_state;
    to_state = atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING;
  } else {
    delay_delay_ticket_state_ = to_state;
  }

  switch_state_to(ctx, to_state);

  if (is_final_finished()) {
    if (!make_db_new_dirty(ctx)) {
      global_order_manager::me()->force_trigger_order_ticket_timer(ctx, shared_from_this());
    }
  } else {
    global_order_manager::me()->force_trigger_order_ticket_timer(ctx, shared_from_this());
  }
  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

void order_ticket::switch_state_to(rpc::context& ctx, atfw::trade::EnTradeOrderTicketState to_state) {
  if (meta_.ticket_state() == to_state) {
    return;
  }

  do {
    if (!wal_publisher_) {
      break;
    }

    int32_t result_code = 0;
    order_ticket_wal_publisher_context wal_ctx{ctx, result_code, logic_config::me()->get_local_server_id(), nullptr};
    auto log = wal_publisher_->allocate_log(ctx.logical_now(), atfw::trade::DTradeOrderTicketEventLog::kState, wal_ctx);
    if (!log) {
      FCTXLOGERROR(ctx, "{} allocate log to change state to {} failed", *this, static_cast<int32_t>(to_state));
      break;
    }

    if (is_auction_order()) {
      log->mutable_state()->set_bid_order_ticket_id(meta_.auction_order().bid_order_meta().bid_trade_order_ticket_id());
      // if (to_state == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
      //   global_order_manager::me()->on_stat_product_auction_order_deal(ctx, get_area_code(), get_slot_id(),
      //                                                                  meta_.trade_product_key(),
      //                                                                  get_auction_meta());
      // }
    }
    log->mutable_state()->set_state(to_state);
    wal_publisher_->emplace_back_log(std::move(log), wal_ctx);
  } while (false);

  FCTXLOGDEBUG(ctx, "{} switch state from {} to {}", *this, static_cast<int32_t>(meta_.ticket_state()),
               static_cast<int32_t>(to_state));
  meta_.set_ticket_state(to_state);
  make_db_new_dirty(ctx);

  FCTXLOGDEBUG(ctx, "{} switch_state_to {} mark_order_ticket_slot_order_type_dirty", *this,
               static_cast<int32_t>(to_state));

  if (to_state >= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    final_finish_timepoint_ = ctx.logical_now();
    write_oss_close_order(ctx);
  }

  global_order_manager::me()->mark_order_ticket_slot_order_type_dirty(ctx, get_area_code(), get_slot_id(),
                                                                      meta_.type_case());
  // 仅统计confirmation和expired
  if (get_state() == tgf::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION ||
      get_state() == tgf::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION) {
    global_order_manager::me()->update_metrics_product_time_histogram_data(shared_from_this());
  }
}

rpc::result_code_type order_ticket::make_readable(rpc::context& ctx) {
  if (data_state_ == object_state::kWritable || data_state_ == object_state::kReadable) {
    RPC_RETURN_CODE(0);
  }

  if (data_state_ == object_state::kNotFound) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND);
  }

  if (!wal_publisher_) {
    wal_publisher_ = create_order_ticket_publisher(*this);
  }

  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(make_writeable(ctx, true)));
}

rpc::result_code_type order_ticket::make_writeable(rpc::context& ctx, bool for_readable) {
  if (data_state_ == object_state::kWritable) {
    RPC_RETURN_CODE(0);
  }

  if (for_readable && data_state_ == object_state::kReadable) {
    RPC_RETURN_CODE(0);
  }

  rpc::result_code_type::value_type ret = RPC_AWAIT_CODE_RESULT(await_io_task_running(ctx));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  if (data_state_ == object_state::kNotFound) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND);
  }

  if (!wal_publisher_) {
    wal_publisher_ = create_order_ticket_publisher(*this);
  }

  if (!transaction_participator_handle_) {
    transaction_participator_handle_ = create_transaction_handle(*this);
  }

  if (!wal_publisher_) {
    FCTXLOGERROR(ctx, "{} allocate wal handle failed", *this);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM_BUSY);
  }
  // if (!transaction_participator_handle_) {
  //   FCTXLOGERROR(ctx, "{} allocate transaction participator failed", *this);
  //   RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM_BUSY);
  // }

  if (data_state_ == object_state::kWritable) {
    RPC_RETURN_CODE(0);
  }

  if (data_state_ == object_state::kNotFound) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND);
  }

  auto self = shared_from_this();
  auto invoke_result = rpc::async_invoke(
      ctx, "order_ticket.make_writeable", [self, for_readable](rpc::context& child_ctx) -> rpc::result_code_type {
        auto reset_task = gsl::finally([&]() {
          if (task_type_trait::get_task_id(self->io_task_) == child_ctx.get_task_context().task_id) {
            task_type_trait::reset_task(self->io_task_);
          }
        });

        if (self->db_read_previous_failed_) {
          global_order_manager::me()->global_metrics_increase_order_ticket_db_read_retry_counter();
        }

        FCTXLOGDEBUG(child_ctx, "{} start load from DB", *self);
        rpc::shared_message<tgf_trade_storage::order_detail> db_table{child_ctx};
        int32_t db_record_version = 0;
        rpc::result_code_type::value_type res = RPC_AWAIT_CODE_RESULT(tgf_trade_storage::get(
            child_ctx, {self->get_area_code(), self->get_order_ticket_id()}, db_table, &db_record_version));

        if (res < 0) {
          self->db_read_previous_failed_ = true;
          if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
            global_order_manager::me()->add_io_event_busy();
          }
          if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND ||
              res == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
            self->clear_data(object_state::kNotFound);

            // 重置定时器和价格索引
            global_order_manager::me()->force_trigger_order_ticket_timer(child_ctx, self);

            res = 0;
          }
          RPC_RETURN_CODE(res);
        }
        self->db_read_previous_failed_ = false;

        if (self->db_fix_mode_ == db_fix_mode::kOldVersion) {
          FCTXLOGERROR(child_ctx, "{} old version, real: {}", *self, db_record_version);
          self->db_fix_mode_ = db_fix_mode::kNone;
        }

        // 类型不匹配视为找不到
        if (!self->check_cache(db_table->order_detail_unstable_blob_data().order_ticket_data_mutable().meta())) {
          self->clear_data(object_state::kNotFound);

          // 重置定时器和价格索引
          global_order_manager::me()->force_trigger_order_ticket_timer(child_ctx, self);

          RPC_RETURN_CODE(0);
        }

        bool from_readable = self->is_readable();
        res = self->load(child_ctx, db_table->order_detail_stable_blob_data(),
                         db_table->order_detail_unstable_blob_data());
        if (res < 0) {
          RPC_RETURN_CODE(res);
        }

        if (self->is_auction_order() && self->auction_confirmation_key_ == 0) {
          int32_t alloc_res =
              RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::alloc_ticket_id(child_ctx, self->auction_confirmation_key_));
          if (alloc_res != 0) {
            FCTXLOGINFO(child_ctx, "{} alloc_ticket_id failed, result: {}({})", *self, db_record_version, alloc_res,
                        protobuf_mini_dumper_get_error_msg(alloc_res));
          }
        }

        if (for_readable) {
          FCTXLOGINFO(child_ctx, "{} load from DB for readable success, version={}", *self, db_record_version);
        } else {
          FCTXLOGINFO(child_ctx, "{} load from DB for writable success, version={}", *self, db_record_version);
        }
        self->db_record_version_ = db_record_version;

        if (for_readable) {
          if (self->data_state_ < object_state::kReadable) {
            self->data_state_ = object_state::kReadable;
          }
          self->db_dirty_sequence_saved_ = self->db_dirty_sequence_current_;
        } else {
          self->data_state_ = object_state::kWritable;
          ++self->db_dirty_sequence_current_;
          self->db_dirty_sequence_saved_ = self->db_dirty_sequence_current_;
        }
        self->db_save_interval_dirty_ = false;
        self->is_last_save_timeout_ = false;
        // 数据修复，自动成交
        if (!for_readable) {
          self->auto_confirm_trading(child_ctx);
        }
        if (from_readable && self->is_finished()) {
          // 重置定时器和价格索引
          global_order_manager::me()->force_trigger_order_ticket_timer(child_ctx, self);
        }

        RPC_RETURN_CODE(0);
      });

  if (invoke_result.is_error()) {
    FCTXLOGERROR(ctx, "{} start load from DB failed, res: {}({})", *this, *invoke_result.get_error(),
                 protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));
    RPC_RETURN_CODE(*invoke_result.get_error());
  }

  if (invoke_result.is_success() && !task_type_trait::is_exiting(*invoke_result.get_success())) {
    io_task_ = *invoke_result.get_success();
  }

  ret = RPC_AWAIT_CODE_RESULT(await_io_task_running(ctx));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  ret = task_type_trait::get_result(*invoke_result.get_success());
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  if (is_not_found()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND);
  }

  RPC_RETURN_CODE(ret);
}

void order_ticket::cleanup_event_logs() {
  // 暂无额外的清理数据
}

void order_ticket::clear_data(object_state target_state) {
  if (target_state != object_state::kKey && target_state != object_state::kNotFound) {
    return;
  }

  data_state_ = target_state;

  // 重置数据库脏标记
  db_save_interval_dirty_ = false;
  db_record_version_ = 0;
  db_dirty_sequence_saved_ = db_dirty_sequence_current_;
  db_save_next_inverval_time_ = atfw::util::time::time_utility::get_now();

  // 重置影响定时器和索引的数据
  meta_.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNKNOWN);
  delay_delay_ticket_state_ = atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNKNOWN;
}

void order_ticket::write_oss_label_tags(std::string* output) {
  if (nullptr == output) {
    return;
  }

  if (label_.tags_size() <= 0) {
    output->clear();
    return;
  }

  char* buffer_start = reinterpret_cast<char*>(tls_buffers_get_buffer(tls_buffers_type_t::EN_TBT_DEFAULT));
  size_t buffer_length = tls_buffers_get_length(tls_buffers_type_t::EN_TBT_DEFAULT);
  char* origin_start = buffer_start;
  if (nullptr == buffer_start || 0 == buffer_length) {
    output->clear();
    return;
  }
  bool is_first = true;

  // 先dump 传奇词条
  for (int i = 0; i < label_.tags_size(); ++i) {
    auto& tag_data = label_.tags(i);

    // Key
    {
      atfwatfw::util::string::format_to_n_result<char*> res;
      if (is_first) {
        res = atfw::util::log::format_to_n(buffer_start, buffer_length, "{}:", static_cast<int32_t>(tag_data.type()));
      } else {
        res = atfw::util::log::format_to_n(buffer_start, buffer_length, ";{}:", static_cast<int32_t>(tag_data.type()));
      }
      if (res.size <= 0 || res.size >= buffer_length) {
        break;
      }

      is_first = false;
      buffer_start += res.size;
      buffer_length -= res.size;
    }

    bool is_value_first = true;
    for (auto& tag_value : tag_data.values()) {
      atfwatfw::util::string::format_to_n_result<char*> res;
      if (is_value_first) {
        res = atfw::util::log::format_to_n(buffer_start, buffer_length, "{}", tag_value);
      } else {
        res = atfw::util::log::format_to_n(buffer_start, buffer_length, ",{}", tag_value);
      }

      if (res.size <= 0 || res.size >= buffer_length) {
        break;
      }

      is_value_first = false;
      buffer_start += res.size;
      buffer_length -= res.size;
    }
  }

  if (buffer_start > origin_start) {
    output->assign(origin_start, static_cast<size_t>(buffer_start - origin_start));
  } else {
    output->clear();
  }
}

void order_ticket::write_oss_label_attributes(std::string* output) {
  if (nullptr == output) {
    return;
  }

  if (label_.attributes_size() <= 0) {
    output->clear();
    return;
  }

  char* buffer_start = reinterpret_cast<char*>(tls_buffers_get_buffer(tls_buffers_type_t::EN_TBT_DEFAULT));
  size_t buffer_length = tls_buffers_get_length(tls_buffers_type_t::EN_TBT_DEFAULT);
  char* origin_start = buffer_start;
  if (nullptr == buffer_start || 0 == buffer_length) {
    output->clear();
    return;
  }
  bool is_first = true;

  // 先dump 传奇词条
  for (int i = 0; i < label_.attributes_size(); ++i) {
    auto& attribute_data = label_.attributes(i);

    // Key
    {
      atfwatfw::util::string::format_to_n_result<char*> res;
      if (is_first) {
        res = atfw::util::log::format_to_n(buffer_start, buffer_length, "{},{}",
                                           static_cast<int32_t>(attribute_data.type()), attribute_data.values());
      } else {
        res = atfw::util::log::format_to_n(buffer_start, buffer_length, ";{},{}",
                                           static_cast<int32_t>(attribute_data.type()), attribute_data.values());
      }
      if (res.size <= 0 || res.size >= buffer_length) {
        break;
      }

      is_first = false;
      buffer_start += res.size;
      buffer_length -= res.size;
    }
  }

  if (buffer_start > origin_start) {
    output->assign(origin_start, static_cast<size_t>(buffer_start - origin_start));
  } else {
    output->clear();
  }
}

void order_ticket::write_oss_publish_order(rpc::context& ctx) {
  rpc::context::message_holder<tdr2pb::oss::TradeOrderPublishOrder> osslog{ctx};
  telemetry_oss_player_information base_info;
  char openid_str[64] = {0};

  atfw::util::string::int2str(openid_str, sizeof(openid_str) - 1, publisher_.user_id());
  base_info.openid = openid_str;
  base_info.zone_id = publisher_.zone_id();

  auto market_cfg = excel::get_ExcelTradeMarket_by_id(meta_.trade_product_key().trade_market_id());
  if (market_cfg) {
    osslog->set_pricepoolid(market_cfg->calculate_pool_id());
  }

  osslog->set_areaid(get_area_code());
  osslog->set_marketid(get_trade_market_id());
  osslog->set_productid(get_product_key().trade_product_id());
  osslog->set_ordertype(get_order_type());
  osslog->set_tradeorderticketid(get_order_ticket_id());
  osslog->set_slotid(get_slot_id());
  osslog->set_itemtypeid(item_.basic().type_id());
  osslog->set_itemcount(item_.basic().count());
  osslog->set_itemguid(item_.basic().guid());
  osslog->set_itemoriginguid(item_.create_info().origin_guid());

  osslog->set_labelmajorindextype(static_cast<int32_t>(label_.major_index_type()));
  osslog->set_labelminorindextype(static_cast<int32_t>(label_.minor_index_type()));
  write_oss_label_tags(osslog->mutable_labeltagdata());
  write_oss_label_attributes(osslog->mutable_labelattributedata());
  PROJECT_NAMESPACE_ID::battle::affix::write_oss_affix(osslog->mutable_affixdata(), item_.data().affix_data());

  if (is_auction_order()) {
    auto& order_data = meta_.auction_order();

    osslog->set_totalprice(order_data.auction_order_meta().origin_price());
    if (item_.basic().count() > 0) {
      osslog->set_unitprice(osslog->totalprice() / item_.basic().count());
    } else {
      osslog->set_unitprice(osslog->totalprice());
    }
  } else if (is_purchase_order()) {
    auto& order_data = meta_.purchase_order();

    osslog->set_totalprice(order_data.left_price());
    osslog->set_unitprice(order_data.current_unit_price());

    if (order_data.is_fixed()) {
      osslog->set_fixedprice(1);
    }
  } else if (is_sales_order()) {
    auto& order_data = meta_.sales_order();

    osslog->set_totalprice(order_data.unit_price());
    osslog->set_unitprice(order_data.unit_price() * order_data.origin_item_count());
  }

  telemetry::oss::send_tradeorderpublishorder(ctx, base_info, std::move(*osslog));
}

void order_ticket::write_oss_close_order(rpc::context& ctx) {
  rpc::context::message_holder<tdr2pb::oss::TradeOrderCloseOrder> osslog{ctx};
  telemetry_oss_player_information base_info;
  char openid_str[64] = {0};

  atfw::util::string::int2str(openid_str, sizeof(openid_str) - 1, publisher_.user_id());
  base_info.openid = openid_str;
  base_info.zone_id = publisher_.zone_id();

  auto market_cfg = excel::get_ExcelTradeMarket_by_id(meta_.trade_product_key().trade_market_id());
  if (market_cfg) {
    osslog->set_pricepoolid(market_cfg->calculate_pool_id());
  }

  osslog->set_areaid(get_area_code());
  osslog->set_marketid(get_trade_market_id());
  osslog->set_productid(get_product_key().trade_product_id());
  osslog->set_ordertype(get_order_type());
  osslog->set_tradeorderticketid(get_order_ticket_id());
  osslog->set_slotid(get_slot_id());
  osslog->set_itemtypeid(item_.basic().type_id());
  osslog->set_itemguid(item_.basic().guid());
  osslog->set_itemoriginguid(item_.create_info().origin_guid());
  osslog->set_closereason(static_cast<int32_t>(get_state()));

  if (is_auction_order()) {
    auto& order_data = meta_.auction_order();

    osslog->set_originitemcount(item_.basic().count());
    osslog->set_origintotalprice(order_data.auction_order_meta().origin_price());
    if (item_.basic().count() > 0) {
      osslog->set_originunitprice(osslog->origintotalprice() / item_.basic().count());
    } else {
      osslog->set_originunitprice(osslog->origintotalprice());
    }
    if (get_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION ||
        delay_delay_ticket_state_ == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
      osslog->set_leftitemcount(0);
      osslog->set_lefttotalprice(0);
      osslog->set_leftunitprice(0);
    } else {
      osslog->set_leftitemcount(osslog->originitemcount());
      osslog->set_lefttotalprice(osslog->origintotalprice());
      osslog->set_leftunitprice(osslog->originunitprice());
    }
  } else if (is_purchase_order()) {
    auto& order_data = meta_.purchase_order();

    osslog->set_originitemcount(order_data.origin_item_count());
    osslog->set_origintotalprice(item_.basic().count());
    if (order_data.origin_item_count() > 0) {
      osslog->set_originunitprice(item_.basic().count() / order_data.origin_item_count());
    } else {
      osslog->set_originunitprice(item_.basic().count());
    }
    osslog->set_leftitemcount(order_data.left_item_count());
    osslog->set_lefttotalprice(order_data.left_price());
    if (order_data.origin_item_count() > 0) {
      osslog->set_leftunitprice(order_data.left_price() / order_data.origin_item_count());
    } else {
      osslog->set_leftunitprice(order_data.left_price());
    }

    if (order_data.is_fixed()) {
      osslog->set_fixedprice(1);
    }

    // 订购单应该用成交单里的数据
    if (!checked_confirmation_.empty()) {
      osslog->set_itemtypeid(checked_confirmation_.begin()->second.item_data().basic().type_id());
      osslog->set_itemguid(checked_confirmation_.begin()->second.item_data().basic().guid());
    } else {
      osslog->set_itemtypeid(0);
      osslog->set_itemguid(0);
    }
  } else if (is_sales_order()) {
    auto& order_data = meta_.sales_order();

    osslog->set_originitemcount(order_data.origin_item_count());
    osslog->set_origintotalprice(order_data.unit_price() * order_data.origin_item_count());
    osslog->set_originunitprice(order_data.unit_price());
    osslog->set_leftitemcount(order_data.left_item_count());
    osslog->set_lefttotalprice(order_data.unit_price() * order_data.left_item_count());
    osslog->set_leftunitprice(order_data.unit_price());
  }

  telemetry::oss::send_tradeordercloseorder(ctx, base_info, std::move(*osslog));
}

void order_ticket::write_oss_new_confirmation(rpc::context& ctx, const atfw::trade::DTradeConfirmation& confirmation,
                                              int64_t trace_confirmation_key, int64_t current_role_guid,
                                              uint32_t other_zone_id, uint64_t other_openid, int64_t other_role_guid) {
  rpc::context::message_holder<tdr2pb::oss::TradeOrderNewConfirmation> osslog{ctx};
  telemetry_oss_player_information base_info;
  char openid_str[64] = {0};

  atfw::util::string::int2str(openid_str, sizeof(openid_str) - 1, publisher_.user_id());
  base_info.openid = openid_str;
  base_info.zone_id = publisher_.zone_id();

  auto market_cfg = excel::get_ExcelTradeMarket_by_id(meta_.trade_product_key().trade_market_id());
  if (market_cfg) {
    osslog->set_pricepoolid(market_cfg->calculate_pool_id());
  }

  osslog->set_areaid(get_area_code());
  osslog->set_marketid(get_trade_market_id());
  osslog->set_productid(get_product_key().trade_product_id());
  osslog->set_ordertype(get_order_type());
  osslog->set_tradeorderticketid(get_order_ticket_id());
  osslog->set_slotid(get_slot_id());
  osslog->set_itemtypeid(confirmation.item_data().basic().type_id());
  osslog->set_itemcount(confirmation.item_data().basic().count());
  osslog->set_itemguid(confirmation.item_data().basic().guid());
  osslog->set_itemoriginguid(confirmation.item_data().create_info().origin_guid());

  osslog->set_labelmajorindextype(static_cast<int32_t>(label_.major_index_type()));
  osslog->set_labelminorindextype(static_cast<int32_t>(label_.minor_index_type()));
  write_oss_label_tags(osslog->mutable_labeltagdata());
  write_oss_label_attributes(osslog->mutable_labelattributedata());
  PROJECT_NAMESPACE_ID::battle::affix::write_oss_affix(osslog->mutable_affixdata(),
                                                       confirmation.item_data().data().affix_data());

  // supercwang 为了保证OSS上ConfirmationKey相同，此处使用trace_confirmation_key（原为confirmation_key）
  osslog->set_confirmationkey(trace_confirmation_key);
  osslog->set_unitprice(confirmation.unit_price());
  osslog->set_totalprice(confirmation.total_price());
  osslog->set_finalprice(confirmation.final_price());
  osslog->set_tradeconfirmationtype(confirmation.confirmation_type());
  // 新增数据
  osslog->set_roleguid(current_role_guid);
  osslog->set_otherzoneid(other_zone_id);
  osslog->set_otheropenid(other_openid);
  osslog->set_otherroleguid(other_role_guid);
  osslog->set_rarity(label_rarity_);
  osslog->set_publishtime(meta_.ticket_publish_timestamp().seconds());
  // 获取sp
  auto& key = get_product_key();
  auto sp_info = global_order_manager::me()->get_current_product_sp_info_by_product_key(key);
  if (!sp_info) {
    FCTXLOGERROR(ctx, "get_current_product_sp_info_by_product_key failed by product_key:{}:{}:{}", key.area_code(),
                 key.trade_market_id(), key.trade_product_id());
    osslog->set_sp(0);
  } else {
    osslog->set_sp(sp_info->total_sp_info().standard_price());
  }

  // FCTXLOGDEBUG(ctx, "send_tradeordernewconfirmation {}", osslog->ShortDebugString());

  telemetry::oss::send_tradeordernewconfirmation(ctx, base_info, std::move(*osslog));
}

void order_ticket::write_oss_auction_bid(rpc::context& ctx, const atfw::trade::DTradeBidOrderMeta& bid,
                                         std::pair<int32_t, int32_t> deal_price_change,
                                         std::pair<int32_t, int32_t> bid_price_change, bool take_position) {
  rpc::context::message_holder<tdr2pb::oss::TradeOrderAuctionBid> osslog{ctx};
  telemetry_oss_player_information base_info;
  char openid_str[64] = {0};

  atfw::util::string::int2str(openid_str, sizeof(openid_str) - 1, bid.user_key().user_id());
  base_info.openid = openid_str;
  base_info.zone_id = bid.user_key().zone_id();

  auto market_cfg = excel::get_ExcelTradeMarket_by_id(meta_.trade_product_key().trade_market_id());
  if (market_cfg) {
    osslog->set_pricepoolid(market_cfg->calculate_pool_id());
  }

  osslog->set_areaid(get_area_code());
  osslog->set_marketid(get_trade_market_id());
  osslog->set_productid(get_product_key().trade_product_id());
  osslog->set_tradeorderticketid(get_order_ticket_id());
  osslog->set_slotid(get_slot_id());
  osslog->set_itemtypeid(item_.basic().type_id());
  osslog->set_itemcount(item_.basic().count());
  osslog->set_itemguid(item_.basic().guid());
  osslog->set_itemoriginguid(item_.create_info().origin_guid());

  auto& order_data = meta_.auction_order();

  osslog->set_originprice(order_data.auction_order_meta().origin_price());
  if (item_.basic().count() > 0) {
    osslog->set_unitprice(osslog->originprice() / item_.basic().count());
  } else {
    osslog->set_unitprice(osslog->originprice());
  }

  osslog->set_beforedealprice(deal_price_change.first);
  osslog->set_afterdealprice(deal_price_change.second);
  osslog->set_beforebidprice(bid_price_change.first);
  osslog->set_afterbidprice(bid_price_change.second);
  if (take_position) {
    osslog->set_takeposition(1);
  }
  osslog->set_publisherzoneid(publisher_.zone_id());
  osslog->set_publisheruserid(publisher_.user_id());

  telemetry::oss::send_tradeorderauctionbid(ctx, base_info, std::move(*osslog));
}

atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_ticket_key>
order_ticket::mutable_transaction_participator_data(const std::string& transaction_uuid,
                                                    const google::protobuf::Any& data) {
  auto iter_trans = transaction_participator_data_cache_.find(transaction_uuid);
  if (iter_trans != transaction_participator_data_cache_.end()) {
    return iter_trans->second;
  }

  atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_ticket_key> ret =
      atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_order_ticket_key>();
  if (!ret) {
    return ret;
  }

  if (false == data.UnpackTo(ret.get())) {
    std::string error_msg = ret->InitializationErrorString();
    if (error_msg.empty() && ret->GetDescriptor()->full_name() != data.type_url()) {
      error_msg = "type mismatch, expect: " + std::string{ret->GetDescriptor()->full_name()} +
                  " , got: " + std::string{data.type_url()};
    }

    FWLOGERROR("{} unpack trade_order_transaction_data failed, msg: {}", *this, error_msg);
    return nullptr;
  }

  auto timeout = protobuf_to_system_clock(ret->lock_timeout());
  transaction_participator_data_cache_expire_timepoint_.insert({timeout, transaction_uuid});
  transaction_participator_data_cache_[transaction_uuid] = ret;

  return ret;
}

void order_ticket::remove_transaction_data(rpc::context& ctx, const std::string& transaction_uuid) {
  // 提前移除缓存数据
  auto iter = transaction_participator_data_cache_.find(transaction_uuid);
  if (iter != transaction_participator_data_cache_.end()) {
    if (iter->second && (0 != iter->second->lock_by_server_id() || !iter->second->lock_by_server_name().empty())) {
      unlock(ctx, iter->second->lock_by_server_id(), iter->second->lock_by_server_name());
    }
    transaction_participator_data_cache_.erase(iter);
  }
}

rpc::result_code_type order_ticket::try_transcation(rpc::context& ctx,
                                                    const atfw::trade::trade_order_ticket_key& transaction_data) {
  if (!is_purchase_order() && !is_sales_order()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_INVAILD_DATA);
  }

  rpc::result_code_type::value_type ret = lock(ctx, transaction_data);
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  do {
    if (is_sales_order()) {
      // 出售单判定商品余量
      int32_t total_item_count = 0;
      for (int i = 0; i < transaction_data.event_data_size(); ++i) {
        auto& event_data = transaction_data.event_data(i);
        if (event_data.event_case() != PROJECT_NAMESPACE_ID::trade_order_transaction_event_log::kConfirmation) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION;
          break;
        }

        if (is_finished()) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED;
          break;
        }

        auto& confirmation = event_data.confirmation();
        if (confirmation.confirmation_key() <= 0 ||
            confirmation.confirmation_type() == atfw::trade::EN_TRADE_CONFIRMATION_TYPE_UNKNOWN) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION;
          break;
        }

        if (confirmation.sales_item_data().basic().type_id() != item_.basic().type_id() ||
            confirmation.sales_item_data().basic().count() <= 0) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION;
          break;
        }

        total_item_count += confirmation.sales_item_data().basic().count();
        FWLOGDEBUG("sales order {} left_item_count:{} match_total_count:{}", meta_.trade_order_ticket_id(),
                   meta_.sales_order().left_item_count(), total_item_count);
      }

      if (total_item_count > meta_.sales_order().left_item_count()) {
        ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LEFT_ITEM_NOT_ENOUGH;
        if (global_order_manager::me()->is_open_pressure_test()) {
          FWLOGWARNING("sales order {} left_item_count not enough {} {}", meta_.trade_order_ticket_id(),
                       meta_.sales_order().left_item_count(), total_item_count);
        } else {
          FWLOGDEBUG("sales order {} left_item_count not enough {} {}", meta_.trade_order_ticket_id(),
                     meta_.sales_order().left_item_count(), total_item_count);
        }
        break;
      }
    } else if (is_purchase_order()) {
      // 订购单判定消耗余量
      int32_t total_item_count = 0;
      for (int i = 0; i < transaction_data.event_data_size(); ++i) {
        auto& event_data = transaction_data.event_data(i);
        if (event_data.event_case() != PROJECT_NAMESPACE_ID::trade_order_transaction_event_log::kConfirmation) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION;
          break;
        }

        if (is_finished()) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED;
          break;
        }

        auto& confirmation = event_data.confirmation();
        if (confirmation.confirmation_key() <= 0 ||
            confirmation.confirmation_type() == atfw::trade::EN_TRADE_CONFIRMATION_TYPE_UNKNOWN) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION;
          break;
        }

        if (confirmation.purchase_item_data().basic().type_id() != item_.basic().type_id() ||
            confirmation.purchase_item_data().basic().count() <= 0) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION;
          break;
        }

        total_item_count += confirmation.purchase_item_data().basic().count();
        FWLOGDEBUG("pruchase order {} left_price:{} match_total_count:{}", meta_.trade_order_ticket_id(),
                   meta_.purchase_order().left_price(), total_item_count);
      }

      if (total_item_count > meta_.purchase_order().left_price()) {
        ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LEFT_ITEM_NOT_ENOUGH;
        if (global_order_manager::me()->is_open_pressure_test()) {
          FWLOGWARNING("pruchase order {} left_price not enough {} {}", meta_.trade_order_ticket_id(),
                       meta_.purchase_order().left_price(), total_item_count);
        } else {
          FWLOGDEBUG("pruchase order {} left_price not enough {} {}", meta_.trade_order_ticket_id(),
                     meta_.purchase_order().left_price(), total_item_count);
        }
        break;
      }
    } else {
      ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH;
      break;
    }
  } while (false);

  if (ret < 0) {
    unlock(ctx, transaction_data.lock_by_server_id(), transaction_data.lock_by_server_name());
  }
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type order_ticket::do_transcation_event(rpc::context& ctx,
                                                         const atfw::trade::trade_order_ticket_key& transaction_data) {
  if (!is_purchase_order() && !is_sales_order()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_INVAILD_DATA);
  }

  bool should_finish = false;
  bool should_reset_index = false;

  do {
    if (is_sales_order()) {
      // 出售单判定商品余量
      for (int i = 0; i < transaction_data.event_data_size(); ++i) {
        auto& event_data = transaction_data.event_data(i);
        if (event_data.event_case() != PROJECT_NAMESPACE_ID::trade_order_transaction_event_log::kConfirmation) {
          continue;
        }

        auto& confirmation = event_data.confirmation();
        if (confirmation.confirmation_key() <= 0 ||
            confirmation.confirmation_type() == atfw::trade::EN_TRADE_CONFIRMATION_TYPE_UNKNOWN) {
          continue;
        }

        if (confirmation.sales_item_data().basic().type_id() != item_.basic().type_id() ||
            confirmation.sales_item_data().basic().count() <= 0) {
          continue;
        }

        int32_t sales_item_count = confirmation.sales_item_data().basic().count();
        if (sales_item_count > meta_.sales_order().left_item_count()) {
          FCTXLOGWARNING(ctx, "{} should sale item {}:{}, but left only {}", *this, item_.basic().type_id(),
                         sales_item_count, meta_.sales_order().left_item_count());
          sales_item_count = meta_.sales_order().left_item_count();
        }

        make_unchecked_confirmation(ctx, confirmation, sales_item_count);
        meta_.mutable_sales_order()->set_left_item_count(meta_.sales_order().left_item_count() - sales_item_count);
        should_finish = meta_.sales_order().left_item_count() <= 0;

        // meta变化slot标脏
        FCTXLOGDEBUG(ctx, "{} set_left_item_count mark_order_ticket_slot_order_type_dirty", *this);
        global_order_manager::me()->mark_order_ticket_slot_order_type_dirty(ctx, get_area_code(), get_slot_id(),
                                                                            meta_.type_case());
      }
    } else if (is_purchase_order()) {
      // 订购单判定消耗余量
      for (int i = 0; i < transaction_data.event_data_size(); ++i) {
        auto& event_data = transaction_data.event_data(i);
        if (event_data.event_case() != PROJECT_NAMESPACE_ID::trade_order_transaction_event_log::kConfirmation) {
          continue;
        }

        auto& confirmation = event_data.confirmation();
        if (confirmation.confirmation_key() <= 0 ||
            confirmation.confirmation_type() == atfw::trade::EN_TRADE_CONFIRMATION_TYPE_UNKNOWN) {
          continue;
        }

        if (confirmation.purchase_item_data().basic().type_id() != item_.basic().type_id() ||
            confirmation.purchase_item_data().basic().count() <= 0) {
          continue;
        }

        int32_t purchase_item_count = confirmation.sales_item_data().basic().count();
        if (purchase_item_count > meta_.purchase_order().left_item_count()) {
          FCTXLOGWARNING(ctx, "{} should purchase item {}:{}, but left only {}", *this, item_.basic().type_id(),
                         purchase_item_count, meta_.purchase_order().left_item_count());
          purchase_item_count = meta_.purchase_order().left_item_count();
        }

        int32_t left_price = meta_.purchase_order().left_price();
        if (confirmation.purchase_item_data().basic().count() >= left_price) {
          left_price = 0;
        } else {
          left_price -= confirmation.purchase_item_data().basic().count();
        }

        make_unchecked_confirmation(ctx, confirmation, purchase_item_count);

        meta_.mutable_purchase_order()->set_left_item_count(meta_.purchase_order().left_item_count() -
                                                            purchase_item_count);
        meta_.mutable_purchase_order()->set_left_price(left_price);
        if (meta_.purchase_order().left_item_count() <= 0) {
          should_finish = true;
        } else {
          should_reset_index = true;

          // 下取整，保证拉取到的买单的实际出价一定是能成交的
          meta_.mutable_purchase_order()->set_current_unit_price(left_price / meta_.purchase_order().left_item_count());
        }

        // meta变化slot标脏
        FCTXLOGDEBUG(ctx, "{} set_left_item_count mark_order_ticket_slot_order_type_dirty", *this);
        global_order_manager::me()->mark_order_ticket_slot_order_type_dirty(ctx, get_area_code(), get_slot_id(),
                                                                            meta_.type_case());
      }
    }
  } while (false);

  // 订单执行完毕则要转入已完成转态
  if (should_finish) {
    // 通知发布者玩家 snapshot
    if (get_state() != atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION &&
        delay_delay_ticket_state_ != atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION &&
        publisher_.zone_id() != 0 && publisher_.user_id() != 0) {
      if (is_purchase_order()) {
        mark_snapshot_sync(publisher_);
      } else if (is_sales_order()) {
        mark_snapshot_sync(publisher_);
      }
    }
    close_trading(ctx, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, true);
    global_order_manager::me()->force_trigger_order_ticket_timer(ctx, shared_from_this());
  } else if (should_reset_index) {
    global_order_manager::me()->force_trigger_order_ticket_timer(ctx, shared_from_this());
  }

  RPC_RETURN_CODE(0);
}

const atfw::util::memory::strong_rc_ptr<atframework::distributed_system::transaction_participator_handle>&
order_ticket::get_transaction_handle() const noexcept {
  return transaction_participator_handle_;
}

const atfw::trade::DTradeAuctionMeta& order_ticket::get_auction_meta() const noexcept {
  if (!is_auction_order()) {
    return atfw::trade::DTradeAuctionMeta::default_instance();
  }

  if (!is_readable()) {
    return atfw::trade::DTradeAuctionMeta::default_instance();
  }

  return meta_.auction_order();
}

namespace {
static int32_t auction_price_cal(int32_t bid_price_percentage, int32_t price) {
  int64_t ret = static_cast<int64_t>((static_cast<int64_t>(price) * (100 + bid_price_percentage)) / 10);
  int64_t left = ret % 10;
  ret = ret / 10;
  if (left >= 5) {
    ++ret;
  }
  if (ret == price) {
    ++ret;
  }
  return static_cast<int32_t>(ret);
}
}  // namespace

bool order_ticket::make_db_new_dirty(rpc::context& ctx) {
  if (is_writeable()) {
    ++db_dirty_sequence_current_;
  }

  if (!db_save_interval_dirty_) {
    db_save_next_inverval_time_ = atfw::util::time::time_utility::get_now();
    db_save_interval_dirty_ = true;
    global_order_manager::me()->force_trigger_order_ticket_timer(ctx, shared_from_this());
    return true;
  }

  return false;
}

void order_ticket::debug_make_db_dirty() {
  ++db_dirty_sequence_current_;

  FWLOGDEBUG("{} mark DB dirty", *this);
}

int32_t order_ticket::auction_bid(rpc::context& ctx, const atfw::trade::DTradeBidOrderMeta& bid_data,
                                  const atfw::trade::DTradeClientProfile& bider_client_profile,
                                  uint64_t operator_server_id,
                                  const PROJECT_NAMESPACE_ID::DUserIDKey* operator_user_key) {
  if (!is_auction_order()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH;
  }

  // 允许系统竞拍，此时竞拍者为空id
  // if (bid_data.user_key().zone_id() == 0 || bid_data.user_key().user_id() == 0) {
  //   return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  // }

  if (!lockable(ctx)) {
    if (global_order_manager::me()->is_open_pressure_test()) {
      FWLOGWARNING("order {} is_purchase {} locked by {} {}", meta_.trade_order_ticket_id(), meta_.has_purchase_order(),
                   lock_.lock_by_server_id(), lock_.lock_by_server_name());
    }
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED;
  }

  if (is_finished()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED;
  }

  if (!is_writeable()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_SLOT_MOVED;
  }

  if (atfw::util::time::time_utility::get_now() > get_expire_timepoint().first) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED;
  }

  if (bid_data.price() < meta_.auction_order().auction_order_meta().origin_price()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRICE_INVAILD;
  }

  // 系统竞拍不允许自己提价
  if (bid_data.user_key().zone_id() != 0 && bid_data.user_key().user_id() != 0 &&
      bid_data.user_key().zone_id() == meta_.auction_order().auction_order_meta().user_key().zone_id() &&
      bid_data.user_key().user_id() == meta_.auction_order().auction_order_meta().user_key().user_id()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_AUCTION_BID_SELF;
  }

  auto market_row = excel::get_ExcelTradeMarket_by_id(meta_.trade_product_key().trade_market_id());
  if (market_row == nullptr) {
    return tgf::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TBL;
  }
  int32_t bid_price_percentage = market_row->bid_price_percentage();

  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  bool bid_success = false;
  bool need_unsubscribe = false;
  bool need_subscribe = false;
  PROJECT_NAMESPACE_ID::DUserIDKey unsubscribe_key;

  int32_t old_price = meta_.auction_order().bid_order_meta().price();
  int32_t old_current_price = meta_.auction_order().auction_order_meta().current_price();

  int32_t min_bid_price = 0;
  int32_t fixed_price = meta_.auction_order().auction_order_meta().fixed_price();

  if (old_price == 0) {
    // 没人出过价
    min_bid_price = meta_.auction_order().auction_order_meta().origin_price();  // 最低允许价格是原始价格
  } else {
    min_bid_price = auction_price_cal(bid_price_percentage, old_current_price);  // 最低允许价是上次成交价抬价
  }

  if (fixed_price != 0) {
    // 可以直接出一口价 无视提价
    min_bid_price = std::min(min_bid_price, fixed_price);
  }

  if (bid_data.price() < min_bid_price) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_CURRENT_PRICE_BID_FAILED;
  }

  // 价格高于最低出价
  // 合法

  if (bid_data.price() <= old_price) {
    // 实际出价低于历史最高价价格
    ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_BID_FAILED;

    // 自己出价抬价
    int32_t new_price = auction_price_cal(bid_price_percentage, bid_data.price());
    new_price = new_price > old_price ? old_price : new_price;

    if (new_price > old_current_price) {
      // 抬价成功
      meta_.mutable_auction_order()->mutable_auction_order_meta()->set_current_price(new_price);

      // meta变化slot标脏
      FCTXLOGDEBUG(ctx, "{} auction_bid mark_order_ticket_slot_order_type_dirty", *this);
      global_order_manager::me()->mark_order_ticket_slot_order_type_dirty(ctx, get_area_code(), get_slot_id(),
                                                                          meta_.type_case());

      do {
        if (!wal_publisher_) {
          break;
        }

        int32_t result_code = 0;
        order_ticket_wal_publisher_context wal_ctx{ctx, result_code, operator_server_id, &bid_data.user_key()};
        auto log =
            wal_publisher_->allocate_log(ctx.logical_now(), atfw::trade::DTradeOrderTicketEventLog::kAuction, wal_ctx);
        if (!log) {
          FCTXLOGERROR(ctx, "{} allocate log to change price to {} failed", *this, new_price);
          break;
        }
        FCTXLOGDEBUG(ctx, "{} change price to {}", *this, new_price);

        log->mutable_auction()->set_current_price(new_price);
        protobuf_copy_message(*log->mutable_auction()->mutable_bid_meta(), meta_.auction_order().bid_order_meta());
        wal_publisher_->emplace_back_log(std::move(log), wal_ctx);

        make_db_new_dirty(ctx);

        bid_success = true;
      } while (false);
    }
  } else {
    if (bid_data.user_key().zone_id() != meta_.auction_order().bid_order_meta().user_key().zone_id() ||
        bid_data.user_key().user_id() != meta_.auction_order().bid_order_meta().user_key().user_id()) {
      protobuf_copy_message(unsubscribe_key, meta_.auction_order().bid_order_meta().user_key());
      need_unsubscribe = true;
    }
    need_subscribe = true;
    protobuf_copy_message(*meta_.mutable_auction_order()->mutable_bid_order_meta(), bid_data);
    protobuf_copy_message(other_client_profile_, bider_client_profile);

    int32_t new_price = 0;
    // 分为两种情况
    if (fixed_price != 0 && bid_data.price() >= fixed_price) {
      // 存在一口价且高于一口价
      new_price = fixed_price;
    } else {
      // 没有一口价 走之前逻辑
      // 没有高于一口价 走之前逻辑
      if (old_price == 0) {
        // 没人买 最新价就是原始价
        new_price = meta_.auction_order().auction_order_meta().origin_price();
      } else {
        // 抬价历史最高价
        new_price = auction_price_cal(bid_price_percentage, old_price);
        new_price = new_price > bid_data.price() ? bid_data.price() : new_price;
      }
    }

    // 抬价成功
    meta_.mutable_auction_order()->mutable_auction_order_meta()->set_current_price(new_price);

    // meta变化slot标脏
    FCTXLOGDEBUG(ctx, "{} auction_bid mark_order_ticket_slot_order_type_dirty", *this);
    global_order_manager::me()->mark_order_ticket_slot_order_type_dirty(ctx, get_area_code(), get_slot_id(),
                                                                        meta_.type_case());

    do {
      if (!wal_publisher_) {
        break;
      }

      int32_t result_code = 0;
      order_ticket_wal_publisher_context wal_ctx{ctx, result_code, operator_server_id, &bid_data.user_key()};
      auto log =
          wal_publisher_->allocate_log(ctx.logical_now(), atfw::trade::DTradeOrderTicketEventLog::kAuction, wal_ctx);
      if (!log) {
        FCTXLOGERROR(ctx, "{} allocate log to change bider to {}:{} with price {} failed", *this,
                     bid_data.user_key().zone_id(), bid_data.user_key().user_id(), new_price);
        break;
      }
      FCTXLOGDEBUG(ctx, "{} change bider to {}:{} with price {}", *this, bid_data.user_key().zone_id(),
                   bid_data.user_key().user_id(), new_price);

      log->mutable_auction()->set_current_price(new_price);
      protobuf_copy_message(*log->mutable_auction()->mutable_bid_meta(), meta_.auction_order().bid_order_meta());
      wal_publisher_->emplace_back_log(std::move(log), wal_ctx);

      make_db_new_dirty(ctx);

      bid_success = true;
    } while (false);
  }

  if (bid_success) {
    FCTXLOGDEBUG(ctx, "{} bid successs. event_id_alloc_ {}", *this, event_id_alloc_);

    if (need_subscribe) {
      // auto subscribe
      do {
        if (operator_server_id == 0 || nullptr == operator_user_key) {
          break;
        }
        if (operator_user_key->zone_id() == 0 || operator_user_key->user_id() == 0) {
          break;
        }

        subscribe(ctx, operator_server_id, *operator_user_key, 0);
      } while (false);
    }

    broadcast_event_logs(ctx);

    if (need_unsubscribe) {
      unsubscribe(ctx, unsubscribe_key);
    }
  }

  if (fixed_price != 0 && meta_.auction_order().auction_order_meta().current_price() >=
                              meta_.auction_order().auction_order_meta().fixed_price()) {
    // 成交
    confirm_trading(ctx);
  }

  // OSS Log
  write_oss_auction_bid(ctx, bid_data, {old_current_price, meta_.auction_order().auction_order_meta().current_price()},
                        {old_price, meta_.auction_order().bid_order_meta().price()}, need_subscribe);
  return ret;
}

int32_t order_ticket::send_standalone_wal_message(rpc::context& ctx, uint64_t server_id,
                                                  const PROJECT_NAMESPACE_ID::DUserIDKey& user_key,
                                                  int64_t acknowledge_event_id) {
  if (server_id == 0 || user_key.zone_id() == 0 || user_key.user_id() == 0) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  if (!wal_publisher_) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_INVAILD_DATA;
  }

  rpc::context::message_holder<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync> notify_msg{ctx};
  protobuf_copy_message(*notify_msg->mutable_data()->mutable_ticket_key(), get_ticket_key());
  notify_msg->mutable_data()->set_ticket_martet_id(get_trade_market_id());
  protobuf_copy_message(*notify_msg->add_user_keys(), user_key);

  if (wal_publisher_->get_log_manager().log_begin() == wal_publisher_->get_log_manager().log_end()) {
    if (!global_order_manager::is_instance_destroyed()) {
      global_order_manager::me()->global_metrics_increase_order_ticket_dump_wal_snapshot_counter(1);
    }

    dump_snapshot(ctx, *notify_msg->mutable_data()->mutable_snapshot());
  } else if (!(*wal_publisher_->get_log_manager().log_begin()) ||
             (*wal_publisher_->get_log_manager().log_begin())->event_id() > acknowledge_event_id) {
    if (!global_order_manager::is_instance_destroyed()) {
      global_order_manager::me()->global_metrics_increase_order_ticket_dump_wal_snapshot_counter(1);
    }

    dump_snapshot(ctx, *notify_msg->mutable_data()->mutable_snapshot());
  } else {
    auto iter_begin = wal_publisher_->get_log_manager().log_upper_bound(acknowledge_event_id);
    auto iter_end = wal_publisher_->get_log_manager().log_end();
    for (; iter_begin != iter_end; ++iter_begin) {
      if (!(*iter_begin)) {
        continue;
      }

      protobuf_copy_message(*notify_msg->mutable_data()->add_event_data(), **iter_begin);
    }
  }

  if (!notify_msg->data().has_snapshot() && notify_msg->data().event_data_size() == 0) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }

  int32_t ret = rpc::game::trade_order_ticket_event_sync(ctx, server_id, *notify_msg);
  if (0 != ret) {
    FCTXLOGERROR(ctx, "{} send send_standalone_wal_message to server {:#x} failed, res: {}({})", *this, server_id, ret,
                 protobuf_mini_dumper_get_error_msg(ret));
  }

  return ret;
}

bool order_ticket::fetch_lockable(rpc::context& ctx, uint64_t ignore_server_id, gsl::string_view ignore_server_name,
                                  uint32_t lock_type) const noexcept {
  if (!is_writeable()) {
    return false;
  }

  if (fetch_lock_.lock_by_server_id() == 0 && fetch_lock_.lock_by_server_name().empty()) {
    return true;
  }

  if (fetch_lock_.lock_by_server_id() != 0 && ignore_server_id == fetch_lock_.lock_by_server_id() &&
      (fetch_lock_.lock_type() == 0 || fetch_lock_.lock_type() == lock_type)) {
    return true;
  }

  if (!fetch_lock_.lock_by_server_name().empty() && ignore_server_name == fetch_lock_.lock_by_server_name() &&
      (fetch_lock_.lock_type() == 0 || fetch_lock_.lock_type() == lock_type)) {
    return true;
  }

  auto timeout = protobuf_to_system_clock(fetch_lock_.lock_timeout());
  if (timeout >= ctx.logical_now()) {
    return false;
  } else {
    const_cast<atfw::trade::trade_order_fetch_lock_data*>(&fetch_lock_)->Clear();
    return true;
  }
}

bool order_ticket::fetch_unlock(rpc::context& ctx, uint64_t expected_server_id, gsl::string_view expected_server_name,
                                uint32_t expected_lock_type) noexcept {
  if (!is_writeable()) {
    return false;
  }

  if (expected_lock_type != 0 && fetch_lock_.lock_type() != expected_lock_type) {
    return false;
  }

  bool allowed = false;
  if (expected_server_id == 0 && expected_server_name.empty()) {
    allowed = true;
  } else if (expected_server_id != 0 && expected_server_id == fetch_lock_.lock_by_server_id()) {
    allowed = true;
  } else if (!expected_server_name.empty() && expected_server_name == fetch_lock_.lock_by_server_name()) {
    allowed = true;
  }

  if (allowed) {
    if (tradesvr_order_get_service_cfg().order_ticket_fetch_lock_save_db() &&
        (fetch_lock_.lock_by_server_id() != 0 || !fetch_lock_.lock_by_server_name().empty())) {
      make_db_new_dirty(ctx);
    }

    fetch_lock_.set_lock_type(0);
    fetch_lock_.Clear();
  }

  return allowed;
}

int32_t order_ticket::fetch_lock(rpc::context& ctx, const atfw::trade::trade_order_fetch_lock_data& fetch_lock_data) {
  if (!is_writeable()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE;
  }

  if (fetch_lock_data.lock_by_server_id() == 0 || fetch_lock_data.lock_by_server_name().empty() ||
      fetch_lock_data.lock_timeout().seconds() <= 0) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  auto timeout = protobuf_to_system_clock(fetch_lock_data.lock_timeout());
  if (timeout <= ctx.logical_now()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCK_TIMEOUT;
  }

  if (!fetch_lockable(fetch_lock_data.lock_by_server_id(), fetch_lock_data.lock_by_server_name(),
                      fetch_lock_data.lock_type())) {
    if (global_order_manager::me()->is_open_pressure_test()) {
      FWLOGWARNING("order {} is_purchase {} fetch locked by {} {} {}.failed to new fetch lock {} {} {}",
                   meta_.trade_order_ticket_id(), meta_.has_purchase_order(), fetch_lock_.lock_by_server_id(),
                   fetch_lock_.lock_by_server_name(), fetch_lock_.lock_type(), fetch_lock_data.lock_by_server_id(),
                   fetch_lock_data.lock_by_server_name(), fetch_lock_data.lock_type());
    }
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED;
  }

  if (fetch_lock_data.lock_by_server_id() != fetch_lock_.lock_by_server_id() ||
      fetch_lock_data.lock_by_server_name() != fetch_lock_.lock_by_server_name() ||
      fetch_lock_data.lock_type() != fetch_lock_.lock_type() ||
      fetch_lock_data.lock_timeout().seconds() != fetch_lock_.lock_timeout().seconds() ||
      fetch_lock_data.lock_timeout().nanos() != fetch_lock_.lock_timeout().nanos()) {
    protobuf_copy_message(fetch_lock_, fetch_lock_data);

    if (tradesvr_order_get_service_cfg().order_ticket_fetch_lock_save_db()) {
      make_db_new_dirty(ctx);
    }
  }

  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

std::chrono::system_clock::time_point order_ticket::get_fetch_lock_timeout() const noexcept {
  if (!is_writeable()) {
    return std::chrono::system_clock::from_time_t(0);
  }

  return protobuf_to_system_clock(fetch_lock_.lock_timeout());
}

int64_t order_ticket::get_fetch_lock_seconds() const noexcept { return fetch_lock_.lock_timeout().seconds(); }
