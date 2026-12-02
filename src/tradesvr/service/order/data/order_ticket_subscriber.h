// Copyright 2026 atframework
// Created by owent on 2026-11-30

#pragma once

#include <config/compile_optimize.h>

#include <design_pattern/nomovable.h>
#include <design_pattern/noncopyable.h>

#include <config/server_frame_build_feature.h>

#include "data/order_ticket_wal_handle.h"

namespace PROJECT_NAMESPACE_ID {
class DUserIDKey;
};  // namespace PROJECT_NAMESPACE_ID

class order_ticket;

class order_ticket_subscriber {
 public:
  using ptr_type = order_ticket_wal_publisher_log_operator::strong_ptr<order_ticket_subscriber>;

 private:
  struct order_ticket_subscriber_ctor_helper_type {};
  order_ticket_subscriber();

  ATFW_UTIL_DESIGN_PATTERN_NOCOPYABLE(order_ticket_subscriber)
  ATFW_UTIL_DESIGN_PATTERN_NOMOVABLE(order_ticket_subscriber)

 public:
  order_ticket_subscriber(order_ticket& owner, order_ticket_subscriber_ctor_helper_type&);
  ~order_ticket_subscriber();

  static ptr_type create(order_ticket& owner, const PROJECT_NAMESPACE_ID::DUserIDKey& k,
                         const order_ticket_wal_publisher_context& ctx,
                         atfw::util::distributed_system::wal_time_point now, int64_t confirmed_event_id,
                         uint64_t server_inst_id);

  void update_heartbeat(uint64_t server_inst_id);

  ATFW_UTIL_FORCEINLINE uint64_t get_server_instance_id() const noexcept { return server_inst_id_; }

  ATFW_UTIL_FORCEINLINE order_ticket* get_owner() noexcept { return owner_; }
  ATFW_UTIL_FORCEINLINE const order_ticket* get_owner() const noexcept { return owner_; }

  ATFW_UTIL_FORCEINLINE PROJECT_NAMESPACE_ID::DUserIDKey& get_key() noexcept { return user_key_; }
  ATFW_UTIL_FORCEINLINE const PROJECT_NAMESPACE_ID::DUserIDKey& get_key() const noexcept { return user_key_; }

 private:
  order_ticket* owner_;

  uint64_t server_inst_id_;
  PROJECT_NAMESPACE_ID::DUserIDKey user_key_;
};
