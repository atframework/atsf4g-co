// Copyright 2026 atframework

#pragma once

#include <rpc/rpc_common_types.h>

#include <config/compiler/protobuf_prefix.h>

#include <protocol/common/com.struct.item.common.pb.h>
#include <protocol/pbdesc/com.protocol.trade.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.struct.pb.h>
#include <protocol/pbdesc/trade_index_service.pb.h>
#include <protocol/pbdesc/trade_matchmaking_service.pb.h>
#include <protocol/pbdesc/trade_order_service.pb.h>

#include <config/compiler/protobuf_suffix.h>

#include <memory/object_stl_unordered_map.h>

#include <absl/container/flat_hash_map.h>
#include <config/excel_type_trait_setting.h>
#include <dispatcher/task_type_traits.h>
#include <lock/spin_rw_lock.h>
#include <logic/item/user_item_operation_handler.h>
#include <trade/trade_algorithm.h>

#include <chrono>
#include <list>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rpc {
class context;
}

class user;

struct user_trade_ticket_blob {
 public:
  atframework::trade::DTradeOrderTicketDetail* mutable_detail();
  const atframework::trade::DTradeOrderTicketDetail& detail() const;
  atframework::trade::DTradeOrderTicketMeta* mutable_meta();
  const atframework::trade::DTradeOrderTicketMeta& meta() const;
  atframework::trade::DUserTradeConfirmData* mutable_confirmation_data();
  const atframework::trade::DUserTradeConfirmData& confirmation_data() const;
  google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasicOffset>* mutable_auto_receive();
  const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasicOffset>& auto_receive() const;
  void set_auto_remove(bool in);
  bool auto_remove() const;
  void set_refund();
  bool refund() const;
  void set_ace_clone();
  bool ace_clone() const;
  time_t auto_removable_timestamp() const;
  void set_auto_removable_timestamp(time_t in);
  void Clear();
  const atframework::trade::user_trade_ticket_detail& blob();
  void Move(user_trade_ticket_blob&& data);
  void Copy(const user_trade_ticket_blob& data);

  user_trade_ticket_blob() = delete;
  explicit user_trade_ticket_blob(const atframework::trade::user_trade_ticket_detail& data);
  explicit user_trade_ticket_blob(atframework::trade::user_trade_ticket_detail&& data);
  user_trade_ticket_blob(const user_trade_ticket_blob& data);
  user_trade_ticket_blob(user_trade_ticket_blob&& data);

  void mark_heartbeat_retry(user* owner);
  void mark_heartbeat_retry_slow(user* owner);

  void fetch_heartbeat_data(atframework::trade::DTradeOrderHeartbeatData& out);

  void init_failed_order_statistics(
      util::memory::strong_rc_ptr<std::unordered_map<int32_t, int32_t>> failed_order_statistics);
  void on_ticket_confirm(int32_t count);

 public:
  struct ticket_finish_waiter_priv_data {
    uint64_t task_id;
    size_t await_order_count;
    uint64_t sequence;
  };
  void init_ticket_finish_waiter(util::memory::strong_rc_ptr<ticket_finish_waiter_priv_data> priv_data);
  void resume_ticket_finish_waiter(rpc::context& ctx);

 private:
  atframework::trade::user_trade_ticket_detail db_cache_;
  time_t auto_removable_timestamp_ = 0;
  std::list<util::memory::strong_rc_ptr<ticket_finish_waiter_priv_data>> priv_datas_;
  std::list<util::memory::strong_rc_ptr<std::unordered_map<int32_t, int32_t>>> order_statistics_;
};

using user_trade_ticket_blob_t = user_trade_ticket_blob;
using user_trade_ticket_blob_ptr_t = util::memory::strong_rc_ptr<user_trade_ticket_blob_t>;
using trade_order_publish_data = atframework::trade::user_trade_ticket_table_detail;

enum class ticket_type {
  kTicketTypeSale = 1,
  kTicketTypePurchase = 2,
};
enum class ticket_type_status {
  kTicketTypeStatusVaild = 1,
  kTicketTypeStatusClose = 2,
  kTicketTypeStatusAutoRemove = 3,
};
struct trade_order_data {
  void fetch_orders(user* owner_,
                    google::protobuf::RepeatedPtrField<atframework::trade::DTradeMetaConfirmation>& order) const;
  void auto_remove_order(user* owner_, int32_t market_id);
  void remove_limit_order(user* owner_, int32_t market_id, ticket_type type);

