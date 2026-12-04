// Copyright 2026 atframework
// Created by owent on 2026-11-30

#include "data/order_ticket_subscriber.h"

#include <log/log_wrapper.h>

#include <utility/protobuf_mini_dumper.h>

#include "data/order_ticket.h"

order_ticket_subscriber::order_ticket_subscriber() : owner_(nullptr), server_inst_id_(0) {}

order_ticket_subscriber::order_ticket_subscriber(order_ticket& owner, order_ticket_subscriber_ctor_helper_type&)
    : owner_(&owner), server_inst_id_(0) {}

order_ticket_subscriber::~order_ticket_subscriber() {
  FWLOGDEBUG("subscriber {}:{}({}) destroyed", get_key().user_id(), get_key().zone_id(),
             reinterpret_cast<const void*>(this));
}

order_ticket_subscriber::ptr_type order_ticket_subscriber::create(order_ticket& owner,
                                                                  const PROJECT_NAMESPACE_ID::DUserIDKey& k,
                                                                  const order_ticket_wal_publisher_context& ctx,
                                                                  atfw::util::distributed_system::wal_time_point now,
                                                                  int64_t confirmed_event_id, uint64_t server_inst_id) {
  order_ticket_subscriber_ctor_helper_type helper;
  ptr_type ret = order_ticket_wal_publisher_log_operator::make_strong<order_ticket_subscriber>(owner, helper);
  if (!ret) {
    return ret;
  }

  protobuf_copy_message(ret->user_key_, k);
  ret->update_heartbeat(server_inst_id);

  owner.get_wal_publisher().create_subscriber(k, now, confirmed_event_id, ctx, ret);
  return ret;
}

void order_ticket_subscriber::update_heartbeat(uint64_t server_inst_id) { server_inst_id_ = server_inst_id; }
