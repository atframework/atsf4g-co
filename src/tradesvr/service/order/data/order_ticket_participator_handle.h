// Copyright 2026 atframework
// Created by owent on 2026-11-30

#pragma once

#include <transaction_participator_handle.h>

#include <memory/rc_ptr.h>
#include <memory>

using order_transaction_participator_handle = atframework::distributed_system::transaction_participator_handle;
class order_ticket;

atfw::util::memory::strong_rc_ptr<order_transaction_participator_handle> create_transaction_handle(order_ticket&);