  std::unordered_map<int64_t, user_trade_ticket_blob_ptr_t> vaild_orders_;
  std::unordered_map<int64_t, user_trade_ticket_blob_ptr_t> close_orders_;
  std::unordered_map<int64_t, user_trade_ticket_blob_ptr_t> auto_removable_orders_;

  std::map<std::pair<time_t, int64_t>, user_trade_ticket_blob_ptr_t> order_by_time_;
  time_t close_order_auto_removable_timestamp_ = INT64_MAX;
};

struct trade_market_order_data {
  trade_order_data sale_data_;
  trade_order_data purchase_data_;
};

class user_trade_manager {
  friend struct user_trade_ticket_blob;
  friend struct trade_order_data;
  struct user_trade_manager_data_cache {
    friend struct trade_order_data;

   public:
    explicit user_trade_manager_data_cache(user& owner);
    void init_from_table_data(rpc::context& ctx, const PROJECT_NAMESPACE_ID::table_user& user_table);
    void dump(PROJECT_NAMESPACE_ID::table_user& user, bool trade_blob_only);
    void on_saved();

    void login_init_remove_invalid_order(rpc::context& ctx);
    // 检查一致性
    void login_init_confirm_data_check(rpc::context& ctx);
    void login_init_remove_limit_order(rpc::context& ctx);
    // 发布订单 初始化数据
    user_trade_ticket_blob_ptr_t publish_orders(rpc::context& ctx, trade_order_publish_data&& trade_ticket);

    user_trade_ticket_blob_ptr_t fetch_order_without_dirty(int64_t trade_order_ticket_id);
    size_t fetch_map_order_size(int64_t trade_order_ticket_id);
    user_trade_ticket_blob_ptr_t fetch_first_map_order_without_dirty(int64_t trade_order_ticket_id);
    const std::set<int64_t>& fetch_all_map_order_without_dirty(int64_t trade_order_ticket_id);
    bool is_ticket_vaild(int64_t trade_order_ticket_id);

    void fetch_orders(google::protobuf::RepeatedPtrField<atframework::trade::DTradeMetaConfirmation>& order) const;
    void fetch_orders(int32_t market_id,
                      google::protobuf::RepeatedPtrField<atframework::trade::DTradeMetaConfirmation>& order) const;
    bool has_ticket_order(int64_t trade_order_ticket_id);
    int32_t ticket_delete(int64_t trade_order_ticket_id);
    void ticket_try_delete(user_trade_ticket_blob_ptr_t order_ticket);

    // 拉取心跳数据
    void fetch_trade_order_heartbeat_data(
        google::protobuf::RepeatedPtrField<atframework::trade::DTradeOrderHeartbeatData>& heartbeat_data) const;
    // 竞拍单更新
    void receive_order_update_auction_meta(rpc::context& ctx, int64_t trade_order_ticket_id,
                                           const atframework::trade::DTradeOrderTicketMeta& meta);
    void receive_order_update_auction_detail(rpc::context& ctx, int64_t trade_order_ticket_id,
                                             const atframework::trade::DTradeOrderTicketDetail& detail_data);
    // 需要严格匹配
    void receive_order_update_meta(rpc::context& ctx, int64_t trade_order_ticket_id,
                                   const atframework::trade::DTradeOrderTicketMeta& meta, bool ignore_state = false);
    void receive_order_update_detail(rpc::context& ctx, int64_t trade_order_ticket_id,
                                     const atframework::trade::DTradeOrderTicketDetail& detail_data);
    void receive_order_update_event_log(rpc::context& ctx, user_trade_ticket_blob_ptr_t ticket_ptr,
                                        const atframework::trade::DTradeOrderTicketEventLog& event_data);
    void receive_order_update_event_logs(
        rpc::context& ctx, int64_t trade_order_ticket_id,
        const google::protobuf::RepeatedPtrField<atframework::trade::DTradeOrderTicketEventLog>& event_data);

    void ticket_not_found(rpc::context& ctx, int64_t trade_order_ticket_id);
    void ticket_clear_event_id(rpc::context& ctx, int64_t trade_order_ticket_id);
    // 返回是否存在该物品可领取
    bool fetch_ticket_item_by_confirmation_id(int64_t trade_confirmation_ticket_id, int32_t type_id, int32_t count,
                                              PROJECT_NAMESPACE_ID::DItemInstance& item,
                                              user_trade_ticket_blob_ptr_t* output_ticket = nullptr);
    // 领取该物品
    int32_t receive_ticket_item_by_confirmation_id(rpc::context& ctx, int64_t trade_confirmation_ticket_id,
                                                   int32_t type_id, int32_t count);

