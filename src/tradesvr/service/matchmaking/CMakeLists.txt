# Copyright 2026 atframework
# Licensed under the Apache License, Version 2.0 (the "License");

project_service_declare_instance(
  "tradesvr-matchmaking"
  "${CMAKE_CURRENT_LIST_DIR}"
  INCLUDE_DIR
  "${TRADE_SERVICE_INCLUDE_DIR}"
  HEADERS
  "data/gm_recycle_product.h"
  "data/matchmaking_orders.h"
  "data/order_batch.h"
  "data/order_transaction_client_handle.h"
  "logic/global_matchmaking_manager.h"
  SOURCES
  "data/gm_recycle_product.cpp"
  "data/matchmaking_orders.cpp"
  "data/order_batch.cpp"
  "data/order_transaction_client_handle.cpp"
  "logic/global_matchmaking_manager.cpp"
  MAIN_SOURCES
  "${CMAKE_CURRENT_LIST_DIR}/app/trade_matchmaking_main.cpp"
  RESOURCE_DIRECTORIES
  "tradesvr-matchmaking/log"
  USE_SERVICE_SDK
  "trade-sdk-matchmaking"
  "trade-sdk-index"
  "trade-sdk-order"
  USE_SERVICE_PROTOCOL
  "trade-protocol-matchmaking-config"
  GENERATED_FLOW_NAMES
  "atframework.trade.TradeMatchMakingService")

if(PROJECT_ENABLE_UNITTEST AND PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS)
  project_add_rpc_unit_test(
    TARGET
    ${PROJECT_NAME}-trade-matchmaking-unit-test
    COMPONENT
    trade-matchmaking
    CATEGORY
    service
    SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/test/trade_matchmaking_test.cpp"
    LINK_LIBRARIES
    service::tradesvr-matchmaking::private
    FEATURES
    DB
    RESOURCE
    SS
    LABELS
    fast
    TIMEOUT
    150)
endif()
