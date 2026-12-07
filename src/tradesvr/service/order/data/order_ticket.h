// Copyright 2026 atframework
// Created by owent on 2026-11-30

#pragma once

#include <gsl/select-gsl.h>
#include <std/explicit_declare.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.struct.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/server_frame_build_feature.h>

#include <absl/container/btree_map.h>

#include <log/log_wrapper.h>
#include <memory/rc_ptr.h>

#include <dispatcher/task_type_traits.h>
#include <rpc/rpc_common_types.h>

#include <data/user_key_hash_helper.h>

#include <trade/trade_index_ulility.h>

#include <atomic>
#include <chrono>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "data/order_ticket_participator_handle.h"
#include "data/order_ticket_wal_handle.h"

namespace PROJECT_NAMESPACE_ID {
class DUserIDKey;
};  // namespace PROJECT_NAMESPACE_ID

namespace atframework {
namespace trade {
class trade_order_ticket_key;
class trade_order_transaction_data;
class DTradeOrderHeartbeatData;
class table_trade_order_ticket_detail_immutable_blob_data;
class table_trade_order_ticket_detail_mutable_blob_data;
};  // namespace trade
}  // namespace atframework

namespace rpc {
class context;
};

class order_ticket : public atfw::util::memory::enable_shared_rc_from_this<order_ticket> {
 public:
  using ptr_type = atfw::util::memory::strong_rc_ptr<order_ticket>;
  using trade_order_ticket_price_index_key = atfw::trade_api::trade_order_ticket_price_index_key;
  using trade_order_ticket_recommend_score_index_key = atfw::trade_api::trade_order_ticket_recommend_score_index_key;

  enum class object_state : int32_t {
    kKey = 0,
    kReadable = 1,
    kWritable = 2,
    kNotFound = 3,
  };

  enum class recommend_new_type : uint32_t {
    kPublishNew = 0,
    kPublishRecent = 1,
    kMax = 2,
  };

  enum class global_price_index_mode : uint32_t {
    kNone = 0,
    kBasic = 1,
    kAll = 2,
  };

  struct recommend_publish_new_info {
    // 时间粒度-第一优先级
    time_t timepoint;
    // 稀有度-第二优先级
    int32_t rarity;
    // 推荐分-第三优先级
    atfw::trade_api::trade_order_ticket_recommend_score_index_key recommend_score_key;

    inline recommend_publish_new_info()
        : timepoint(-1), rarity(-1), recommend_score_key(get_invalid_recommend_score_index()) {}

    inline bool valid() const noexcept { return timepoint > 0 && recommend_score_key.is_valid(); }

    inline bool operator==(const recommend_publish_new_info& other) const noexcept {
      return timepoint == other.timepoint && rarity == other.rarity && recommend_score_key == other.recommend_score_key;
    }

    inline bool operator!=(const recommend_publish_new_info& other) const noexcept { return !(*this == other); }
  };

  class manager_accessor {
   private:
    friend class global_order_manager;
    friend class internal_algorithm_for_order_ticket_price;
    friend class internal_algorithm_for_order_ticket_recommend_score;

    ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type make_readable(rpc::context& ctx, order_ticket& obj);
    ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type make_writeable(rpc::context& ctx, order_ticket& obj);
    static void downgrade_to_readable(rpc::context& ctx, order_ticket& obj);