    int32_t vaild_sale_order_count(int32_t market_id) const;
    int32_t vaild_purchase_order_count(int32_t market_id) const;

    bool login_init_confirm_data_check() const { return login_init_confirm_data_check_; }

    void auto_remove_order(rpc::context& ctx);

    void check_auto_recover_bid(const user_trade_ticket_blob_ptr_t& ticket_ptr,
                                const atframework::trade::DTradeOrderTicketMeta& update_meta);

    void append_pending_set_ttl(const atframework::trade::DTradeOrderTicketMeta& meta_data);

    // 领取物品
    int32_t receive_confirmation_product(rpc::context& ctx,
                                         const atframework::trade::DTradeReceiveConfirmationProduct& data);

    static bool is_ticket_close(const user_trade_ticket_blob_t& ticket);
    static bool is_ticket_finish(const user_trade_ticket_blob_t& ticket);

   private:
    // 注册Blob数据
    void init_blob_order(const trade_order_publish_data& data);
    void init_blob_order(trade_order_publish_data&& data);

    // 仅数据更新 无逻辑判断
    void update_order(const atframework::trade::DTradeOrderTicketMeta& meta);
    void update_order_status(user_trade_ticket_blob_ptr_t ticket_ptr);
    const atframework::trade::DTradePendingConfirmation* fetch_confirmation_data_without_dirty(
        int64_t trade_confirmation_ticket_id);
    atframework::trade::DTradePendingConfirmation* fetch_confirmation_data(
        int64_t trade_confirmation_ticket_id, user_trade_ticket_blob_ptr_t* output_ticket = nullptr);

    // 删除ConfirmationBlob Blob
    void remove_order(int64_t trade_order_ticket_id, bool only_index = false);
    // 删除Blob
    void remove_blob_order(int64_t trade_order_ticket_id);

    void remove_order_map(int64_t trade_order_ticket_id);
    // 仅能由 receive_order_update 调用
    // 如果Pending EventId 与Meta一致 会同时更新Pending的EventId
    void receive_order_update_inner(rpc::context& ctx, int64_t trade_order_ticket_id,
                                    const atframework::trade::DTradeOrderTicketMeta& meta_data,
                                    bool ignore_state = false);
    void ticket_refund(rpc::context& ctx, user_trade_ticket_blob_ptr_t ticket_ptr);

    void init_order(int64_t trade_order_ticket_id, user_trade_ticket_blob_ptr_t ptr, bool remove_limit = false);
    // 收到结算单
    void receive_order_confirmation(rpc::context& ctx, user_trade_ticket_blob_ptr_t ticket_ptr,
                                    const atframework::trade::DTradeConfirmation& confirmation_data);
    void receive_order_refund(rpc::context& ctx, user_trade_ticket_blob_ptr_t ticket_ptr,
                              atframework::trade::DTradeTicketRefund& refund_data);
    // 全收集该结算单
    void receive_confirmation_item_over(rpc::context& ctx, int64_t trade_order_ticket_id, int64_t confirmation_id);
    void receive_confirmation_item_over(rpc::context& ctx, user_trade_ticket_blob_ptr_t ticket_ptr,
                                        int64_t confirmation_id);

    bool check_order_remove_on_market_statue_change(user_trade_ticket_blob_t& order);

    void mark_order_dirty_notify(int64_t trade_order_ticket_id);
    void mark_confirmation_dirty_notify(int64_t trade_confirmation_ticket_id);
    void mark_confirmation_full_dirty_notify(int64_t trade_order_ticket_id);

    user* const owner_;

    struct order_type_data {
      int32_t market_id_;
      ticket_type type_;
      ticket_type_status status_;
      int64_t map_ticket_key_;
    };

    // BLOB
    std::unordered_map<int64_t, util::memory::strong_rc_ptr<trade_order_publish_data>> blob_detail_data_;
    int32_t blob_data_version_;  // 仅用于检查是否保存失败

