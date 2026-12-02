// Copyright 2026 atframework
// Created by owent on 2026-11-30

#pragma once

#include "logic/global_order_manager.h"

class internal_algorithm_for_order_ticket_price;
class internal_algorithm_for_order_ticket_recommend_score;

class internal_algorithm_for_order_ticket_common {
 private:
  friend class global_order_manager;
  friend class internal_algorithm_for_order_ticket_price;
  friend class internal_algorithm_for_order_ticket_recommend_score;
};