    static void set_stored_slot_product_key(order_ticket& obj, const atfw::trade::DTradeMarketProductKey& product_key);
    static void set_stored_slot_timer(order_ticket& obj, std::pair<time_t, int64_t> timeout);
    static void set_stored_slot_price_index(order_ticket& obj,
                                            const atfw::trade_api::trade_order_ticket_price_index_key& price_index);
    static void set_stored_slot_fixed_price_index(
        order_ticket& obj, const atfw::trade_api::trade_order_ticket_price_index_key& price_index);
    static void set_stored_global_current_price_index(
        order_ticket& obj, const atfw::trade_api::trade_order_ticket_price_index_key& price_index);
    static void set_stored_global_fixed_price_index(
        order_ticket& obj, const atfw::trade_api::trade_order_ticket_price_index_key& price_index);
    static void set_stored_global_current_price_custom_index(order_ticket& obj, int32_t index_type, bool value);
    static void set_stored_global_fixed_price_custom_index(order_ticket& obj, int32_t index_type, bool value);
    static void set_stored_global_recommend_custom_index(order_ticket& obj, int32_t index_type, bool value);
    static void set_stored_global_recommend_view_index_key(
        order_ticket& obj, const atfw::trade_api::trade_order_ticket_recommend_score_index_key& price);

    static void set_stored_global_recommend_score_index(
        order_ticket& obj, const atfw::trade_api::trade_order_ticket_recommend_score_index_key& recommend_score_index);

    static void set_stored_global_recommend_rarity_index(order_ticket& obj, int32_t rarity_index);
    static void set_stored_global_recommend_new_index(order_ticket& obj, const recommend_publish_new_info& new_index);

    static void set_db_operation_protect_timepoint(order_ticket& obj, time_t timepoint);
  };

 private:
  struct order_ticket_ctor_helper_type {};
  friend class manager_accessor;

 public:
  static std::pair<time_t, int64_t> get_invalid_timer_timeout() noexcept;
  static atfw::trade_api::trade_order_ticket_price_index_key get_invalid_price_index() noexcept;
  static atfw::trade_api::trade_order_ticket_recommend_score_index_key get_invalid_recommend_score_index() noexcept;

  explicit order_ticket(order_ticket_ctor_helper_type&, const atfw::trade::trade_order_ticket_key& key);
  explicit order_ticket(order_ticket_ctor_helper_type&, atfw::trade::DTradeOrderTicketMeta&& meta);

  ~order_ticket();

  static ptr_type create(const atfw::trade::trade_order_ticket_key& key);
  static ptr_type create(atfw::trade::DTradeOrderTicketMeta&& meta);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type load_readable_details(rpc::context& ctx);

  bool check_cache(const atfw::trade::trade_order_ticket_key& key) const noexcept;

  bool check_cache(const atfw::trade::DTradeOrderTicketMeta& meta) const noexcept;

  inline bool is_readable() const noexcept {
    return data_state_ == object_state::kReadable || data_state_ == object_state::kWritable;
  }

  inline bool is_writeable() const noexcept { return data_state_ == object_state::kWritable; }

  inline bool is_not_found() const noexcept { return data_state_ == object_state::kNotFound; }

  bool is_finished() const noexcept;

  bool is_final_finished() const noexcept;

  bool is_io_task_running() const noexcept;

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type await_io_task_running(rpc::context& ctx);

  void reset_io_task(task_type_trait::id_type checked_task_id) noexcept;

  inline bool is_db_dirty() const noexcept { return db_dirty_sequence_current_ > db_dirty_sequence_saved_; }
  inline int64_t get_current_data_version() const noexcept { return db_dirty_sequence_current_; }

  inline bool is_db_save_interval_dirty() { return db_save_interval_dirty_; }

  inline int32_t get_area_code() const noexcept { return meta_.trade_product_key().area_code(); }
  inline int32_t get_slot_id() const noexcept { return meta_.slot_id(); }
  inline int64_t get_order_ticket_id() const noexcept { return meta_.trade_order_ticket_id(); }
  inline int32_t get_order_type() const noexcept { return meta_.type_case(); }

  inline int32_t get_trade_market_id() const noexcept { return meta_.trade_product_key().trade_market_id(); }

  inline const atfw::trade::DTradeOrderTicketMeta& get_meta() const noexcept { return meta_; }

  inline const atfw::trade::trade_order_transaction_data& get_lock() const noexcept { return lock_; }

  inline const atfw::trade::DTradeMarketProductKey& get_product_key() const noexcept {
    return meta_.trade_product_key();
  }

