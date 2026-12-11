# Copyright 2026 atframework
# Licensed under the Apache License, Version 2.0 (the "License");

project_service_declare_instance(
  "tradesvr-index"
  "${CMAKE_CURRENT_LIST_DIR}"
  INCLUDE_DIR
  "${TRADE_SERVICE_INCLUDE_DIR}"
  HEADERS
  "data/index_algorithm.h"
  "data/product_distribution.h"
  "data/product_histogram.h"
  "data/product_price_pool.h"
  "logic/global_index_manager.h"
  "logic/action/trade_index_action_log.h"
  SOURCES
  "data/product_distribution.cpp"
  "data/product_histogram.cpp"
  "data/product_price_pool.cpp"
  "logic/global_index_manager.cpp"
  MAIN_SOURCES
  "${CMAKE_CURRENT_LIST_DIR}/app/trade_index_main.cpp"
  RESOURCE_DIRECTORIES
  "tradesvr-index/log"
  USE_SERVICE_SDK
  "trade-sdk-index"
  "trade-sdk-order"
  USE_SERVICE_PROTOCOL
  "trade-protocol-index-config"
  GENERATED_FLOW_NAMES
  "atframework.trade.TradeIndexService")
