# Copyright 2026 atframework
# Licensed under the Apache License, Version 2.0 (the "License");

project_service_declare_instance(
  "tradesvr-search"
  "${CMAKE_CURRENT_LIST_DIR}"
  INCLUDE_DIR
  "${TRADE_SERVICE_INCLUDE_DIR}"
  HEADERS
  "logic/global_search_cache_manager.h"
  "logic/action/trade_search_action_log.h"
  SOURCES
  "logic/global_search_cache_manager.cpp"
  MAIN_SOURCES
  "${CMAKE_CURRENT_LIST_DIR}/app/trade_search_main.cpp"
  RESOURCE_DIRECTORIES
  "tradesvr-search/log"
  USE_SERVICE_SDK
  "trade-sdk-search"
  "trade-sdk-index"
  "trade-sdk-order"
  USE_SERVICE_PROTOCOL
  "trade-protocol-search-config"
  GENERATED_FLOW_NAMES
  "atframework.trade.TradeSearchService")