  inline const atfw::trade::DTradeOrderTicketLabel& get_label() const noexcept { return label_; }

  inline int32_t get_label_rarity() const noexcept { return label_.rarity(); }

  inline const std::unordered_map<int32_t, std::vector<int64_t>>& get_label_custom_indexes() const noexcept {
    return label_custom_index_;
  }

  inline gsl::span<const int64_t> get_label_custom_index(int32_t index_type) const noexcept {
    auto iter = label_custom_index_.find(index_type);
    if (iter == label_custom_index_.end()) {
      return {};
    }

    return gsl::make_span(iter->second);
  }

  atfw::trade::trade_order_ticket_key get_ticket_key() const noexcept;

  int32_t load(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& meta, bool overwrite_meta);

  int32_t load(rpc::context& ctx,
               const atfw::trade::table_trade_order_ticket_detail_immutable_blob_data& immutable_db_data,
               const atfw::trade::table_trade_order_ticket_detail_mutable_blob_data& mutable_db_data);

  int32_t dump_meta(rpc::context& ctx, atfw::trade::DTradeOrderTicketMeta& meta);

  int32_t dump_snapshot(rpc::context& ctx, atfw::trade::DTradeOrderTicketDetail& detail);

  int32_t dump_mutable(rpc::context& ctx,
                       atfw::trade::table_trade_order_ticket_detail_mutable_blob_data& mutable_db_data);
  int32_t dump_mutable(rpc::context& ctx, atfw::trade::DTradeOrderTicketDetailMutable& mutable_detail);
  int32_t dump_immutable(atfw::trade::DTradeOrderTicketDetailImmutable& immutable_detail);

  int32_t dump(rpc::context& ctx, atfw::trade::DTradeOrderTicketDetailMutable& mutable_detail,
               atfw::trade::DTradeOrderTicketDetailImmutable& immutable_detail, bool need_immutable);

  int32_t dump(rpc::context& ctx, atfw::trade::table_trade_order_ticket_detail_mutable_blob_data& mutable_db_data,
               atfw::trade::table_trade_order_ticket_detail_immutable_blob_data& immutable_db_data,
               bool need_immutable);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type save(rpc::context& ctx);

  void refresh_feature_limit(rpc::context& ctx);

  gsl::string_view get_status_name() const noexcept;

  order_ticket_wal_publisher_type& get_wal_publisher() noexcept;
  const order_ticket_wal_publisher_type& get_wal_publisher() const noexcept;

  void broadcast_event_logs(::rpc::context& ctx);

  int64_t alloc_event_id() noexcept;
  inline int64_t get_last_event_id() const { return event_id_alloc_; }

  bool subscribable(const PROJECT_NAMESPACE_ID::DUserIDKey& user_key) const noexcept;

  void subscribe(rpc::context& ctx, uint64_t server_inst_id, const PROJECT_NAMESPACE_ID::DUserIDKey& user_key,
                 const atfw::trade::DTradeOrderHeartbeatData& req);
  void subscribe(rpc::context& ctx, uint64_t server_inst_id, const PROJECT_NAMESPACE_ID::DUserIDKey& user_key,
                 int64_t event_id);
  void unsubscribe(rpc::context& ctx, const PROJECT_NAMESPACE_ID::DUserIDKey& user_key);

  int64_t get_current_price() const noexcept;

  int64_t get_fixed_price() const noexcept;

  bool check_price(atfw::trade::EnTradePriceMode price_mode, int64_t min_price, int64_t max_price) const noexcept;

  atfw::trade_api::trade_order_ticket_price_index_key get_current_price_index() const noexcept;

  atfw::trade_api::trade_order_ticket_price_index_key get_fixed_price_index() const noexcept;

  atfw::trade_api::trade_order_ticket_recommend_score_index_key get_recommend_score_index() const noexcept;

  void update_recommend_score_index(rpc::context& ctx);

  inline bool is_sales_order() const noexcept { return meta_.has_sales_order(); }

