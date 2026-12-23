// Copyright 2026 atframework

#pragma once

#include <absl/container/btree_map.h>
#include <atframe/etcdcli/etcd_discovery.h>
#include <design_pattern/singleton.h>
#include <time/jiffies_timer.h>

#include <list>
#include <memory>
#include <unordered_map>
#include <utility>

#include "data/gm_recycle_product.h"
#include "data/order_batch.h"

class global_matchmaking_manager : public atfw::util::design_pattern::singleton<global_matchmaking_manager> {
 public:
  using publish_request = atfw::trade::SSMatchMakingPublishFixedPurchaseOrderReq;
  using publish_response = atfw::trade::SSMatchMakingPublishFixedPurchaseOrderRsp;
  using preorder_request = atfw::trade::SSMatchMakingNotifyProductReplicatedProcessReq;

  int init();
  void ready();
  void tick();
  void reload();
  void stop();
  bool is_stopped() const;
  bool is_ready() const;

  rpc::result_code_type matchmaking_for_publish_purchase_order(rpc::context& ctx, const publish_request& request,
                                                               publish_response& response);
  rpc::result_code_type gm_do_on_off_recycle_product(rpc::context& ctx,
                                                     const atfw::trade::SSMatchMakingDoOnOffRecycleProductReq& request);
  rpc::result_code_type matchmaking_main_notify_replicated(rpc::context& ctx, const preorder_request& request);

 private:
#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
  friend struct global_matchmaking_manager_test_accessor;
#endif

  using time_point = trade_matchmaking::time_point;
  using product_key = trade_matchmaking::product_key;
  struct quick_purchase {
    trade_matchmaking::order_meta order;
    publish_response result;
    bool done = false;
    bool decision_unknown = false;
  };
  using quick_batch = std::unordered_map<int64_t, std::shared_ptr<quick_purchase>>;

  struct product_matchmaking_data;
  using product_pointer = std::shared_ptr<product_matchmaking_data>;
  using product_timers = atfw::util::time::jiffies_timer<>;
  using product_queue = std::list<product_pointer>;

  struct product_matchmaking_data {
    product_matchmaking_data(product_key product, product_queue& ready_products)
        : key(std::move(product)), ready_position(ready_products.end()) {}
    bool is_no_sales_cached(int64_t budget, time_point now) const;
    void record_no_sales(int64_t budget, time_point now, time_point until);
    void clear_expired_no_sales(time_point now);

    product_key key;
    uint64_t main_node_id = 0;
    uint64_t owner_task_id = 0;
    product_timers::timer_wptr_t timer;
    product_queue::iterator ready_position;
    time_point timer_deadline;
    time_point recycle_ready_time;
    std::shared_ptr<trade_matchmaking::gm_recycle_product> recycle;
    quick_batch pending;
    quick_batch running;
    // 高预算查空也覆盖低预算。按总预算升序排列时，过期时间严格递减。
    absl::btree_map<int64_t, time_point> no_sales_until;
    bool seen_in_config = false;
  };
  using product_map = std::unordered_map<product_key, product_pointer, atfw::trade_api::product_key_hash_type,
                                         atfw::trade_api::product_key_equal_type>;

  product_pointer get_product_matchmaking_data(const product_key& key) const;
  bool is_current_main(const product_matchmaking_data& product) const;

  rpc::result_code_type matchmaking_orders_transaction(rpc::context& ctx, product_matchmaking_data& product,
                                                       const trade_matchmaking::matches& matched,
                                                       uint64_t preorder_main, time_point fetch_deadline, bool& traded);
  rpc::result_code_type submit_order_transaction(rpc::context& ctx, const trade_matchmaking::matched_order& match,
                                                 const trade_matchmaking::order_details& details, int32_t currency,
                                                 time_point fetch_deadline, bool& decision_unknown);

  rpc::result_code_type quick_purchase_start_matchmaking_task(rpc::context& ctx, product_matchmaking_data& product,
                                                              const std::shared_ptr<quick_purchase>& item);
  rpc::result_code_type quick_purchase_matchmaking_internal(rpc::context& ctx, product_matchmaking_data& product);

  void preorder_add_product_timers_by_cfg();
  void init_product_matchmaking_data(const product_key& key, uint64_t local, time_point now);
  void remove_product_not_main_node_old_recycle_and_timer(product_matchmaking_data& product);
  void preorder_tick_for_timer(time_point now);
  void preorder_process_product_timer_for_main_node(const product_pointer& product, bool traded);
  bool preorder_has_product_timer(const product_matchmaking_data& product) const;
  void preorder_insert_product_timer(const product_pointer& product, time_point time);
  void preorder_enqueue_product(const product_pointer& product);
  void preorder_remove_product_timer(product_matchmaking_data& product);
  void preorder_check_product_timer_lost(time_point now, bool recover);

  rpc::result_code_type preorder_matchmaking_for_single_product(rpc::context& ctx, product_matchmaking_data& product,
                                                                const preorder_request& request, bool& traded);
  rpc::result_code_type preorder_matchmaking_for_sales_purchase_orders(
      rpc::context& ctx, product_matchmaking_data& product, const preorder_request& request,
      const trade_matchmaking::order_page& sales_page, const trade_matchmaking::order_page& purchase_page,
      bool& traded);
  rpc::result_code_type preorder_matchmaking_for_recycle_sales_orders(rpc::context& ctx,
                                                                      product_matchmaking_data& product,
                                                                      trade_matchmaking::orders& sales, bool& traded);
  rpc::result_code_type preorder_recycle_sales_order_transaction(rpc::context& ctx, product_matchmaking_data& product,
                                                                 const trade_matchmaking::order_batch& sales,
                                                                 bool& traded);

  trade_matchmaking::transaction_client transaction_client_;
  product_map products_;
  product_timers timers_;
  product_queue ready_products_;
  atfw::atapp::etcd_discovery_set::ptr_t matchmaking_nodes_;
  int64_t discovery_version_ = 0;
  time_point ready_time_;
  time_point next_distribution_check_;
  time_point next_timer_check_;
  time_point last_preorder_time_;
  size_t running_tasks_ = 0;
  size_t running_preorders_ = 0;
  size_t running_transactions_ = 0;
  bool ready_ = false;
  bool stopping_ = false;
};
