# Copyright 2026 atframework
# Licensed under the Apache License, Version 2.0 (the "License");

if(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS)
  project_service_get_target_root_dir(service::tradesvr-order::private TRADE_ORDER_ROOT_DIR)
  project_add_rpc_unit_test(
    TARGET
    ${PROJECT_NAME}-trade-order-recovery-unit-test
    COMPONENT
    trade-order
    CATEGORY
    service
    SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/trade_order_slot_recovery_test.cpp"
    "${TRADE_ORDER_ROOT_DIR}/app/handle_ss_rpc_tradeorderservice.atfw.gen.cpp"
    LINK_LIBRARIES
    service::tradesvr-order::private
    FEATURES
    DB
    RESOURCE
    SS
    LABELS
    fast
    TIMEOUT
    120)

  project_add_rpc_unit_test(
    TARGET
    ${PROJECT_NAME}-trade-sdk-unit-test
    COMPONENT
    trade
    CATEGORY
    sdk
    SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/trade_test_batch_rpc.cpp"
    LINK_LIBRARIES
    sdk::trade-sdk-order
    sdk::trade-sdk-search
    FEATURES
    SS
    LABELS
    fast
    TIMEOUT
    60)

  project_add_rpc_unit_test(
    TARGET
    ${PROJECT_NAME}-trade-search-action-unit-test
    COMPONENT
    trade-search
    CATEGORY
    service
    SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/trade_search_action_test.cpp"
    LINK_LIBRARIES
    service::tradesvr-search::private
    FEATURES
    SS
    LABELS
    fast
    TIMEOUT
    45)
endif()

project_add_normal_unit_test(
  TARGET
  ${PROJECT_NAME}-trade-order-statistics-unit-test
  COMPONENT
  trade-order
  SOURCES
  "${CMAKE_CURRENT_LIST_DIR}/trade_order_onsale_statistics_test.cpp"
  LINK_LIBRARIES
  service::tradesvr-order::private
  LABELS
  fast)