  inline bool is_purchase_order() const noexcept { return meta_.has_purchase_order(); }

  inline bool is_auction_order() const noexcept { return meta_.has_auction_order(); }

  bool is_pending() const noexcept;

  bool is_trading() const noexcept;

  global_price_index_mode get_global_price_index_mode() const noexcept;

  bool is_global_recommend_index_available() const noexcept;

  bool create_confirm(rpc::context& ctx, uint64_t operator_server_id,
                      const PROJECT_NAMESPACE_ID::DUserIDKey* operator_user_key);

  bool start_trading(rpc::context& ctx);

  int32_t close_trading(rpc::context& ctx, atfw::trade::EnTradeOrderTicketState to_state);

  int32_t confirm_trading(rpc::context& ctx);

  bool auto_confirm_trading(rpc::context& ctx);

  bool lockable(rpc::context& ctx, uint64_t ignore_server_id = 0,
                gsl::string_view ignore_server_name = {}) const noexcept;

  bool unlock(rpc::context& ctx, uint64_t expected_server_id, gsl::string_view expected_server_name);

  int32_t lock(rpc::context& ctx, const atfw::trade::trade_order_transaction_data& transaction_data);

  void mark_snapshot_sync(const PROJECT_NAMESPACE_ID::DUserIDKey& user_key);

  std::chrono::system_clock::time_point get_final_finished_timepoint() const noexcept {
    return final_finish_timepoint_;
  }

  std::chrono::system_clock::time_point get_memory_created_timepoint() const noexcept {
    return memory_created_timepoint_;
  }

  std::pair<time_t, int64_t> get_effective_timepoint() const noexcept;

  std::pair<time_t, int64_t> get_expire_timepoint() const noexcept;

  std::pair<time_t, int64_t> get_lock_timeout() const noexcept;

  std::pair<time_t, int64_t> get_next_confirmation_checkpoint() const noexcept;

  time_t get_auction_confirmation_key_retry_timepoint() const noexcept;

  std::pair<time_t, int64_t> get_db_operation_protect_timepoint() const noexcept;

  std::pair<time_t, int64_t> get_db_save_interval_dirty_timeout() const noexcept;

  bool make_db_new_dirty(rpc::context& ctx);

  void debug_make_db_dirty();

  inline bool has_db_save_waiting() const noexcept { return db_save_waiting_counter_.load() > 0; }

  bool is_in_any_stored_index() const noexcept;

  inline const atfw::trade::DTradeMarketProductKey& get_stored_slot_product_key() const noexcept {
    return stored_slot_product_key_;
  }

  std::pair<time_t, int64_t> get_stored_slot_timer() const noexcept;

  /**
   * @brief Get the stored price index object
   *
   * @return invalid data means not in index
   */
  atfw::trade_api::trade_order_ticket_price_index_key get_stored_slot_price_index() const noexcept;
  atfw::trade_api::trade_order_ticket_price_index_key get_stored_slot_fixed_price_index() const noexcept;
  atfw::trade_api::trade_order_ticket_price_index_key get_stored_global_current_price_index() const noexcept;
  atfw::trade_api::trade_order_ticket_price_index_key get_stored_global_fixed_price_index() const noexcept;
  atfw::trade_api::trade_order_ticket_recommend_score_index_key get_stored_global_recommend_score_index()
      const noexcept;
  int32_t get_stored_global_recommend_rarity_index() const noexcept;
  inline bool get_stored_global_current_price_custom_index(int32_t index_type) const noexcept {
    return stored_global_current_price_custom_index_.find(index_type) !=
           stored_global_current_price_custom_index_.end();
  }

  inline bool get_stored_global_fixed_price_custom_index(int32_t index_type) const noexcept {
    return stored_global_fixed_price_custom_index_.find(index_type) != stored_global_fixed_price_custom_index_.end();
  }

  inline bool get_stored_global_recommend_custom_index(int32_t index_type) const noexcept {
    return stored_global_recommend_custom_index_.find(index_type) != stored_global_recommend_custom_index_.end();
  }