    // CONFIRMATION
    atfw::memory::stl::unordered_map<int64_t, order_type_data> order_type_;  // <ticket_id, data>
    std::unordered_map<int64_t, std::set<int64_t>> auction_order_map_;       // <auction, <bids>>
    std::map<int32_t, trade_market_order_data> trade_order_;                 // <market_id, data>
    std::unordered_map<int64_t, int64_t>
        confirmation_ticket_id_index_;                     // confirmation_id, order_ticket_id 待领取完成的confirmation
    std::unordered_set<int64_t> merged_confirmation_key_;  // 以合入 删除blob时才能删
    int32_t confirmation_data_version_;                    // 仅用于检查是否保存失败

    std::set<int64_t> dirty_order_index_;
    std::set<int64_t> dirty_confirmation_index_;
    std::set<int64_t> dirty_confirmation_full_index_;

    bool login_init_confirm_data_check_;
    std::vector<std::pair<int32_t, int64_t>> pending_set_ttl_;
  };

 public:
  explicit user_trade_manager(user& owner);
  ~user_trade_manager();

  EXPLICIT_NODISCARD_ATTR rpc::result_code_type create_init(rpc::context& ctx);
  void login_init(rpc::context& ctx);
  void refresh_feature_limit(rpc::context& ctx);
  void refresh_feature_limit_second(rpc::context& ctx);

  void init_from_table_data(rpc::context& ctx, const PROJECT_NAMESPACE_ID::table_user& user_table);
  // 需要更新data_version
  int dump(rpc::context& ctx, PROJECT_NAMESPACE_ID::table_user& user, bool trade_blob_only = false);
  void fetch_logic_data(rpc::context& ctx, atframework::trade::DUserTradeMarketLogic& data);
  void on_saved(rpc::context& ctx);

  bool is_dirty() const;
  void clear_dirty();

