# Copyright 2026 atframework
# Licensed under the Apache License, Version 2.0 (the "License");

project_service_declare_instance(
  "tradesvr-matchmaking"
  "${CMAKE_CURRENT_LIST_DIR}"
  INCLUDE_DIR
  "${TRADE_SERVICE_INCLUDE_DIR}"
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