  inline const atfw::trade_api::trade_order_ticket_recommend_score_index_key&
  get_stored_global_recommend_view_index_key() const noexcept {
    return stored_global_recommend_view_index_key_;
  }

  const recommend_publish_new_info& get_stored_global_recommend_new_index() const noexcept;
  time_t get_current_publish_timepoint() const noexcept;
  recommend_publish_new_info get_current_global_recommend_new_index() const noexcept;

  std::pair<int64_t, int64_t> get_onsale_price() const noexcept;

  inline atfw::trade::EnTradeOrderTicketState get_state() const noexcept { return meta_.ticket_state(); }

  atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_transaction_data> mutable_transaction_participator_data(
      const std::string& transaction_uuid, const google::protobuf::Any& data);

  void remove_transaction_data(rpc::context& ctx, const std::string& transaction_uuid,
                               const google::protobuf::Any& stored_data);

  bool has_finished_transaction(rpc::context& ctx, const std::string& uuid) const;
  void remember_finished_transaction(rpc::context& ctx, const atfw::distributed_system::transaction_metadata& metadata);
  time_t get_next_finished_transaction_expiration() const noexcept;

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type try_transcation(
      rpc::context& ctx, const atfw::trade::trade_order_transaction_data& transaction_data);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type do_transcation_event(
      rpc::context& ctx, const atfw::trade::trade_order_transaction_data& transaction_data,
      const atfw::distributed_system::transaction_metadata& metadata);

  const atfw::util::memory::strong_rc_ptr<atframework::distributed_system::transaction_participator_handle>&
  get_transaction_handle() const noexcept;

  const atfw::trade::DTradeAuctionMeta& get_auction_meta() const noexcept;

  int32_t auction_bid(rpc::context& ctx, const atfw::trade::DTradeBidOrderMeta& bid_data,
                      const atfw::trade::DTradeClientProfile& bider_client_profile, uint64_t operator_server_id,
                      const PROJECT_NAMESPACE_ID::DUserIDKey* operator_user_key);

  int32_t send_standalone_wal_message(rpc::context& ctx, uint64_t server_id,
                                      const PROJECT_NAMESPACE_ID::DUserIDKey& user_key, int64_t acknowledge_event_id);

  bool fetch_lockable(rpc::context& ctx, uint64_t ignore_server_id = 0, gsl::string_view ignore_server_name = {},
                      uint32_t lock_type = 0) const noexcept;

  bool fetch_unlock(rpc::context& ctx, uint64_t expected_server_id, gsl::string_view expected_server_name,
                    uint32_t expected_lock_type) noexcept;

  int32_t fetch_lock(rpc::context& ctx, const atfw::trade::trade_order_fetch_lock_data& fetch_lock_data);

  std::chrono::system_clock::time_point get_fetch_lock_timeout() const noexcept;

  int64_t get_fetch_lock_seconds() const noexcept;

 private:
  void patch_publisher_in_meta();

  void update_next_confirmation_checkpoint(rpc::context& ctx);

  void process_confirmation_checking(rpc::context& ctx);
  void make_unchecked_confirmation(rpc::context& ctx, const atfw::trade::trade_order_confirmation& confirmation,
                                   int64_t fix_sales_item_count);

  struct make_confirmation_reset_guid_option {
    int64_t item_guid = 0;
    int64_t item_count = 0;
    int64_t confirmation_key = 0;

    inline make_confirmation_reset_guid_option() {}
  };
  struct make_confirmation_options {
    std::vector<make_confirmation_reset_guid_option> reset_item_uuid;
    atfw::trade::EnTradeOrderTicketState final_state = atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION;

    inline make_confirmation_options() noexcept {}
  };

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type check_confirmation_for_auction(
      rpc::context& ctx,
      const atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_confirmation>& confirmation_ptr,
      make_confirmation_options& options);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type check_confirmation(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_confirmation> confirmation_ptr);

