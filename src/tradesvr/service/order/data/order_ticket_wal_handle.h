// Copyright 2026 atframework
// Created by owent on 2026-11-30

#pragma once

#include <config/compile_optimize.h>

#include <distributed_system/wal_publisher.h>

#include <data/user_key_hash_helper.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/com.struct.trade.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <memory/object_allocator.h>

#include <config/server_frame_build_feature.h>

#include <cstdint>
#include <functional>

namespace PROJECT_NAMESPACE_ID {
class DUserIDKey;
class SSTradeOrderTicketEventSync;
};  // namespace PROJECT_NAMESPACE_ID

class order_ticket;
class order_ticket_subscriber;

namespace atframework {
namespace trade {
class table_trade_order_ticket_detail_mutable_blob_data;
};  // namespace trade
}  // namespace atframework

namespace rpc {
class context;
}

class order_ticket_storege_type {
 public:
  ATFW_UTIL_FORCEINLINE explicit order_ticket_storege_type(
      const atfw::trade::table_trade_order_ticket_detail_mutable_blob_data& detail)
      : const_data(&detail), is_const(true) {}
  ATFW_UTIL_FORCEINLINE explicit order_ticket_storege_type(
      atfw::trade::table_trade_order_ticket_detail_mutable_blob_data& detail)
      : mutable_data(&detail), is_const(false) {}

  ATFW_UTIL_FORCEINLINE const atfw::trade::table_trade_order_ticket_detail_mutable_blob_data* get_const()
      const noexcept {
    if (!is_const) {
      return mutable_data;
    }

    return const_data;
  }

  ATFW_UTIL_FORCEINLINE atfw::trade::table_trade_order_ticket_detail_mutable_blob_data* get_mutable() noexcept {
    if (is_const) {
      return nullptr;
    }

    return mutable_data;
  }

 private:
  union {
    atfw::trade::table_trade_order_ticket_detail_mutable_blob_data* mutable_data;
    const atfw::trade::table_trade_order_ticket_detail_mutable_blob_data* const_data;
  };
  bool is_const;
};

struct order_ticket_wal_publisher_context {
  std::reference_wrapper<rpc::context> context;
  std::reference_wrapper<int32_t> result_code;
  uint64_t operator_server_id;
  PROJECT_NAMESPACE_ID::DUserIDKey operator_user_key;

  explicit order_ticket_wal_publisher_context(rpc::context& ctx, int32_t& output_result, uint64_t source_server_id,
                                              const PROJECT_NAMESPACE_ID::DUserIDKey* operator_user);
};

struct order_ticket_wal_publisher_log_action_getter {
  atfw::trade::DTradeOrderTicketEventLog::EventCase operator()(const atfw::trade::DTradeOrderTicketEventLog&) noexcept;
};

struct order_ticket_wal_subscriber_private_data {
  atfw::util::memory::strong_rc_ptr<order_ticket_subscriber> data;

  ATFW_UTIL_FORCEINLINE explicit order_ticket_wal_subscriber_private_data(
      const atfw::util::memory::strong_rc_ptr<order_ticket_subscriber>& input)
      : data(input) {}
};

struct order_ticket_log_action_hash_type {
  ATFW_UTIL_FORCEINLINE size_t operator()(const atfw::trade::DTradeOrderTicketEventLog::EventCase& key) const noexcept {
    return std::hash<int>()(key);
  }
};

struct order_ticket_log_action_equal_type {
  ATFW_UTIL_FORCEINLINE bool operator()(const atfw::trade::DTradeOrderTicketEventLog::EventCase& l,
                                        const atfw::trade::DTradeOrderTicketEventLog::EventCase& r) const noexcept {
    return l == r;
  }
};

struct order_ticket_wal_publisher_log_operator
    : public atfw::util::distributed_system::wal_log_operator<
          int64_t, atfw::trade::DTradeOrderTicketEventLog, order_ticket_wal_publisher_log_action_getter, std::less<>,
          order_ticket_log_action_hash_type, order_ticket_log_action_equal_type,
          atfw::memory::stl::allocator<atfw::trade::DTradeOrderTicketEventLog>,
          atfw::util::distributed_system::wal_mt_mode::kSingleThread> {};

struct order_ticket_wal_subscriber_type
    : public atfw::util::distributed_system::wal_subscriber<
          order_ticket_wal_subscriber_private_data, PROJECT_NAMESPACE_ID::DUserIDKey, user_key_hash_t, user_key_equal_t,
          atfw::memory::stl::allocator<PROJECT_NAMESPACE_ID::DUserIDKey>,
          atfw::util::distributed_system::wal_mt_mode::kSingleThread> {};

using order_ticket_wal_publisher_type =
    atfw::util::distributed_system::wal_publisher<order_ticket_storege_type, order_ticket_wal_publisher_log_operator,
                                                  order_ticket_wal_publisher_context, order_ticket*,
                                                  order_ticket_wal_subscriber_type>;

order_ticket_wal_publisher_log_operator::strong_ptr<order_ticket_wal_publisher_type> create_order_ticket_publisher(
    order_ticket&);

int32_t send_order_ticket_event_to_lobby(rpc::context& ctx, uint64_t server_id,
                                         PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync& message);