 public:
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_product_price_basic_info(
      rpc::context& ctx, const atframework::trade::CSTradeProductPriceBasicInfoReq& req,
      atframework::trade::SCTradeProductPriceBasicInfoRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_product_price_info(
      rpc::context& ctx, const atframework::trade::CSTradeProductPriceInfoReq& req,
      atframework::trade::SCTradeProductPriceInfoRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_product_percentage_info(
      rpc::context& ctx, const atframework::trade::CSTradeProductPermilleInfoReq& req,
      atframework::trade::SCTradeProductPermilleInfoRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_purchase_order_publish(
      rpc::context& ctx, const atframework::trade::CSTradePurchaseOrderPublishReq& req,
      atframework::trade::SCTradePurchaseOrderPublishRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_sales_order_publish(
      rpc::context& ctx, const atframework::trade::CSTradeSalesOrderPublishReq& req,
      atframework::trade::SCTradeSalesOrderPublishRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_order_cancel(rpc::context& ctx,
                                                                   const atframework::trade::CSTradeOrderCancelReq& req,
                                                                   atframework::trade::SCTradeOrderCancelRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_order_delete(rpc::context& ctx,
                                                                   const atframework::trade::CSTradeOrderDeleteReq& req,
                                                                   atframework::trade::SCTradeOrderDeleteRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_order_history(
      rpc::context& ctx, const atframework::trade::CSTradeOrderHistoryReq& req,
      atframework::trade::SCTradeOrderHistoryRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_receive_confirmation_product(
      rpc::context& ctx, const atframework::trade::CSTradeReceiveConfirmationProductReq& req,
      atframework::trade::SCTradeReceiveConfirmationProductRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_bid_order_publish(
      rpc::context& ctx, const atframework::trade::CSTradeBidOrderPublishReq& req,
      atframework::trade::SCTradeBidOrderPublishRsp& rsp, bool recover = false);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_auction_order_publish(
      rpc::context& ctx, const atframework::trade::CSTradeAuctionOrderPublishReq& req,
      atframework::trade::SCTradeAuctionOrderPublishRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_auction_fetch_order_info(
      rpc::context& ctx, const atframework::trade::CSTradeAuctionFetchOrderInfoReq& req,
      atframework::trade::SCTradeAuctionFetchOrderInfoRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_auction_index(rpc::context& ctx,
                                                                    atframework::trade::CSTradeAuctionIndexReq& req,
                                                                    atframework::trade::SCTradeAuctionIndexRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_auction_recommend_order_ticket(
      rpc::context& ctx, const atframework::trade::CSTradeAuctionRecommendOrderTicketReq& req,
      atframework::trade::SCTradeAuctionRecommendOrderTicketRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_product_recommend_order_ticket(
      rpc::context& ctx, const atframework::trade::CSTradeProductRecommendOrderTicketReq& req,
      atframework::trade::SCTradeProductRecommendOrderTicketRsp& rsp);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_product_search_order_ticket(
      rpc::context& ctx, const atframework::trade::CSTradeProductSearchOrderTicketReq& req,
      atframework::trade::SCTradeProductSearchOrderTicketRsp& rsp);

 public:
  void notify_order_status_update(rpc::context& ctx, const atframework::trade::user_trade_order_update& data,
                                  bool async_job);
  void on_login_init_confirm_data_check(rpc::context& ctx);
  bool is_trade_op_lock();
  void inc_trade_op_lock_cnt();
  static void clear_client_meta_data(user* owner, atframework::trade::DTradeOrderTicketMeta& meta);
  void unlock_trade_auction_privilege(rpc::context& ctx);
  void lock_trade_auction_privilege();
  bool is_trade_auction_privilege_unlock(rpc::context& ctx);
  static int32_t get_area_code() { return 0; }

  // 返回可下单数 小于0则无限制
  int32_t sale_order_vaild_amount();
  int32_t purchase_order_vaild_amount();

  // 批量购买接口
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_purchase_order_publish_batch(
      rpc::context& ctx,
      const google::protobuf::RepeatedPtrField<atframework::trade::DTradePurchaseOrder>& input_purchase_orders,
      std::unordered_map<int32_t, int32_t>& out_failed_order_statistics, std::chrono::system_clock::duration timeout);

 private:
  // 单独保存交易行数据到DB
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type save_trade_to_db(rpc::context& ctx);
  // 保存整体数据到DB
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type save_player_to_db(rpc::context& ctx);

  // 等待订单结束
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_await_order_finish(
      rpc::context& ctx, const util::memory::strong_rc_ptr<std::vector<int64_t>>& trade_order_ticket_ids,
      std::chrono::system_clock::duration timeout);
  // 批量购买
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type trade_batch_purchase(
      rpc::context& ctx,
      util::memory::strong_rc_ptr<google::protobuf::RepeatedPtrField<atframework::trade::DTradePurchaseOrder>>
          purchase_orders,
      util::memory::strong_rc_ptr<std::unordered_map<int32_t, int32_t>> failed_order_statistics,
      std::chrono::system_clock::duration timeout);

  // 订单发布更新本地缓存
  user_trade_ticket_blob_ptr_t publish_order_update_cache(rpc::context& ctx,
                                                          trade_order_publish_data&& trade_ticket_detail);
  // 定期检查数据一致性 防止通知失败
  void trigger_ticket_heartbeat(rpc::context& ctx);
  // 快速发起心跳 修复错误
  void mark_heartbeat_retry(int64_t trade_order_ticket_id = 0);
  // 慢速发起心跳 修复错误
  void mark_heartbeat_retry_slow(int64_t trade_order_ticket_id);

  void fill_publish_data(
      trade_order_publish_data& data, const std::string& bill_no,
      google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>&& origin_cost_item,
      const PROJECT_NAMESPACE_ID::DItemInstance& publish_cost_item,
      const PROJECT_NAMESPACE_ID::DItemInstance& cost_item,
      const atframework::trade::DTradeMarketProductKey& product_key,
      const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasicOffset>& auto_receive);
  void fill_publish_data(trade_order_publish_data& data, const std::string& bill_no,
                         google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>&& origin_cost_item,
                         const PROJECT_NAMESPACE_ID::DItemInstance& publish_cost_item,
                         const PROJECT_NAMESPACE_ID::DItemInstance& cost_item,
                         const atframework::trade::DTradeMarketProductKey& product_key);
  void auto_remove_order(rpc::context& ctx);

  EXPLICIT_NODISCARD_ATTR rpc::result_code_type auto_bid_ticket(rpc::context& ctx);

  // 检查订单冻结物品是否足够；返回可直接执行扣减的请求
  item_operation_checked_sub_request has_order_item(rpc::context& ctx, const trade_order_publish_data& data);
  int32_t sub_order_item(rpc::context& ctx, item_operation_checked_sub_request&& checked);

  // 按 DItemBasic（含位置）取出完整的道具实例
  int32_t get_item_data_from_basic(rpc::context& ctx,
                                   const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemBasic>& basics,
                                   google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance>& out);

  void fill_client_profile(atframework::trade::DTradeClientProfile& out);

  int32_t check_order_publish(const atframework::trade::DTradeMarketProductKey& trade_product_key, int32_t price,
                              const PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity& commodity_row);

  void mark_logic_dirty_notify();

  void random_seed();

  void search_rule_log(rpc::context& ctx, const atframework::trade::DTradeOrderTicketSearchRule& search_rule);
  void search_rule_log(rpc::context& ctx, const atframework::trade::CSTradeProductSearchOrderTicketReq& search_rule);

  int32_t is_real_people(rpc::context& ctx);

 private:
  // Order Svr
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type cancel_order(
      rpc::context& ctx, const atframework::trade::DTradeOrderTicketMeta& order_meta, int32_t& result_code,
      bool auction_no_bidder = true);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type publish_sales_order(
      rpc::context& ctx, const atframework::trade::DTradeOrderTicketMeta& order_meta, int32_t& result_code);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type publish_purchase_order(
      rpc::context& ctx, const atframework::trade::DTradeOrderTicketMeta& order_meta, int32_t& result_code);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type publish_auction_order(
      rpc::context& ctx, const atframework::trade::DTradeOrderTicketMeta& order_meta, int32_t& result_code);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type publish_bid_order(
      rpc::context& ctx, const atframework::trade::DTradeOrderTicketMeta& order_meta,
      atframework::trade::DTradeOrderTicketMeta& meta, int32_t& result_code);
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type update_order_heartbeat(
      rpc::context& ctx,
      const google::protobuf::RepeatedPtrField<atframework::trade::DTradeOrderHeartbeatData>& heartbeat_data);
  // MatchMaking Svr
  EXPLICIT_NODISCARD_ATTR rpc::result_code_type publish_fixed_purchase_order(
      rpc::context& ctx, const atframework::trade::DTradeOrderTicketMeta& meta_data, bool is_fixed,
      int32_t& result_code, atframework::trade::DTradeOrderMatchMakingBasicInfo& matchmaking_info);

  bool is_heartbeat_task_running() const noexcept;

  static bool is_auction_sales(user* owner, const atframework::trade::DTradeAuctionMeta& meta);
  static bool is_auction_purchase(user* owner, const atframework::trade::DTradeAuctionMeta& meta);
  static bool is_auction_purchase(user* owner, const atframework::trade::DTradeAuctionMeta& meta,
                                  int64_t trade_bid_ticket_id);
  static void clear_publish_order_data(trade_order_publish_data& trade_ticket_detail);
  static bool search_rule_has_bound(const atframework::trade::DTradeOrderTicketSearchRule& search_rule);
  static bool search_rule_has_bound(const atframework::trade::DTradeIndexSearchBound& search_rule);

 private:
  user_trade_manager_data_cache blob_data_cache_;
  time_t next_ticket_heartbeat_time_;
  time_t next_ticket_slow_heartbeat_time_;

  mutable task_type_trait::task_type heartbeat_task_;
  google::protobuf::RepeatedPtrField<atframework::trade::user_trade_order_update_pending> pending_order_status_update_;
  std::vector<util::memory::strong_rc_ptr<trade_order_publish_data>> pending_auto_bid_ticket_;

  std::set<int64_t> pending_heartbeat_ticket_;
  std::set<int64_t> pending_heartbeat_ticket_slow_;
  time_t next_close_order_auto_removable_timestamp_;

  task_type_trait::task_type io_task_;
  bool trade_save_to_db_dirty_;

  time_t last_time_clear_op_lock_count_;
  int32_t op_lock_count_;
  time_t op_lock_endtime_;
  std::chrono::system_clock::time_point unlock_trade_auction_privilege_timestamp_;

  user* const owner_;
  bool is_dirty_;
  bool is_logic_dirty_;

  uint64_t random_seed_;

  // HPA matchmaking sharding
 public:
  static absl::flat_hash_map<atframework::trade::DTradeMarketProductKey, int64_t,
                             atframework::trade_api::product_key_hash_type,
                             atframework::trade_api::product_key_equal_type>
      metrics_product_sales_order_count_map_;
  static util::lock::spin_rw_lock metrics_product_sales_order_count_lock_;
  static std::pair<bool, int32_t> is_quick_pruchase_order_sharding(
      atframework::trade::DTradeMarketProductKey product_key);
};