  void make_confirmation_checked_for_sales(rpc::context& ctx, const atfw::trade::trade_order_confirmation& confirmation,
                                           const make_confirmation_options& options);

  void make_confirmation_checked_for_purchase(rpc::context& ctx,
                                              const atfw::trade::trade_order_confirmation& confirmation,
                                              const make_confirmation_options& options);

  void make_confirmation_checked_for_auction(rpc::context& ctx,
                                             const atfw::trade::trade_order_confirmation& confirmation,
                                             const make_confirmation_options& options);

  int32_t close_trading(rpc::context& ctx, atfw::trade::EnTradeOrderTicketState to_state, bool force);
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type reject_invalid_purchase_settlement(
      rpc::context& ctx, const atfw::trade::trade_order_transaction_data& transaction_data);

  void switch_state_to(rpc::context& ctx, atfw::trade::EnTradeOrderTicketState to_state);

  /**
   * @brief 确保数据可读（已拉取Meta数据）
   * @note 请不要直接使用本接口，而是使用 global_order_manager::mutable_readable_order_ticket
   *
   * @param ctx RPC上下文
   * @return 错误码或0
   */
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type make_readable(rpc::context& ctx);

  /**
   * @brief 确保数据可写（已拉取详细数据）
   * @note 请不要直接使用本接口，而是使用 global_order_manager::mutable_writeable_order_ticket
   *
   * @param ctx RPC上下文
   * @param 用于补全 readable 数据
   * @return 错误码或0
   */
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type make_writeable(rpc::context& ctx, bool for_readable);

  void cleanup_event_logs();

  void clear_data(object_state target_state);

  void allocate_auction_confirmation_key(rpc::context& ctx);

 private:
  object_state data_state_;
  int64_t event_id_alloc_;
  int32_t db_overflow_count_;
  uint64_t db_record_version_;
  int32_t db_save_sequence_next_;
  int32_t db_save_sequence_done_;
  int64_t db_dirty_sequence_current_;
  int64_t db_dirty_sequence_saved_;
  std::atomic<int64_t> db_save_waiting_counter_;
  time_t db_operation_protect_time_;

  // db定时间隔存储，如果auction_bid
  bool db_read_previous_failed_;
  bool db_save_previous_failed_;
  bool db_save_interval_dirty_;
  time_t db_save_next_inverval_time_;

  enum class db_fix_mode : int32_t {
    kNone = 0,
    kOldVersion = 1,
  };
  db_fix_mode db_fix_mode_;

  // slot内基础商品索引
  atfw::trade::DTradeMarketProductKey stored_slot_product_key_;

  // slot定时器索引
  std::pair<time_t, int64_t> stored_slot_timer_;

  // slot内价格索引
  atfw::trade_api::trade_order_ticket_price_index_key stored_slot_price_index_;
  atfw::trade_api::trade_order_ticket_price_index_key stored_slot_fixed_price_index_;
  // global价格索引
  atfw::trade_api::trade_order_ticket_price_index_key stored_global_current_price_index_;
  atfw::trade_api::trade_order_ticket_price_index_key stored_global_fixed_price_index_;

  // 自定义索引的价格索引记录（<类型,索引里的值>）
  std::unordered_set<int32_t> stored_global_current_price_custom_index_;
  std::unordered_set<int32_t> stored_global_fixed_price_custom_index_;

  // 自定义索引的推荐索引记录（<类型,索引里的值>）
  std::unordered_set<int32_t> stored_global_recommend_custom_index_;

  // 推荐视图的索引Key
  atfw::trade_api::trade_order_ticket_recommend_score_index_key stored_global_recommend_view_index_key_;

  // global推荐索引 - 推荐分
  atfw::trade_api::trade_order_ticket_recommend_score_index_key current_global_recommend_score_index_;
  atfw::trade_api::trade_order_ticket_recommend_score_index_key stored_global_recommend_score_index_;
  int32_t stored_global_recommend_rarity_index_;
  // global推荐索引 - 新上架-推荐分
  recommend_publish_new_info stored_global_recommend_new_index_;

