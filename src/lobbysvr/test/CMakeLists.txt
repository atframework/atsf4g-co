# Copyright 2026 atframework
# Licensed under the Apache License, Version 2.0 (the "License");

# ============ Lobbysvr service unit tests (rpc-unit-test based) ============

# Case sources link service::lobbysvr::private; the service include directory, SDK/protocol dependencies and the
# generated-flow build order propagate from it. The cases call
# handle::lobbysvrclientservice::register_handles_for_lobbysvrclientservice() directly, and the registration TU belongs
# to the service executable, so this target compiles that one generated file itself.
project_service_get_target_root_dir(service::lobbysvr::private LOBBYSVR_ROOT_DIR)

project_add_rpc_unit_test(
  TARGET
  ${PROJECT_NAME}-lobbysvr-unit-test
  COMPONENT
  lobbysvr
  CATEGORY
  service
  SOURCES
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_chat_manager.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_matching_manager.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_trade.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_team_manager.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_team_cache.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_team_admission.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_team_kick.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_team_lifecycle.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_team_cs.cpp"
  "${LOBBYSVR_ROOT_DIR}/app/handle_cs_rpc_lobbysvrclientservice.atfw.gen.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_team_robust.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_team_dirty.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_team_matching_sync.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_team_contract.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_async_jobs_db_contract.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_mail_manager.cpp"
  LINK_LIBRARIES
  service::lobbysvr::private
  FEATURES
  SS
  CS
  DB
  ROUTER
  LABELS
  fast
  TIMEOUT
  180)

# Ensure the excel resource pipeline (dtmq_channel_type.bytes etc.) is built so the runtime excel bindir resolves
# populated tables.
add_dependencies(${PROJECT_NAME}-lobbysvr-unit-test resource-config)
project_pch_tool_set_precompile_headers(${PROJECT_NAME}-lobbysvr-unit-test REUSE_FROM_TARGET lobbysvr-private)

# Friend API tests also exercise the management service through its generated RPC handlers.
project_service_get_target_root_dir(service::friendsvr-management::private FRIEND_MANAGEMENT_ROOT_DIR)
project_add_rpc_unit_test(
  TARGET
  ${PROJECT_NAME}-lobbysvr-friend-unit-test
  COMPONENT
  lobbysvr-friend
  CATEGORY
  service
  SOURCES
  "${CMAKE_CURRENT_LIST_DIR}/lobbysvr_test_user_friend_api.cpp"
  "${LOBBYSVR_ROOT_DIR}/app/handle_cs_rpc_lobbysvrclientservice.atfw.gen.cpp"
  "${LOBBYSVR_ROOT_DIR}/app/handle_ss_rpc_friendmanagementnotifyservice.atfw.gen.cpp"
  "${FRIEND_MANAGEMENT_ROOT_DIR}/app/handle_ss_rpc_friendmanagementservice.atfw.gen.cpp"
  LINK_LIBRARIES
  service::lobbysvr::private
  service::friendsvr-management::private
  FEATURES
  SS
  CS
  DB
  ROUTER
  LABELS
  fast
  TIMEOUT
  120)
add_dependencies(${PROJECT_NAME}-lobbysvr-friend-unit-test resource-config)
project_pch_tool_set_precompile_headers(${PROJECT_NAME}-lobbysvr-friend-unit-test REUSE_FROM_TARGET lobbysvr-private)
