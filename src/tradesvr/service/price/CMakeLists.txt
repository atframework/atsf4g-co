# Copyright 2026 atframework
# Licensed under the Apache License, Version 2.0 (the "License");

project_service_declare_instance(
  "tradesvr-price"
  "${CMAKE_CURRENT_LIST_DIR}"
  INCLUDE_DIR
  "${TRADE_SERVICE_INCLUDE_DIR}"
  HEADERS
  "logic/global_price_manager.h"
  SOURCES
  "logic/global_price_manager.cpp"
  MAIN_SOURCES
  "${CMAKE_CURRENT_LIST_DIR}/app/trade_price_main.cpp"
  RESOURCE_DIRECTORIES
  "tradesvr-price/log"
  USE_SERVICE_SDK
  "trade-sdk-price"
  "trade-sdk-index"
  "trade-sdk-order"
  USE_SERVICE_PROTOCOL
  "trade-protocol-price-config"
  GENERATED_FLOW_NAMES
  "atframework.trade.TradePriceService")