  task_type_trait::task_type io_task_;

  // 基本数据
  atfw::trade::DTradeOrderTicketMeta meta_;
  atfw::trade::EnTradeOrderTicketState delay_delay_ticket_state_;
  std::chrono::system_clock::time_point final_finish_timepoint_;
  std::chrono::system_clock::time_point memory_created_timepoint_;

  PROJECT_NAMESPACE_ID::DItemInstance item_;
  std::unordered_map<int64_t, atfw::trade::DTradeConfirmation> checked_confirmation_;
  std::unordered_map<int64_t, atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_confirmation>>
      unchecked_confirmation_;
  int64_t auction_confirmation_key_ = 0;
  // A nonzero retry time keeps the winning bid fixed while its confirmation key is pending.
  time_t auction_confirmation_key_retry_timepoint_ = 0;
  bool auction_confirmation_key_allocating_ = false;
  atfw::trade::trade_order_transaction_data lock_;
  PROJECT_NAMESPACE_ID::DUserIDKey publisher_;

  // Fetch lock
  atfw::trade::trade_order_fetch_lock_data fetch_lock_;

  // 统计类数据
  atfw::trade::DTradeProductProfile product_profile_;
  // 发布者客户端信息
  atfw::trade::DTradeClientProfile publisher_client_profile_;
  // 记录对方客户端信息（竞标时缓存竞拍者）
  atfw::trade::DTradeClientProfile other_client_profile_;

  // 额外数据
  atfw::trade::DTradeOrderTicketLabel label_;
  std::unordered_map<int32_t, std::vector<int64_t>> label_custom_index_;

  // 事务和WAL
  order_ticket_wal_publisher_log_operator::strong_ptr<order_ticket_wal_publisher_type> wal_publisher_;
  atfw::util::memory::strong_rc_ptr<atframework::distributed_system::transaction_participator_handle>
      transaction_participator_handle_;
  absl::btree_map<std::string, atfw::util::memory::strong_rc_ptr<atfw::trade::trade_order_transaction_data>>
      transaction_participator_data_cache_;
  absl::btree_multimap<std::chrono::system_clock::time_point, std::string>
      transaction_participator_data_cache_expire_timepoint_;
  std::unordered_map<std::string, std::chrono::system_clock::time_point> finished_transactions_;
  std::chrono::system_clock::time_point first_expired_transaction_uuid_timepoint_;

  // 异步任务通知
  std::unordered_set<PROJECT_NAMESPACE_ID::DUserIDKey, user_key_hash_t, user_key_equal_t> notify_async_job_snapshot_;

  // 最近一次save是否超时
  bool is_last_save_timeout_ = false;
};

namespace LOG_WRAPPER_FWAPI_NAMESPACE_ID {
template <typename Char>
struct formatter<order_ticket, Char> : formatter<std::string> {
  template <class FormatContext>
  auto format(const order_ticket& ot, FormatContext& ctx) const {
    if (ot.is_readable()) {
      return LOG_WRAPPER_FWAPI_FORMAT_TO(ctx.out(), "slot {}:{} order_ticket {}({},type={},market_id={},status={})",
                                         ot.get_area_code(), ot.get_slot_id(), ot.get_order_ticket_id(),
                                         reinterpret_cast<const void*>(&ot), ot.get_order_type(),
                                         ot.get_trade_market_id(), ot.get_status_name());
    }

    return LOG_WRAPPER_FWAPI_FORMAT_TO(ctx.out(), "slot {}:{} order_ticket {}({},type={},status={})",
                                       ot.get_area_code(), ot.get_slot_id(), ot.get_order_ticket_id(),
                                       reinterpret_cast<const void*>(&ot), ot.get_order_type(), ot.get_status_name());
  }
};
}  // namespace LOG_WRAPPER_FWAPI_NAMESPACE_ID
