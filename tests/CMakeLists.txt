option(AVA_REQUIRE_ACP_SDK_INTEROP "Require installed official ACP SDK interoperability dependencies" OFF)
option(AVA_ENABLE_ACPX_INTEROP "Enable the opt-in acpx interoperability smoke" OFF)
include(${CMAKE_CURRENT_SOURCE_DIR}/test_timeout_policy.cmake)
find_program(AVA_NODE_EXECUTABLE NAMES node DOC "Node.js executable used only by ACP interoperability tests")
find_package(Python3 COMPONENTS Interpreter QUIET)

if(AVA_REQUIRE_ACP_SDK_INTEROP AND NOT AVA_NODE_EXECUTABLE)
  message(FATAL_ERROR "AVA_REQUIRE_ACP_SDK_INTEROP requires Node.js and installed tests/acp-sdk packages")
endif()

add_library(ava_test_support
  "support/acp_test_support.cpp"
  "support/agent_loop_test_support.cpp"
  "support/app_rpc_test_support.cpp"
  "support/app_runtime_support.cpp"
  "support/case_batch.cpp"
  "support/fake_transport.cpp"
  "support/session_test_support.cpp"
  "support/test_harness.cpp"
)
target_link_libraries(ava_test_support PUBLIC ${AVA_BACKEND_LIBRARIES} ${AICXX_OBJECTS_LIST})
target_include_directories(ava_test_support PUBLIC ${CMAKE_SOURCE_DIR})
ava_apply_warnings(ava_test_support)
ava_apply_sanitizers(ava_test_support)

add_library(ava_tui_test_support
  "support/tui_test_support.cpp"
  "support/terminal_test_support.cpp"
)
target_link_libraries(ava_tui_test_support PRIVATE ava_test_support)
target_include_directories(ava_tui_test_support PUBLIC ${CMAKE_SOURCE_DIR})
ava_apply_warnings(ava_tui_test_support)
ava_apply_sanitizers(ava_tui_test_support)

add_executable(ava_fake_lsp_server "support/fake_lsp_server.cpp")
target_link_libraries(ava_fake_lsp_server PRIVATE ${AVA_BACKEND_LIBRARIES})
ava_apply_warnings(ava_fake_lsp_server)
ava_apply_sanitizers(ava_fake_lsp_server)

add_executable(ava_lsp_real_clangd_smoke "lsp_real_clangd_smoke.cpp")
# Link exactly as ava_tests does. The debug library's printer dependencies make
# the frontend and backend archives one cycle, and CMake repeats that cycle.
# With the frontend archives first, the observability objects are pulled in
# the first pass and init_thread resolves from libava_core.a in the next;
# through the support library's interface alone they are pulled after the
# last pass and the libcwd-enabled Debug and sanitizer links fail.
target_link_libraries(ava_lsp_real_clangd_smoke PRIVATE ${AVA_FRONTEND_LIBRARIES} ${AVA_BACKEND_LIBRARIES} ava_test_support ${AICXX_OBJECTS_LIST})
if (OptionEnableLibcwd)
  # Common frontend construction can pull projections and their debug printers
  # late in the link. Rescan the complete existing printer cycle, not only terminal/debug.
  set(AVA_TEST_DEBUG_LINK_LIBRARIES ${AVA_FRONTEND_LIBRARIES} ${AVA_BACKEND_LIBRARIES} AVA::app_common)
  list(REMOVE_DUPLICATES AVA_TEST_DEBUG_LINK_LIBRARIES)
  list(JOIN AVA_TEST_DEBUG_LINK_LIBRARIES "," AVA_TEST_DEBUG_LINK_GROUP)
  target_link_libraries(ava_lsp_real_clangd_smoke PRIVATE "$<LINK_GROUP:RESCAN,${AVA_TEST_DEBUG_LINK_GROUP}>")
endif()
ava_apply_warnings(ava_lsp_real_clangd_smoke)
ava_apply_sanitizers(ava_lsp_real_clangd_smoke)

add_executable(ava_fake_mcp_server "support/fake_mcp_server.cpp")
target_link_libraries(ava_fake_mcp_server PRIVATE ${AVA_BACKEND_LIBRARIES})
ava_apply_warnings(ava_fake_mcp_server)
ava_apply_sanitizers(ava_fake_mcp_server)

add_executable(ava_fake_process_child "support/fake_process_child.cpp")
# Standard C++/POSIX only: no debug runtime, so contained commands can exec it without extra library grants.
target_include_directories(ava_fake_process_child PRIVATE ${CMAKE_SOURCE_DIR}/cwds)
ava_apply_warnings(ava_fake_process_child)
ava_apply_sanitizers(ava_fake_process_child)

add_executable(ava_threadsafe_custom_access_lock_test "threadsafe_custom_access_lock_test.cpp")
ava_apply_debugging(ava_threadsafe_custom_access_lock_test)
ava_apply_warnings(ava_threadsafe_custom_access_lock_test)
ava_apply_sanitizers(ava_threadsafe_custom_access_lock_test)
add_test(NAME ava_tests.threadsafe_custom_access_lock COMMAND ava_threadsafe_custom_access_lock_test)

add_executable(ava_fake_curl_child "support/fake_curl_child.cpp")
ava_apply_debugging(ava_fake_curl_child)
ava_apply_warnings(ava_fake_curl_child)
ava_apply_sanitizers(ava_fake_curl_child)

add_executable(ava_fake_clipboard_child "support/fake_clipboard_child.cpp")
ava_apply_debugging(ava_fake_clipboard_child)
ava_apply_warnings(ava_fake_clipboard_child)
ava_apply_sanitizers(ava_fake_clipboard_child)

add_executable(ava_fake_plugin_child "support/fake_plugin_child.cpp")
ava_apply_debugging(ava_fake_plugin_child)
ava_apply_warnings(ava_fake_plugin_child)
ava_apply_sanitizers(ava_fake_plugin_child)

add_executable(ava_fake_mermaid_helper "support/fake_mermaid_helper.cpp")
ava_apply_debugging(ava_fake_mermaid_helper)
ava_apply_warnings(ava_fake_mermaid_helper)
ava_apply_sanitizers(ava_fake_mermaid_helper)

add_library(ava_process_gate_test_support "support/process_gate.cpp")
target_include_directories(ava_process_gate_test_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/support)
ava_apply_warnings(ava_process_gate_test_support)
ava_apply_sanitizers(ava_process_gate_test_support)
target_link_libraries(ava_fake_mermaid_helper PRIVATE ava_process_gate_test_support)

add_executable(ava_process_gate_peer "support/process_gate_peer.cpp")
target_link_libraries(ava_process_gate_peer PRIVATE ava_process_gate_test_support)
ava_apply_warnings(ava_process_gate_peer)
ava_apply_sanitizers(ava_process_gate_peer)

add_executable(ava_fake_provider_server "support/fake_provider_server.cpp")
target_link_libraries(ava_fake_provider_server PRIVATE ava_process_gate_test_support)
ava_apply_warnings(ava_fake_provider_server)
ava_apply_sanitizers(ava_fake_provider_server)

include("${CMAKE_CURRENT_SOURCE_DIR}/backend_benchmark_authorities.cmake")
foreach(AVA_BENCHMARK_FAMILY IN ITEMS CURL PLUGIN MCP LSP BASH)
  # Remove stale command-line/cache authority values; the included declarations
  # are normal source variables and remain authoritative in this scope.
  unset(AVA_BENCHMARK_${AVA_BENCHMARK_FAMILY}_AUTHORITY CACHE)
  if(NOT AVA_BENCHMARK_${AVA_BENCHMARK_FAMILY}_AUTHORITY STREQUAL "legacy_local" AND
     NOT AVA_BENCHMARK_${AVA_BENCHMARK_FAMILY}_AUTHORITY STREQUAL "supervised")
    message(FATAL_ERROR "AVA_BENCHMARK_${AVA_BENCHMARK_FAMILY}_AUTHORITY must be legacy_local or supervised")
  endif()
endforeach()

add_executable(ava_backend_benchmark_helper
  "backend_benchmark_helper.cpp"
  "backend_benchmark_families.cpp"
  "backend_benchmark_process.cpp"
  "backend_benchmark_protocol.cpp"
)
target_link_libraries(ava_backend_benchmark_helper PRIVATE ${AVA_BACKEND_LIBRARIES} ${AICXX_OBJECTS_LIST})
if (OptionEnableLibcwd)
  # Match the complete printer-cycle rescan used by the other small test executables.
  target_link_libraries(ava_backend_benchmark_helper PRIVATE "$<LINK_GROUP:RESCAN,${AVA_TEST_DEBUG_LINK_GROUP}>")
endif()
target_include_directories(ava_backend_benchmark_helper PRIVATE ${CMAKE_SOURCE_DIR})
add_dependencies(ava_backend_benchmark_helper ava_fake_lsp_server ava_fake_mcp_server)
if(TARGET AVA::process)
  target_link_libraries(ava_backend_benchmark_helper PRIVATE AVA::process)
  target_compile_definitions(ava_backend_benchmark_helper PRIVATE AVA_BENCHMARK_HAS_PROCESS_SUPERVISOR=1)
endif()
if(TARGET ava_fake_process_child)
  add_dependencies(ava_backend_benchmark_helper ava_fake_process_child)
endif()
foreach(AVA_BENCHMARK_FAMILY IN ITEMS CURL PLUGIN MCP LSP BASH)
  if(AVA_BENCHMARK_${AVA_BENCHMARK_FAMILY}_AUTHORITY STREQUAL "supervised")
    target_compile_definitions(ava_backend_benchmark_helper PRIVATE AVA_BENCHMARK_${AVA_BENCHMARK_FAMILY}_AUTHORITY_SUPERVISED=1)
  else()
    target_compile_definitions(ava_backend_benchmark_helper PRIVATE AVA_BENCHMARK_${AVA_BENCHMARK_FAMILY}_AUTHORITY_LEGACY_LOCAL=1)
  endif()
endforeach()
ava_apply_warnings(ava_backend_benchmark_helper)
ava_apply_sanitizers(ava_backend_benchmark_helper)

add_executable(ava_rpc_broken_pipe_subprocess_test "rpc_broken_pipe_subprocess_test.cpp")
add_dependencies(ava_rpc_broken_pipe_subprocess_test ava)
# Same link specification as ava_tests; see ava_lsp_real_clangd_smoke above.
target_link_libraries(ava_rpc_broken_pipe_subprocess_test PRIVATE ${AVA_FRONTEND_LIBRARIES} ${AVA_BACKEND_LIBRARIES} ava_test_support ${AICXX_OBJECTS_LIST})
if (OptionEnableLibcwd)
  target_link_libraries(ava_rpc_broken_pipe_subprocess_test PRIVATE "$<LINK_GROUP:RESCAN,${AVA_TEST_DEBUG_LINK_GROUP}>")
endif()
target_compile_definitions(ava_rpc_broken_pipe_subprocess_test PRIVATE AVA_EXE_PATH="$<TARGET_FILE:ava>")
ava_apply_warnings(ava_rpc_broken_pipe_subprocess_test)
ava_apply_sanitizers(ava_rpc_broken_pipe_subprocess_test)

if(OptionEnableAvaSanitizers AND NOT MSVC)
  add_library(ava_sanitizer_static_contract STATIC "sanitizer_static_contract.cpp")
  ava_apply_warnings(ava_sanitizer_static_contract)
  ava_apply_sanitizers(ava_sanitizer_static_contract)

  add_executable(ava_sanitizer_static_consumer "sanitizer_static_consumer.cpp")
  target_link_libraries(ava_sanitizer_static_consumer PRIVATE ava_sanitizer_static_contract)
  ava_apply_warnings(ava_sanitizer_static_consumer)
  add_test(NAME ava_tests.sanitizer_static_consumer COMMAND ava_sanitizer_static_consumer)

  add_executable(ava_sanitizer_ub_fixture "sanitizer_ub_fixture.cpp")
  ava_apply_warnings(ava_sanitizer_ub_fixture)
  ava_apply_sanitizers(ava_sanitizer_ub_fixture)
  add_test(NAME ava_tests.sanitizer_undefined_behavior COMMAND ava_sanitizer_ub_fixture)
  # Pass only when UBSan reports the planted overflow; any other failure (crash, missing instrumentation) fails.
  set_tests_properties(ava_tests.sanitizer_undefined_behavior PROPERTIES PASS_REGULAR_EXPRESSION "runtime error: signed integer overflow")

  if(CMAKE_GENERATOR MATCHES "^Ninja")
    add_test(
      NAME ava_tests.sanitizer_command_contract
      COMMAND "${CMAKE_COMMAND}"
        "-DAVA_BUILD_TOOL=${CMAKE_MAKE_PROGRAM}"
        "-DAVA_BUILD_DIR=${CMAKE_BINARY_DIR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/sanitizer_command_contract.cmake"
    )
  endif()
endif()

set(AVA_TESTS_SOURCES
  "acp_client_tools_tests.cpp"
  "acp_content_tests.cpp"
  "acp_peer_delivery_tests.cpp"
  "acp_peer_lifecycle_tests.cpp"
  "acp_permission_gateway_tests.cpp"
  "acp_service_tests.cpp"
  "acp_tests.cpp"
  "agent_loop_background_job_tests.cpp"
  "agent_loop_background_subagent_tests.cpp"
  "agent_loop_command_safety_tests.cpp"
  "agent_loop_core_tests.cpp"
  "agent_loop_history_tests.cpp"
  "agent_loop_interaction_tests.cpp"
  "agent_loop_resilience_tests.cpp"
  "agent_loop_subagent_tests.cpp"
  "agent_loop_tests.cpp"
  "agent_loop_tool_execution_tests.cpp"
  "agent_tool_dispatcher_tests.cpp"
  "agent_todo_tests.cpp"
  "app_compaction_tests.cpp"
  "app_interactive_tests.cpp"
  "branch_summary_coordinator_tests.cpp"
  "app_command_registry_tests.cpp"
  "app_print_tests.cpp"
  "app_rpc_queue_tests.cpp"
  "app_rpc_resolver_tests.cpp"
  "app_rpc_tests.cpp"
  "app_rpc_commands_tests.cpp"
  "app_rpc_direct_tests.cpp"
  "app_rpc_line_reader_tests.cpp"
  "app_rpc_prompt_tests.cpp"
  "app_rpc_publication_tests.cpp"
  "app_rpc_serialization_tests.cpp"
  "app_rpc_session_tests.cpp"
  "app_runtime_tests.cpp"
  "app_command_classification_tests.cpp"
  "app_event_serialization_tests.cpp"
  "app_runtime_startup_tests.cpp"
  "app_runtime_plugin_tests.cpp"
  "app_runtime_prompt_tests.cpp"
  "app_runtime_command_tests.cpp"
  "app_runtime_command_ui_tests.cpp"
  "app_runtime_command_catalog_tests.cpp"
  "app_runtime_command_auth_tests.cpp"
  "app_runtime_command_tool_tests.cpp"
  "app_runtime_command_session_tests.cpp"
  "app_runtime_session_command_tests.cpp"
  "app_runtime_catalog_tests.cpp"
  "app_runtime_model_tests.cpp"
  "config_context_auth_oauth_tests.cpp"
  "provider_config_tests.cpp"
  "provider_user_catalog_tests.cpp"
  "provider_builtin_generic_tests.cpp"
  "command_tests.cpp"
  "core_tests.cpp"
  "core_utf8_tests.cpp"
  "core_fd_helpers_tests.cpp"
  "core_mode_json_permissions_tests.cpp"
  "curl_transport_process_tests.cpp"
  "clipboard_image_process_tests.cpp"
  "diagnostics_tests.cpp"
  "events_tests.cpp"
  "lsp_tests.cpp"
  "mcp_tests.cpp"
  "mermaid_render_coordinator_tests.cpp"
  "mermaid_notification_tests.cpp"
  "permission_rules_tests.cpp"
  "plugin_tests.cpp"
  "plugin_runner_process_tests.cpp"
  "plugin_ui_tests.cpp"
  "process_adoption_posix_tests.cpp"
  "process_capability_posix_tests.cpp"
  "process_deadline_tests.cpp"
  "process_environment_tests.cpp"
  "process_launch_protocol_posix_tests.cpp"
  "process_monitor_tests.cpp"
  "process_readiness_tests.cpp"
  "process_supervisor_tests.cpp"
  "process_supervisor_posix_tests.cpp"
  "provider_anthropic_tests.cpp"
  "provider_gemini_tests.cpp"
  "provider_live_smoke_tests.cpp"
  "provider_openai_compatible_tests.cpp"
  "provider_openai_contract_http_tests.cpp"
  "provider_openai_contract_request_tests.cpp"
  "provider_openai_contract_sse_tests.cpp"
  "provider_openai_contract_terminal_tests.cpp"
  "provider_openai_limits_tests.cpp"
  "provider_openai_output_tests.cpp"
  "provider_openai_tests.cpp"
  "session_tests.cpp"
  "session_assistant_output_tests.cpp"
  "session_attachment_tests.cpp"
  "session_authority_tests.cpp"
  "session_compaction_tests.cpp"
  "session_projection_tests.cpp"
  "session_recovery_tests.cpp"
  "session_stats_tests.cpp"
  "session_store_tests.cpp"
  "session_tree_tests.cpp"
  "session_subagent_job_history_tests.cpp"
  "session_run_controller_tests.cpp"
  "session_title_coordinator_tests.cpp"
  "subagent_coordinator_tests.cpp"
  "subagent_delivery_manager_tests.cpp"
  "test_harness_tests.cpp"
  "tool_scheduler_tests.cpp"
  "tools_file_tests.cpp"
  "tools_process_network_tests.cpp"
  "tools_search_tests.cpp"
  "tools_tests.cpp"
  "tui_composer_tests.cpp"
  "tui_composer_invariant_tests.cpp"
  "tui_composer_policy_tests.cpp"
  "tui_active_input_route_tests.cpp"
  "tui_composer_dispatch_tests.cpp"
  "tui_command_output_tests.cpp"
  "tui_completion_tests.cpp"
  "tui_composer_rendering_tests.cpp"
  "tui_timeout_handler_tests.cpp"
  "tui_event_block_tests.cpp"
  "tui_feature_owner_tests.cpp"
  "tui_feature_interface_tests.cpp"
  "tui_runtime_owner_tests.cpp"
  "tui_shutdown_tests.cpp"
  "tui_mermaid_contract_tests.cpp"
  "tui_prompt_callback_lock_tests.cpp"
  "tui_paste_security_tests.cpp"
  "tui_transcript_view_tests.cpp"
  "tui_keybinding_tests.cpp"
  "tui_markdown_tests.cpp"
  "tui_mermaid_tests.cpp"
  "tui_modal_tests.cpp"
  "tui_permission_tests.cpp"
  "tui_prompt_stash_tests.cpp"
  "tui_runtime_state_tests.cpp"
  "tui_selector_tests.cpp"
  "tui_terminal_input_tests.cpp"
  "tui_tool_card_tests.cpp"
  "tui_transcript_tests.cpp"
  "tui_transcript_selection_tests.cpp"
  "tui_transcript_search_tests.cpp"
  "terminal_color_tests.cpp"
  "terminal_horizontal_layout_tests.cpp"
  "terminal_keyboard_input_mode_tests.cpp"
  "terminal_mouse_input_mode_tests.cpp"
  "terminal_paragraph_tests.cpp"
  "terminal_window_tests.cpp"
  "tui_window_manager_tests.cpp"
  "run_observer_tests.cpp"
  "runtime_diagnostics_tests.cpp"
  "containment_tests.cpp"
)
# The debug suite relies on libcwd-backed machinery (ava_debug, CWDEBUG), so it is
# only compiled in when libcwd is effectively enabled.
if(OptionEnableLibcwd)
  list(APPEND AVA_TESTS_SOURCES "debug_tests.cpp" "debug_pointer_security_tests.cpp" "debug_terminal_tests.cpp")
endif()

add_executable(ava_tests ${AVA_TESTS_SOURCES})
target_link_libraries(ava_tests PRIVATE ${AVA_FRONTEND_LIBRARIES} ${AVA_BACKEND_LIBRARIES} ava_test_support ava_tui_test_support ${AICXX_OBJECTS_LIST})
target_link_libraries(ava_tests PRIVATE ava_process_gate_test_support)
if (OptionEnableLibcwd)
  # Same mutually-referencing static archive rescan as the ava executable.
  target_link_libraries(ava_tests PRIVATE "$<LINK_GROUP:RESCAN,AVA::debug,AVA::terminal>")
endif()
add_executable(ava_core_application_lifecycle_test "core_application_lifecycle_test.cpp")
target_link_libraries(ava_core_application_lifecycle_test PRIVATE ${AVA_FRONTEND_LIBRARIES} ${AVA_BACKEND_LIBRARIES} ${AICXX_OBJECTS_LIST})
if (OptionEnableLibcwd)
  target_link_libraries(ava_core_application_lifecycle_test PRIVATE "$<LINK_GROUP:RESCAN,AVA::debug,AVA::terminal>")
endif()
ava_apply_warnings(ava_core_application_lifecycle_test)
ava_apply_sanitizers(ava_core_application_lifecycle_test)

# Window resize scenarios of TuiWindowManager. Not part of ava_tests: it runs all scenarios in one child process and only
# starts another one after a scenario that aborts; see the top of tui_window_resize_tests.cpp.
set(CURSES_NEED_NCURSES TRUE)
set(CURSES_NEED_WIDE TRUE)
find_package(Curses REQUIRED)
add_executable(ava_tui_window_resize_tests "tui_window_resize_tests.cpp" "support/screen_cells.cpp")
target_include_directories(ava_tui_window_resize_tests PRIVATE ${CMAKE_SOURCE_DIR} ${CURSES_INCLUDE_DIRS})
target_link_libraries(ava_tui_window_resize_tests PRIVATE ava_tui_test_support ava_test_support AVA::tui AVA::terminal ${CURSES_LIBRARIES})
if(OptionEnableLibcwd)
  # Shared fixture support pulls in the same debug printer cycle as the other test helpers.
  target_link_libraries(ava_tui_window_resize_tests PRIVATE "$<LINK_GROUP:RESCAN,${AVA_TEST_DEBUG_LINK_GROUP}>")
endif()
ava_apply_warnings(ava_tui_window_resize_tests)
ava_apply_sanitizers(ava_tui_window_resize_tests)
add_test(NAME ava_tests.tui_window_resize COMMAND ava_tui_window_resize_tests)
set_tests_properties(ava_tests.tui_window_resize PROPERTIES TIMEOUT 120 LABELS "tui;offline" ENVIRONMENT "LIBCWD_NO_STARTUP_MSGS=1;AVA_NO_DEBUG_OUTPUT=1")

add_dependencies(ava_tests ava_core_application_lifecycle_test ava_fake_lsp_server ava_fake_mcp_server ava_fake_process_child ava_fake_curl_child ava_fake_clipboard_child ava_fake_plugin_child ava_fake_mermaid_helper ava_fake_provider_server)
target_compile_definitions(ava_tests PRIVATE AVA_CORE_APPLICATION_LIFECYCLE_HELPER_PATH="$<TARGET_FILE:ava_core_application_lifecycle_test>")
target_compile_definitions(ava_tests PRIVATE AVA_FAKE_LSP_SERVER_PATH="$<TARGET_FILE:ava_fake_lsp_server>")
target_compile_definitions(ava_tests PRIVATE AVA_FAKE_MCP_SERVER_PATH="$<TARGET_FILE:ava_fake_mcp_server>")
target_compile_definitions(ava_tests PRIVATE AVA_FAKE_PROCESS_CHILD_PATH="$<TARGET_FILE:ava_fake_process_child>")
target_compile_definitions(ava_tests PRIVATE AVA_FAKE_CURL_CHILD_PATH="$<TARGET_FILE:ava_fake_curl_child>")
target_compile_definitions(ava_tests PRIVATE AVA_FAKE_CLIPBOARD_CHILD_PATH="$<TARGET_FILE:ava_fake_clipboard_child>")
target_compile_definitions(ava_tests PRIVATE AVA_FAKE_PLUGIN_CHILD_PATH="$<TARGET_FILE:ava_fake_plugin_child>")
target_compile_definitions(ava_tests PRIVATE AVA_PROCESS_PUBLIC_HEADER_PATH="${CMAKE_SOURCE_DIR}/src/ava/process/supervisor.h")
target_compile_definitions(ava_tests PRIVATE AVA_FAKE_MERMAID_HELPER_PATH="$<TARGET_FILE:ava_fake_mermaid_helper>")
target_compile_definitions(ava_tests PRIVATE AVA_SAMPLE_TODO_PLUGIN_DIR="${CMAKE_SOURCE_DIR}/examples/plugins/todo")
target_compile_definitions(ava_tests PRIVATE AVA_080_GOLDEN_DIR="${CMAKE_SOURCE_DIR}/tests/golden/ava-080")
target_compile_definitions(ava_tests PRIVATE AVA_M1_GOLDEN_DIR="${CMAKE_SOURCE_DIR}/fixtures/eval/m1")
target_compile_definitions(ava_tests PRIVATE AVA_RPC_V1_GOLDEN_DIR="${CMAKE_SOURCE_DIR}/tests/golden/rpc-v1")
target_compile_definitions(ava_tests PRIVATE AVA_RUNTIME_EVENTS_V1_GOLDEN_DIR="${CMAKE_SOURCE_DIR}/tests/golden/runtime-events-v1")
target_compile_definitions(ava_tests PRIVATE AVA_ACP_V1_FIXTURE_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/acp-v1")
target_compile_definitions(ava_tests PRIVATE AVA_TESTS_BINARY_DIR="${CMAKE_BINARY_DIR}")
ava_apply_warnings(ava_tests)
ava_apply_sanitizers(ava_tests)

set(AVA_TEST_SUITES
  core_mode
  core_utf8
  core_fd_helpers
  test_harness
  diagnostics
  acp
  session
  session_run_controller
  session_title_coordinator
  branch_summary_coordinator
  subagent_coordinator
  subagent_delivery_manager
  core_json_permission
  curl_transport_process
  clipboard_image_process
  app_command_classification
  app_command_registry
  tools
  config_context_auth_oauth
  provider_config
  provider_user_catalog
  provider_builtin_generic
  command
  app_compaction
  app_interactive
  app_print
  app_event_serialization
  app_event_bus
  app_rpc_queue
  app_rpc_resolver
  app_rpc
  app_runtime
  provider_openai
  provider_anthropic
  provider_gemini
  provider_smoke_boundary
  provider_live_smoke
  agent_loop_resilience
  agent_loop
  agent_tool_dispatcher
  agent_todo
  tool_scheduler
  lsp
  plugin
  plugin_runner_process
  plugin_ui
  process_adoption_posix
  process_capability_posix
  process_deadline
  process_environment
  process_launch_protocol_posix
  process_monitor
  process_readiness
  process_supervisor
  process_supervisor_posix
  mcp
  mermaid_render
  mermaid_notifications
  tui_shutdown
  permission_rules
  tui_composer
  tui_timeout_handler
  tui_event_block
  tui_pending_requests
  terminal_horizontal_layout
  terminal_paragraph
  terminal_window
  tui_window_manager
  tui_terminal_geometry
  tui_terminal_mouse_sgr
  run_observer
  runtime_diagnostics
  containment
)

# Each named group runs in a fresh process. The unsuffixed CTest covers
# the main group; the native `ava_tests <suite>` command runs all groups.
set(AVA_GROUPS_acp protocol sessions history pagination permissions client peer delivery fail_stop)
set(AVA_GROUPS_curl_transport_process transport progress deadline_eof deadline_sink_error)
set(AVA_GROUPS_clipboard_image_process helpers list_deadline image_deadline)
set(AVA_GROUPS_lsp protocol requests startup)
set(AVA_GROUPS_mcp broker stdio lifecycle)
set(AVA_GROUPS_process_deadline running launch)
foreach(AVA_TEST_SUITE IN LISTS AVA_TEST_SUITES)
  set(AVA_SUITE_CASES ava_tests.${AVA_TEST_SUITE})
  if(DEFINED AVA_GROUPS_${AVA_TEST_SUITE})
    set(_groups ${AVA_GROUPS_${AVA_TEST_SUITE}})
    list(POP_FRONT _groups _main)
    add_test(NAME ava_tests.${AVA_TEST_SUITE} COMMAND ava_tests ${AVA_TEST_SUITE} ${_main})
    foreach(_group IN LISTS _groups)
      add_test(NAME ava_tests.${AVA_TEST_SUITE}.${_group} COMMAND ava_tests ${AVA_TEST_SUITE} ${_group})
      list(APPEND AVA_SUITE_CASES ava_tests.${AVA_TEST_SUITE}.${_group})
    endforeach()
  else()
    add_test(NAME ava_tests.${AVA_TEST_SUITE} COMMAND ava_tests ${AVA_TEST_SUITE})
  endif()
  if(AVA_TEST_SUITE STREQUAL "acp")
    # SDK and TSan select the exact name. Cleanup tests are also selected
    # and can run in parallel even if the protocol group fails. Setup tests
    # would suppress the protocol checks on any failure.
    set(_acp_checks ${AVA_SUITE_CASES})
    list(POP_FRONT _acp_checks _acp_protocol)
    set_tests_properties(${_acp_protocol} PROPERTIES FIXTURES_REQUIRED ava_acp_checks)
    set_tests_properties(${_acp_checks} PROPERTIES FIXTURES_CLEANUP ava_acp_checks)
  endif()
  # Keep pre-main libcwd diagnostics quiet without replacing the caller's
  # rcfile policy. ava_tests itself routes all output produced from main.
  # AVA_NO_DEBUG_OUTPUT makes ava::app::debug_init() skip NAMESPACE_DEBUG::init()
  # when no private output was requested, so libcwd cannot contaminate the test
  # protocol. A nonempty inherited AVA_DEBUG_OUTPUT_DIR overrides suppression
  # after LibcwdOutputSink installs its validated per-suite private stream.
  set_tests_properties(${AVA_SUITE_CASES} PROPERTIES
    ENVIRONMENT "LIBCWD_NO_STARTUP_MSGS=1;AVA_NO_DEBUG_OUTPUT=1")
endforeach()

# Register initialization-sensitive terminal cases separately so each receives one fresh Application-owned Context.
set(AVA_TERMINAL_KEYBOARD_CASES
  escape_delay_default
  escape_delay_configured
  kitty_reply
  fallback_reply
  modify_other_keys_reply
  unrelated_input
  startup_input_replay
  split_utf8_replay
  split_paste_replay
  invalid_utf8
  handoff_input
  handoff_queue_order
  idempotent_stop
  destructor_stop
  scoped_timeout_nesting
)
set(AVA_TERMINAL_MOUSE_CASES context_lifecycle handoff_lifecycle)
set(AVA_TERMINAL_COLOR_CASES srgb_round_trip osc4_protocol mutable_palette xterm_indexed portable_pairs)
set(AVA_TUI_TERMINAL_VIRTUAL_SMOKE_CASES baseline no_color screen tmux kitty wezterm)
set(AVA_TUI_COMPOSER_RENDERING_CASES
  search_tail changed_session session_transition atomic_search message_navigation
  message_navigation_empty settings_archive_and_color_pairs screen_window prompt_completion_wakeup_permission prompt_completion_wakeup_question
  paste_security.capped_tail paste_security.prompt_flush paste_security.fragmented paste_security.malformed paste_security.reset
  paste_security.split_1 paste_security.split_2 paste_security.split_3 paste_security.split_4 paste_security.split_5)
# These isolated cases exercise callable copying and final-owner destruction under contention.
set(AVA_TUI_PROMPT_CALLBACK_CASES
  prompt_audit_replacement prompt_audit_copy prompt_question_copy
  prompt_question_admission prompt_event_block)
foreach(AVA_TERMINAL_CASE IN LISTS AVA_TERMINAL_KEYBOARD_CASES)
  add_test(NAME ava_tests.terminal_keyboard_input_mode.${AVA_TERMINAL_CASE}
    COMMAND ava_tests terminal_keyboard_input_mode ${AVA_TERMINAL_CASE})
endforeach()
foreach(AVA_TERMINAL_CASE IN LISTS AVA_TERMINAL_MOUSE_CASES)
  add_test(NAME ava_tests.terminal_mouse_input_mode.${AVA_TERMINAL_CASE}
    COMMAND ava_tests terminal_mouse_input_mode ${AVA_TERMINAL_CASE})
endforeach()
foreach(AVA_TERMINAL_CASE IN LISTS AVA_TERMINAL_COLOR_CASES)
  add_test(NAME ava_tests.terminal_color.${AVA_TERMINAL_CASE}
    COMMAND ava_tests terminal_color ${AVA_TERMINAL_CASE})
endforeach()
foreach(AVA_TERMINAL_CASE IN LISTS AVA_TUI_TERMINAL_VIRTUAL_SMOKE_CASES)
  add_test(NAME ava_tests.tui_terminal_virtual_smoke.${AVA_TERMINAL_CASE}
    COMMAND ava_tests tui_terminal_virtual_smoke ${AVA_TERMINAL_CASE})
endforeach()
foreach(AVA_TERMINAL_CASE IN LISTS AVA_TUI_COMPOSER_RENDERING_CASES)
  add_test(NAME ava_tests.tui_composer_rendering.${AVA_TERMINAL_CASE}
    COMMAND ava_tests tui_composer_rendering ${AVA_TERMINAL_CASE})
endforeach()
foreach(AVA_TERMINAL_CASE IN LISTS AVA_TUI_PROMPT_CALLBACK_CASES)
  add_test(NAME ava_tests.tui_prompt_callback_lock.${AVA_TERMINAL_CASE}
    COMMAND ava_tests tui_prompt_callback_lock ${AVA_TERMINAL_CASE})
  set_tests_properties(ava_tests.tui_prompt_callback_lock.${AVA_TERMINAL_CASE} PROPERTIES TIMEOUT 90 LABELS "tui;offline")
endforeach()
foreach(AVA_TERMINAL_SUITE IN ITEMS terminal_keyboard_input_mode terminal_mouse_input_mode terminal_color tui_terminal_virtual_smoke tui_composer_rendering tui_prompt_callback_lock)
  if (AVA_TERMINAL_SUITE STREQUAL "terminal_keyboard_input_mode")
    set(AVA_TERMINAL_CASES ${AVA_TERMINAL_KEYBOARD_CASES})
  elseif(AVA_TERMINAL_SUITE STREQUAL "terminal_mouse_input_mode")
    set(AVA_TERMINAL_CASES ${AVA_TERMINAL_MOUSE_CASES})
  elseif(AVA_TERMINAL_SUITE STREQUAL "terminal_color")
    set(AVA_TERMINAL_CASES ${AVA_TERMINAL_COLOR_CASES})
  elseif(AVA_TERMINAL_SUITE STREQUAL "tui_terminal_virtual_smoke")
    set(AVA_TERMINAL_CASES ${AVA_TUI_TERMINAL_VIRTUAL_SMOKE_CASES})
  elseif(AVA_TERMINAL_SUITE STREQUAL "tui_composer_rendering")
    set(AVA_TERMINAL_CASES ${AVA_TUI_COMPOSER_RENDERING_CASES})
  else()
    set(AVA_TERMINAL_CASES ${AVA_TUI_PROMPT_CALLBACK_CASES})
  endif()
  foreach(AVA_TERMINAL_CASE IN LISTS AVA_TERMINAL_CASES)
    set_tests_properties(ava_tests.${AVA_TERMINAL_SUITE}.${AVA_TERMINAL_CASE} PROPERTIES
      ENVIRONMENT "LIBCWD_NO_STARTUP_MSGS=1;AVA_NO_DEBUG_OUTPUT=1")
  endforeach()
endforeach()
set_tests_properties(ava_tests.process_adoption_posix PROPERTIES TIMEOUT 45 LABELS "process;posix;adoption;offline")
set_tests_properties(ava_tests.process_capability_posix PROPERTIES TIMEOUT 45 LABELS "process;posix;capability;offline")
set_tests_properties(ava_tests.process_deadline ava_tests.process_deadline.launch PROPERTIES TIMEOUT 45 LABELS "process;posix;deadline;monitor;offline")
set_tests_properties(ava_tests.clipboard_image_process ava_tests.clipboard_image_process.list_deadline ava_tests.clipboard_image_process.image_deadline
  PROPERTIES TIMEOUT 30 LABELS "process;clipboard;posix;offline")
set_tests_properties(ava_tests.process_environment PROPERTIES LABELS "process;offline")
set_tests_properties(ava_tests.process_launch_protocol_posix PROPERTIES TIMEOUT 15 LABELS "process;posix;offline")
set_tests_properties(ava_tests.process_monitor PROPERTIES TIMEOUT 45 LABELS "process;posix;monitor;offline")
set_tests_properties(ava_tests.process_readiness PROPERTIES TIMEOUT 45 LABELS "process;posix;readiness;offline")
set_tests_properties(ava_tests.process_supervisor_posix PROPERTIES TIMEOUT 45 LABELS "process;posix;offline")
set_tests_properties(ava_tests.tool_scheduler PROPERTIES TIMEOUT 30)
# Durable appends synchronize the session file; on -O0 CI runners the whole
# suite needs about 35 seconds and its per-case watchdog is 120 seconds.
set_tests_properties(ava_tests.session_run_controller PROPERTIES TIMEOUT 180)

add_test(NAME ava_tests.lsp_real_clangd_smoke COMMAND ava_lsp_real_clangd_smoke)
set_tests_properties(ava_tests.lsp_real_clangd_smoke PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 20 LABELS "lsp;offline;optional")

add_test(NAME ava_cli.rpc_broken_pipe_subprocess COMMAND ava_rpc_broken_pipe_subprocess_test)
set_tests_properties(ava_cli.rpc_broken_pipe_subprocess PROPERTIES TIMEOUT 20)

if(AVA_NODE_EXECUTABLE)
  set(AVA_ACP_SDK_INTEROP_COMMAND
    ${AVA_NODE_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/acp-sdk/interop.mjs
    --ava $<TARGET_FILE:ava>
    --fake-provider $<TARGET_FILE:ava_fake_provider_server>)
  if(Python3_Interpreter_FOUND)
    # The cancellation scenario drives the shared Python fake-provider broker.
    list(APPEND AVA_ACP_SDK_INTEROP_COMMAND --python ${Python3_EXECUTABLE})
  endif()
  if(AVA_REQUIRE_ACP_SDK_INTEROP)
    list(APPEND AVA_ACP_SDK_INTEROP_COMMAND --required)
  endif()
  add_test(NAME ava_cli.acp_sdk_interop COMMAND ${AVA_ACP_SDK_INTEROP_COMMAND})
else()
  find_program(AVA_SH_EXECUTABLE NAMES sh REQUIRED)
  add_test(NAME ava_cli.acp_sdk_interop COMMAND ${AVA_SH_EXECUTABLE} -c "exit 77")
endif()
set_tests_properties(
  ava_cli.acp_sdk_interop
  PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 75 LABELS "acp;interop;official-sdk")

# The M1 fixture manifest is the source of its focused timeout as well as the
# test-side required-boundary policy. Keep CTest and the scorer pinned to it.
file(READ "${CMAKE_SOURCE_DIR}/fixtures/eval/m1/scoring-manifest.json" AVA_M1_SCORING_MANIFEST)
string(JSON AVA_M1_FOCUSED_TIMEOUT GET "${AVA_M1_SCORING_MANIFEST}" timeouts focused_ctest_seconds)
set_tests_properties(ava_tests.run_observer PROPERTIES TIMEOUT "${AVA_M1_FOCUSED_TIMEOUT}")

add_test(
  NAME ava_cli.headless_rpc_validate_session
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-validate
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_validate.cmake)

add_test(
  NAME ava_cli.headless_rpc_contract
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-contract
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_contract.cmake)

add_test(
  NAME ava_cli.headless_thinking_alias
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-thinking-alias
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_thinking_alias.cmake)

add_test(
  NAME ava_cli.headless_rpc_context_export
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-context-export
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_context_export.cmake)

# ava_add_cli_test(NAME SCRIPT [FAKE_PROVIDER] [FAKE_MCP] [TIMEOUT seconds])
# Register an offline CMake driver with one private build-tree root and optional peers.
function(ava_add_cli_test NAME SCRIPT)
  cmake_parse_arguments(CLI "FAKE_PROVIDER;FAKE_MCP" "TIMEOUT" "" ${ARGN})
  string(REPLACE "ava_cli." "cli-" ROOT_NAME "${NAME}")
  string(REPLACE "_" "-" ROOT_NAME "${ROOT_NAME}")
  set(COMMAND_ARGS
    -DAVA_EXE=$<TARGET_FILE:ava>
    -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/${ROOT_NAME})
  if(CLI_FAKE_PROVIDER)
    list(APPEND COMMAND_ARGS
      -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
      -DAVA_PYTHON=${Python3_EXECUTABLE}
      -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
      -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh)
  endif()
  if(CLI_FAKE_MCP)
    list(APPEND COMMAND_ARGS -DAVA_FAKE_MCP_SERVER_EXE=$<TARGET_FILE:ava_fake_mcp_server>)
  endif()
  add_test(NAME ${NAME} COMMAND ${CMAKE_COMMAND} ${COMMAND_ARGS} -P ${CMAKE_CURRENT_SOURCE_DIR}/${SCRIPT})
  if(CLI_TIMEOUT)
    set_tests_properties(${NAME} PROPERTIES TIMEOUT ${CLI_TIMEOUT})
  endif()
endfunction()

ava_add_cli_test(ava_cli.headless_print_prompt_overrides cli_headless_print_prompt_overrides.cmake FAKE_PROVIDER)
ava_add_cli_test(ava_cli.headless_print_positional_prompt cli_headless_print_positional_prompt.cmake FAKE_PROVIDER)
ava_add_cli_test(ava_cli.headless_print_no_session cli_headless_print_no_session.cmake FAKE_PROVIDER)
ava_add_cli_test(ava_cli.headless_print_session_startup_options cli_headless_print_session_startup_options.cmake FAKE_PROVIDER)
ava_add_cli_test(ava_cli.headless_print_file_args cli_headless_print_file_args.cmake FAKE_PROVIDER)

add_test(
  NAME ava_cli.offline_print_prompt
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-offline-print-prompt
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_offline_print_prompt.cmake)

add_test(
  NAME ava_cli.package_manager_deferred
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_package_manager_deferred.cmake)

if(Python3_Interpreter_FOUND)
  if(OptionEnableLibcwd)
    # Only the supervisor runs the expected assertion; ordinary suites never invoke it directly.
    add_test(NAME ava_tests.tui_mermaid_notifier_contract
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tui_mermaid_contract_subprocess_test.py
        --ava-tests $<TARGET_FILE:ava_tests>
        --root ${CMAKE_CURRENT_BINARY_DIR}/tui-mermaid-contract)
    set_tests_properties(ava_tests.tui_mermaid_notifier_contract
      PROPERTIES TIMEOUT 20 LABELS "tui;offline" ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  endif()
  add_test(
    NAME ava_cli.isolated_env
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/cli_isolated_env_test.py inject
            ${CMAKE_COMMAND}
            -DAVA_CLI_ENV_PYTHON=${Python3_EXECUTABLE}
            -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-isolated-env
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_isolated_env_test.cmake)
endif()

ava_add_cli_test(ava_cli.headless_mode_json_alias cli_headless_mode_json_alias.cmake FAKE_PROVIDER)
ava_add_cli_test(ava_cli.headless_tool_visibility cli_headless_tool_visibility.cmake FAKE_PROVIDER)

add_test(
  NAME ava_cli.headless_rpc_compact_success
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
          -DAVA_PYTHON=${Python3_EXECUTABLE}
          -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
          -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-compact-success
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_compact_success.cmake)

add_test(
  NAME ava_cli.headless_rpc_active_run_rejection
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
          -DAVA_PYTHON=${Python3_EXECUTABLE}
          -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
          -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-active-run-rejection
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_active_run_rejection.cmake)

add_test(
  NAME ava_cli.headless_rpc_permission_reply
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
          -DAVA_PYTHON=${Python3_EXECUTABLE}
          -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
          -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-permission-reply
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_permission_reply.cmake)

add_test(
  NAME ava_cli.headless_rpc_permission_grant
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
          -DAVA_PYTHON=${Python3_EXECUTABLE}
          -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
          -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-permission-grant
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_permission_grant.cmake)

add_test(
  NAME ava_cli.headless_rpc_permission_grant_lifecycle
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
          -DAVA_PYTHON=${Python3_EXECUTABLE}
          -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
          -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-permission-grant-lifecycle
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_permission_grant_lifecycle.cmake)

add_test(
  NAME ava_cli.headless_rpc_question_reply
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
          -DAVA_PYTHON=${Python3_EXECUTABLE}
          -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
          -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-question-reply
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_question_reply.cmake)

add_test(
  NAME ava_cli.headless_rpc_question_reply_multi
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
          -DAVA_PYTHON=${Python3_EXECUTABLE}
          -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
          -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-question-reply-multi
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_question_reply_multi.cmake)

add_test(
  NAME ava_cli.headless_rpc_provider_error
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
          -DAVA_PYTHON=${Python3_EXECUTABLE}
          -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
          -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-provider-error
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_provider_error.cmake)

add_test(
  NAME ava_cli.headless_rpc_tool_failure
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
          -DAVA_PYTHON=${Python3_EXECUTABLE}
          -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
          -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-tool-failure
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_tool_failure.cmake)

ava_add_cli_test(ava_cli.headless_performance_smoke cli_headless_performance_smoke.cmake FAKE_PROVIDER)

ava_add_cli_test(ava_cli.headless_e2e_model_smoke cli_headless_e2e_model_smoke.cmake FAKE_PROVIDER TIMEOUT 60)

add_test(
  NAME ava_cli.headless_rpc_bash_process_cleanup
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_PROVIDER_EXE=$<TARGET_FILE:ava_fake_provider_server>
          -DAVA_PYTHON=${Python3_EXECUTABLE}
          -DAVA_FAKE_PROVIDER_PY=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider.py
          -DAVA_FAKE_PROVIDER_SH=${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_shell.sh
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-bash-process-cleanup
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_bash_process_cleanup.cmake)
set_tests_properties(ava_cli.headless_rpc_bash_process_cleanup PROPERTIES TIMEOUT 75)

add_test(
  NAME ava_cli.headless_rpc_cancel
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-cancel
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_cancel.cmake)

add_test(
  NAME ava_cli.headless_rpc_error_recovery
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-error-recovery
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_error_recovery.cmake)

add_test(
  NAME ava_cli.headless_rpc_mcp_commands
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_FAKE_MCP_SERVER_EXE=$<TARGET_FILE:ava_fake_mcp_server>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-mcp-commands
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_mcp_commands.cmake)

ava_add_cli_test(ava_cli.headless_rpc_command_registry cli_headless_rpc_command_registry.cmake FAKE_PROVIDER FAKE_MCP)

add_test(
  NAME ava_cli.headless_rpc_plugin_commands
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-plugin-commands
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_plugin_commands.cmake)

add_test(
  NAME ava_cli.headless_rpc_sample_plugin
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-sample-plugin
          -DAVA_SAMPLE_TODO_PLUGIN_DIR=${CMAKE_SOURCE_DIR}/examples/plugins/todo
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_sample_plugin.cmake)

add_test(
  NAME ava_cli.headless_rpc_mcp_config_errors
  COMMAND ${CMAKE_COMMAND}
          -DAVA_EXE=$<TARGET_FILE:ava>
          -DAVA_CLI_TEST_ROOT=${CMAKE_BINARY_DIR}/cli-headless-rpc-mcp-config-errors
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_rpc_mcp_config_errors.cmake)

add_test(
  NAME ava_build.ctags_json_detection
  COMMAND ${CMAKE_COMMAND}
          -DAVA_SOURCE_DIR=${CMAKE_SOURCE_DIR}
          -DAVA_TEST_ROOT=${CMAKE_BINARY_DIR}/ctags-json-detection
          -P ${CMAKE_CURRENT_SOURCE_DIR}/ctags_json_detection_test.cmake)

find_package(Python3 COMPONENTS Interpreter QUIET)
if(AVA_ENABLE_ACPX_INTEROP AND NOT Python3_Interpreter_FOUND)
  message(FATAL_ERROR "AVA_ENABLE_ACPX_INTEROP requires Python 3 for the bounded launcher")
endif()
if(Python3_Interpreter_FOUND)
  # Each invocation owns its inherited gate descriptors, so this test has no
  # shared fixture and does not require RUN_SERIAL.
  add_test(
    NAME ava_tests.process_gate
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/process_gate_test.py
            --peer $<TARGET_FILE:ava_process_gate_peer>)
  set_tests_properties(ava_tests.process_gate PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.test_timing_trace
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test_timing_trace_test.py)
  set_tests_properties(ava_tests.test_timing_trace PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.fake_provider_owner
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/fake_provider_test.py
            --provider $<TARGET_FILE:ava_fake_provider_server>)
  set_tests_properties(ava_tests.fake_provider_owner PROPERTIES TIMEOUT 30 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_cli.headless_parallel_read_search_tools
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/cli_headless_parallel_read_search_tools_test.py
            --ava $<TARGET_FILE:ava>
            --fake-provider $<TARGET_FILE:ava_fake_provider_server>
            --source ${CMAKE_SOURCE_DIR})
  set_tests_properties(ava_cli.headless_parallel_read_search_tools PROPERTIES TIMEOUT 60 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.startup_overview_close_wait
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tui_tmux_scenarios/startup_overview_close_wait_test.py)
  set_tests_properties(ava_tests.startup_overview_close_wait PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.sidebar_drawer_reflow_wait
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tui_tmux_scenarios/sidebar_drawer_reflow_wait_test.py)
  set_tests_properties(ava_tests.sidebar_drawer_reflow_wait PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.model_selector_wait
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tui_tmux_scenarios/model_selector_wait_test.py)
  set_tests_properties(ava_tests.model_selector_wait PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.context_report_wait
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tui_tmux_scenarios/context_report_wait_test.py)
  set_tests_properties(ava_tests.context_report_wait PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.terminal_lifecycle_cursor
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tui_terminal_lifecycle_cursor_test.py)
  set_tests_properties(ava_tests.terminal_lifecycle_cursor PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.sequencing_wait
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tui_tmux_scenarios/sequencing_wait_test.py)
  set_tests_properties(ava_tests.sequencing_wait PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_benchmark.harness_self_test
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/backend_benchmark_test.py
            --script ${CMAKE_SOURCE_DIR}/scripts/benchmark-backend.py)
  # The original backend checks are kept separate from the longer process
  # harness partition selected by --process-tests below.
  set_tests_properties(ava_benchmark.harness_self_test PROPERTIES
    TIMEOUT 30
    LABELS "benchmark;offline;self-test"
    ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_benchmark.smoke
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/benchmark-backend.py
            --ava $<TARGET_FILE:ava>
            --benchmark-helper $<TARGET_FILE:ava_backend_benchmark_helper>
            --fake-provider $<TARGET_FILE:ava_fake_provider_server>
            --memory-helper ${CMAKE_SOURCE_DIR}/scripts/benchmark-memory.py
            --sample-plugin ${CMAKE_SOURCE_DIR}/examples/plugins/todo
            --suite smoke
            --runs 1
            --output ${CMAKE_BINARY_DIR}/ava-backend-benchmark-smoke.json
            --report ${CMAKE_BINARY_DIR}/ava-backend-benchmark-smoke.md)
  set_tests_properties(ava_benchmark.smoke PROPERTIES
    TIMEOUT 75
    LABELS "benchmark;offline;smoke"
    ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_benchmark.process_harness_self_test
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/backend_benchmark_test.py
            --script ${CMAKE_SOURCE_DIR}/scripts/benchmark-backend.py
            --process-tests)
  set_tests_properties(ava_benchmark.process_harness_self_test PROPERTIES
    TIMEOUT 30
    LABELS "benchmark;process;offline;self-test"
    ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.benchmark_driver
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/backend_benchmark_driver_test.py)
  set_tests_properties(ava_tests.benchmark_driver PROPERTIES TIMEOUT 30
    LABELS "benchmark;offline;self-test;python"
    ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1;AVA_TEST_BUILD_DIR=${CMAKE_BINARY_DIR}")
  # Synthetic cases have private temporary repositories; only the live
  # suite checks out the historical commits, also under its own private seed.
  set_tests_properties(ava_tests.benchmark_driver ava_benchmark.process_harness_self_test PROPERTIES COST 3)

  add_test(NAME ava_benchmark.live_git_self_test
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/backend_benchmark_driver_test.py --live-git-tests)
  set_tests_properties(ava_benchmark.live_git_self_test PROPERTIES
    TIMEOUT 180 COST 30
    LABELS "benchmark;offline;self-test;git-heavy;python"
    ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(NAME ava_benchmark.historical_artifact
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/backend_benchmark_test.py
      --script ${CMAKE_SOURCE_DIR}/scripts/benchmark-backend.py
      BenchmarkHarnessTests.test_historical_v2_artifact_still_validates)
  set_tests_properties(ava_benchmark.historical_artifact PROPERTIES TIMEOUT 15
    LABELS "benchmark;offline;optional;python" ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  set(AVA_BENCHMARK_PROCESS_FIXTURE_ARGS)
  if(TARGET ava_fake_process_child)
    list(APPEND AVA_BENCHMARK_PROCESS_FIXTURE_ARGS --fake-process-child $<TARGET_FILE:ava_fake_process_child>)
  endif()
  add_test(
    NAME ava_benchmark.process_smoke
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/benchmark-backend.py
            --ava $<TARGET_FILE:ava>
            --benchmark-helper $<TARGET_FILE:ava_backend_benchmark_helper>
            ${AVA_BENCHMARK_PROCESS_FIXTURE_ARGS}
            --fake-mcp-server $<TARGET_FILE:ava_fake_mcp_server>
            --fake-lsp-server $<TARGET_FILE:ava_fake_lsp_server>
            --memory-helper ${CMAKE_SOURCE_DIR}/scripts/benchmark-memory.py
            --sample-plugin ${CMAKE_SOURCE_DIR}/examples/plugins/todo
            --runtime-reference HEAD
            --suite process-smoke
            --runs 1
            --output ${CMAKE_BINARY_DIR}/ava-backend-process-smoke.json
            --report ${CMAKE_BINARY_DIR}/ava-backend-process-smoke.md)
  set_tests_properties(ava_benchmark.process_smoke PROPERTIES
    TIMEOUT 120
    LABELS "benchmark;process;offline;smoke"
    ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_debug.generate_print_members
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/generate_print_members_test.py
            --generator ${CMAKE_SOURCE_DIR}/cmake/scripts/generate_print_members.py)
  set_tests_properties(ava_debug.generate_print_members PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.markdown_link_verifier
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/verify_markdown_links_test.py
            --script ${CMAKE_SOURCE_DIR}/scripts/verify-markdown-links.py)
  set_tests_properties(ava_tests.markdown_link_verifier PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.markdown_links_source
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/verify-markdown-links.py
            ${CMAKE_SOURCE_DIR}
            --source-tree)
  set_tests_properties(ava_tests.markdown_links_source PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.documentation_structure_checker
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/verify_documentation_structure_test.py
            --script ${CMAKE_SOURCE_DIR}/scripts/verify-documentation-structure.py)
  set_tests_properties(ava_tests.documentation_structure_checker PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.documentation_structure_source
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/verify-documentation-structure.py
            ${CMAKE_SOURCE_DIR})
  set_tests_properties(ava_tests.documentation_structure_source PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.assert_comments_checker
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/verify_assert_comments_test.py
            --script ${CMAKE_SOURCE_DIR}/scripts/verify-assert-comments.py)
  set_tests_properties(ava_tests.assert_comments_checker PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.assert_comments_source
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/verify-assert-comments.py
            ${CMAKE_SOURCE_DIR})
  set_tests_properties(ava_tests.assert_comments_source PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.module_dependency_rules
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/module_dependency_rules_test.py
            --source ${CMAKE_SOURCE_DIR}
            --policy ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/module_dependency_rules.json)
  set_tests_properties(ava_tests.module_dependency_rules PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.module_dependency_rules_self_test
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/module_dependency_rules_test.py
            --self-test)
  set_tests_properties(ava_tests.module_dependency_rules_self_test PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.frontend_state_boundary
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/frontend_state_boundary_test.py
            --source ${CMAKE_SOURCE_DIR})
  set_tests_properties(ava_tests.frontend_state_boundary PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.frontend_state_boundary_self_test
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/frontend_state_boundary_test.py
            --self-test)
  set_tests_properties(ava_tests.frontend_state_boundary_self_test PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.test_timeout_policy
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/test_timeout_policy_test.py
            --helper ${CMAKE_CURRENT_SOURCE_DIR}/test_timeout_policy.cmake
            --cmake ${CMAKE_COMMAND})
  set_tests_properties(ava_tests.test_timeout_policy PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.junit_summary
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/summarize_test_results_test.py
            --script ${CMAKE_SOURCE_DIR}/scripts/summarize-test-results.py)
  set_tests_properties(ava_tests.junit_summary PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  find_program(AVA_NINJA_EXECUTABLE NAMES ninja DOC "Ninja executable used by the C++ module-flag guard fixture test")
  if(AVA_NINJA_EXECUTABLE)
    add_test(
      NAME ava_build.no_cxx_module_flags_guard
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/guard_no_cxx_modules_test.py
              --script ${CMAKE_SOURCE_DIR}/scripts/guard-no-cxx-modules.sh
              --ninja ${AVA_NINJA_EXECUTABLE})
    set_tests_properties(ava_build.no_cxx_module_flags_guard PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  endif()

  add_test(
    NAME ava_tests.curl_transport_static_contract
    COMMAND ${CMAKE_COMMAND}
            -DAVA_CURL_TRANSPORT_SOURCE=${CMAKE_SOURCE_DIR}/src/ava/http/curl_transport.cpp
            -DAVA_CURL_TRANSPORT_HEADER=${CMAKE_SOURCE_DIR}/src/ava/http/curl_transport.h
            -P ${CMAKE_CURRENT_SOURCE_DIR}/curl_transport_static_contract.cmake)
  set_tests_properties(ava_tests.curl_transport_static_contract PROPERTIES TIMEOUT 15)

  add_test(
    NAME ava_tests.clipboard_image_static_contract
    COMMAND ${CMAKE_COMMAND}
            -DAVA_CLIPBOARD_IMAGE_SOURCE=${CMAKE_SOURCE_DIR}/src/ava/app/clipboard_image.cpp
            -DAVA_CLIPBOARD_IMAGE_HEADER=${CMAKE_SOURCE_DIR}/src/ava/app/clipboard_image.h
            -DAVA_INTERACTIVE_TUI_SOURCE=${CMAKE_SOURCE_DIR}/src/ava/app/tui/interactive_tui.cpp
            -P ${CMAKE_CURRENT_SOURCE_DIR}/clipboard_image_static_contract.cmake)
  set_tests_properties(ava_tests.clipboard_image_static_contract PROPERTIES TIMEOUT 15)

  # Negative fixtures exercise the real scanners against private source mutations.
  foreach(_ava_contract IN ITEMS curl_transport clipboard_image)
    if(_ava_contract STREQUAL "curl_transport")
      set(_ava_contract_directory http)
    else()
      set(_ava_contract_directory app)
    endif()
    add_test(NAME ava_tests.${_ava_contract}_static_contract_negative
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_process_static_contract_test.py
        --cmake ${CMAKE_COMMAND} --family ${_ava_contract}
        --scanner ${CMAKE_CURRENT_SOURCE_DIR}/${_ava_contract}_static_contract.cmake
        --source ${CMAKE_SOURCE_DIR}/src/ava/${_ava_contract_directory}/${_ava_contract}.cpp
        --header ${CMAKE_SOURCE_DIR}/src/ava/${_ava_contract_directory}/${_ava_contract}.h
        --tui ${CMAKE_SOURCE_DIR}/src/ava/app/tui/interactive_tui.cpp)
    set_tests_properties(ava_tests.${_ava_contract}_static_contract_negative PROPERTIES
      TIMEOUT 30 LABELS "process;self-test;python" ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  endforeach()

  add_test(
    NAME ava_tests.plugin_runner_static_contract
    COMMAND ${CMAKE_COMMAND}
            -DAVA_PLUGIN_RUNNER_DIR=${CMAKE_SOURCE_DIR}/src/ava/plugin
            -DAVA_PLUGIN_CMAKE=${CMAKE_SOURCE_DIR}/src/ava/plugin/CMakeLists.txt
            -P ${CMAKE_CURRENT_SOURCE_DIR}/plugin_runner_static_contract.cmake)
  set_tests_properties(ava_tests.plugin_runner_static_contract PROPERTIES TIMEOUT 15)

  add_test(
    NAME ava_tests.plugin_runner_static_contract_negative
    COMMAND ${CMAKE_COMMAND}
            -DAVA_PLUGIN_RUNNER_SCANNER=${CMAKE_CURRENT_SOURCE_DIR}/plugin_runner_static_contract.cmake
            -DAVA_PLUGIN_RUNNER_NEGATIVE_ROOT=${CMAKE_BINARY_DIR}/plugin-runner-scanner-negative
            -P ${CMAKE_CURRENT_SOURCE_DIR}/plugin_runner_static_contract_negative.cmake)
  set_tests_properties(ava_tests.plugin_runner_static_contract_negative PROPERTIES TIMEOUT 15)

  add_test(
    NAME ava_tests.mcp_stdio_static_contract
    COMMAND ${CMAKE_COMMAND}
            -DAVA_MCP_STDIO_DIR=${CMAKE_SOURCE_DIR}/src/ava/mcp
            -DAVA_MCP_CMAKE=${CMAKE_SOURCE_DIR}/src/ava/mcp/CMakeLists.txt
            -P ${CMAKE_CURRENT_SOURCE_DIR}/mcp_stdio_static_contract.cmake)
  set_tests_properties(ava_tests.mcp_stdio_static_contract PROPERTIES TIMEOUT 15)

  add_test(
    NAME ava_tests.mcp_stdio_static_contract_negative
    COMMAND ${CMAKE_COMMAND}
            -DAVA_MCP_STDIO_SCANNER=${CMAKE_CURRENT_SOURCE_DIR}/mcp_stdio_static_contract.cmake
            -DAVA_MCP_STDIO_NEGATIVE_ROOT=${CMAKE_BINARY_DIR}/mcp-stdio-scanner-negative
            -P ${CMAKE_CURRENT_SOURCE_DIR}/mcp_stdio_static_contract_negative.cmake)
  set_tests_properties(ava_tests.mcp_stdio_static_contract_negative PROPERTIES TIMEOUT 15)

  add_test(
    NAME ava_cli.doctor_support
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/doctor_support_cli_test.py
            --ava $<TARGET_FILE:ava>
            --root ${CMAKE_BINARY_DIR}/doctor-support-cli)
  set_tests_properties(ava_cli.doctor_support PROPERTIES TIMEOUT 30 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_cli.runtime_diagnostics
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/runtime_diagnostics_cli_test.py
            --ava $<TARGET_FILE:ava>
            --root ${CMAKE_BINARY_DIR}/runtime-diagnostics-cli)
  set_tests_properties(ava_cli.runtime_diagnostics PROPERTIES TIMEOUT 30 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_build.parallel_test_runner
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/parallel_test_runner_test.py
            --script ${CMAKE_SOURCE_DIR}/scripts/run-tests.sh
            --build-script ${CMAKE_SOURCE_DIR}/scripts/build.sh
            --root ${CMAKE_BINARY_DIR}/parallel-test-runner)
  set_tests_properties(ava_build.parallel_test_runner PROPERTIES TIMEOUT 60 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.session_read_authority_inventory
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/session_read_authority_inventory_test.py
            --source ${CMAKE_SOURCE_DIR})
  set_tests_properties(ava_tests.session_read_authority_inventory PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.plugin_ui_authority_inventory
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/plugin_ui_authority_inventory_test.py
            --source ${CMAKE_SOURCE_DIR})
  set_tests_properties(ava_tests.plugin_ui_authority_inventory PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.session_reference_inventory
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/session_reference_inventory_test.py
            --source ${CMAKE_SOURCE_DIR})
  set_tests_properties(ava_tests.session_reference_inventory PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.acp_interop_manifest
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/acp_interop_manifest_test.py
            --source ${CMAKE_SOURCE_DIR})
  set_tests_properties(ava_tests.acp_interop_manifest PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1" LABELS "acp;interop;offline")

  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Each scenario owns a private fixture tree. Let CTest overlap independent
    # startup and shutdown waits within the caller's existing parallelism limit.
    foreach(scenario IN ITEMS display startup_exit file_limit capture_limit cancellation_gate missing_request)
      add_test(NAME ava_tests.live_acp_dogfood_launcher.${scenario}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/live_acp_dogfood_test.py
                --source ${CMAKE_SOURCE_DIR} --scenario ${scenario})
      set_tests_properties(ava_tests.live_acp_dogfood_launcher.${scenario} PROPERTIES
        TIMEOUT 30 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1" LABELS "acp;interop;offline")
    endforeach()

    foreach(scenario IN ITEMS checks model_signal coding_signal)
      add_test(NAME ava_tests.live_dogfood_launchers.${scenario}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/live_dogfood_launcher_test.py
                --source ${CMAKE_SOURCE_DIR} --scenario ${scenario})
      set_tests_properties(ava_tests.live_dogfood_launchers.${scenario} PROPERTIES
        TIMEOUT 30 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1" LABELS "provider;offline")
    endforeach()
  endif()

  if(AVA_ENABLE_ACPX_INTEROP)
    if(NOT AVA_NODE_EXECUTABLE)
      message(FATAL_ERROR "AVA_ENABLE_ACPX_INTEROP requires exact Node.js 24.13.1")
    endif()
    add_test(
      NAME ava_cli.acpx_interop
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/acp-acpx/interop.py
              --ava $<TARGET_FILE:ava>
              --fake-provider $<TARGET_FILE:ava_fake_provider_server>
              --node ${AVA_NODE_EXECUTABLE}
              --acpx ${CMAKE_CURRENT_SOURCE_DIR}/acp-acpx/node_modules/.bin/acpx
              --root ${CMAKE_BINARY_DIR}/acpx-interop)
    set_tests_properties(ava_cli.acpx_interop PROPERTIES TIMEOUT 40 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1" LABELS "acp;interop;acpx;opt-in")
  endif()

  add_test(
    NAME ava_tests.acp_support_manifest
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/acp_support_manifest_test.py
            --source ${CMAKE_SOURCE_DIR})
  set_tests_properties(ava_tests.acp_support_manifest PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_cli.acp_subprocess
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/acp_subprocess_test.py
            --ava $<TARGET_FILE:ava>
            --fake-provider $<TARGET_FILE:ava_fake_provider_server>
            --fake-mcp $<TARGET_FILE:ava_fake_mcp_server>
            --root ${CMAKE_BINARY_DIR}/acp-subprocess)
  set_tests_properties(ava_cli.acp_subprocess PROPERTIES TIMEOUT 60 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_cli.rpc_parser_subprocess
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/rpc_parser_subprocess_test.py
            --ava $<TARGET_FILE:ava>
            --root ${CMAKE_BINARY_DIR}/rpc-parser-subprocess)
  set_tests_properties(ava_cli.rpc_parser_subprocess PROPERTIES TIMEOUT 20 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_cli.interactive_startup
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/interactive_cli_test.py
            --ava $<TARGET_FILE:ava>
            --root ${CMAKE_BINARY_DIR}/interactive-cli)
  set_tests_properties(ava_cli.interactive_startup PROPERTIES TIMEOUT 30 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1" LABELS "interactive;offline")

  if(UNIX)
    add_test(
      NAME ava_cli.interactive_pty
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/interactive_pty_test.py
              --ava $<TARGET_FILE:ava>
              --root ${CMAKE_BINARY_DIR}/interactive-pty)
    set_tests_properties(
      ava_cli.interactive_pty
      PROPERTIES TIMEOUT 30 TIMEOUT_SIGNAL_NAME SIGTERM TIMEOUT_SIGNAL_GRACE_PERIOD 10 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1" LABELS "interactive;pty;offline")
  endif()

  add_test(
    NAME ava_tests.rpc_contract_manifest
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/rpc_contract_manifest_test.py
            --source ${CMAKE_SOURCE_DIR}
            --ava $<TARGET_FILE:ava>)
  set_tests_properties(ava_tests.rpc_contract_manifest PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tests.rpc_python_client
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/rpc_client_tests.py
            --source ${CMAKE_SOURCE_DIR})
  set_tests_properties(ava_tests.rpc_python_client PROPERTIES TIMEOUT 15 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_cli.rpc_python_client_e2e
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/rpc_client_e2e.py
            --ava $<TARGET_FILE:ava>
            --fake-provider $<TARGET_FILE:ava_fake_provider_server>
            --source ${CMAKE_SOURCE_DIR}
            --root ${CMAKE_BINARY_DIR}/rpc-python-client-e2e)
  set_tests_properties(ava_cli.rpc_python_client_e2e PROPERTIES TIMEOUT 45 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_release.provenance
    COMMAND ${CMAKE_COMMAND} -E env
            PYTHONDONTWRITEBYTECODE=1
            AVA_RELEASE_TEST_BINARY=$<TARGET_FILE:ava>
            ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/release_provenance_tests.py)
  set_tests_properties(ava_release.provenance PROPERTIES TIMEOUT 15 SKIP_RETURN_CODE 77)

  add_test(
    NAME ava_release.install_component
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/install_component_tests.py
            --cmake ${CMAKE_COMMAND}
            --source ${CMAKE_SOURCE_DIR}
            --ava $<TARGET_FILE:ava>
            --build ${CMAKE_BINARY_DIR})
  set_tests_properties(ava_release.install_component PROPERTIES TIMEOUT 75 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Keep the exact candidate selector comprehensive without running every
    # publication check a second time in the full suite.
    add_test(NAME ava_release.candidate_contract
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/release_candidate_tests.py CandidateTests InspectionTests)
    set_tests_properties(ava_release.candidate_contract PROPERTIES TIMEOUT 120
      FIXTURES_REQUIRED ava_draft_checks ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
    add_test(NAME ava_release.publication_dry_run
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/release_candidate_tests.py DraftTests)
    set_tests_properties(ava_release.publication_dry_run PROPERTIES TIMEOUT 30
      FIXTURES_SETUP ava_draft_checks ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
    if(AVA_RELEASE_ARTIFACT)
      set_property(TEST ava_release.candidate_contract APPEND PROPERTY
        ENVIRONMENT "AVA_RELEASE_TEST_BINARY=$<TARGET_FILE:ava>")
      add_test(NAME ava_release.artifact_inspection
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/inspect-linux-artifact.py $<TARGET_FILE:ava>)
      set_tests_properties(ava_release.artifact_inspection PROPERTIES TIMEOUT 60)
    endif()
    # The exact package_linux selector must still run every check. CTest
    # schedules the independent prerequisites together before publication.
    foreach(_section IN ITEMS cleanup archive paths inputs snapshots publication)
      if(_section STREQUAL "publication")
        set(_package_test ava_release.package_linux)
      else()
        set(_package_test ava_release.package_linux.${_section})
      endif()
      add_test(NAME ${_package_test}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/package_linux_tests.py
          --script ${CMAKE_SOURCE_DIR}/scripts/package-linux.sh
          --ava $<TARGET_FILE:ava> --fake-provider $<TARGET_FILE:ava_fake_provider_server>
          --repo ${CMAKE_SOURCE_DIR} --build-dir ${CMAKE_BINARY_DIR} --section ${_section})
      # Let each harness unwind its owned processes and workspace before CTest escalates.
      set_tests_properties(${_package_test} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 240
        TIMEOUT_SIGNAL_NAME SIGTERM TIMEOUT_SIGNAL_GRACE_PERIOD 10
        LABELS "release;package;process-heavy;offline;python" ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
      if(_section STREQUAL "publication")
        set_property(TEST ${_package_test} PROPERTY FIXTURES_REQUIRED ava_package_checks)
      else()
        set_property(TEST ${_package_test} PROPERTY FIXTURES_SETUP ava_package_checks)
      endif()
    endforeach()
    add_test(NAME ava_release.package_timeout_cleanup
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/package_linux_tests.py
        --script ${CMAKE_SOURCE_DIR}/scripts/package-linux.sh
        --ava $<TARGET_FILE:ava> --fake-provider $<TARGET_FILE:ava_fake_provider_server>
        --repo ${CMAKE_SOURCE_DIR} --build-dir ${CMAKE_BINARY_DIR} --timeout-cleanup-self-test)
    set_tests_properties(ava_release.package_timeout_cleanup PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 45
      TIMEOUT_SIGNAL_NAME SIGTERM TIMEOUT_SIGNAL_GRACE_PERIOD 10
      LABELS "release;package;process;self-test;offline;python" ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  endif()

  set(AVA_TUI_TEST_BASE "${CMAKE_BINARY_DIR}" CACHE PATH "Private terminal evidence base (keep AF_UNIX paths short)")
  set(AVA_TUI_TMUX_SMOKE_SCENARIOS
    suspend_resume
    keybind_conflict
    theme_env
    theme_persisted
    nested_settings_preview
    startup_overview
    active_run
    restore_followup
    streaming_scroll
    mermaid
    transcript_search
    transcript_selection
    subagents_dialog
    branch_summary
    main_startup_trust_keybinds
    main_models_selectors
    main_editor_input
    main_slash_completions
    main_permission_flow
    main_question_flow
    main_session_mgmt
    main_paste_scrollback_attach
    plugin_ui)
  foreach(AVA_TUI_TMUX_SMOKE_SCENARIO IN LISTS AVA_TUI_TMUX_SMOKE_SCENARIOS)
    add_test(
      NAME ava_tui.tmux_smoke_${AVA_TUI_TMUX_SMOKE_SCENARIO}
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/tui_tmux_smoke.py
              --scenario ${AVA_TUI_TMUX_SMOKE_SCENARIO}
              --ava $<TARGET_FILE:ava>
              --fake-provider $<TARGET_FILE:ava_fake_provider_server>
              --fake-mermaid-helper $<TARGET_FILE:ava_fake_mermaid_helper>
              --root ${AVA_TUI_TEST_BASE}/tui-tmux-smoke/${AVA_TUI_TMUX_SMOKE_SCENARIO})
    set_tests_properties(
      ava_tui.tmux_smoke_${AVA_TUI_TMUX_SMOKE_SCENARIO}
      PROPERTIES
        SKIP_RETURN_CODE 77
        TIMEOUT 60
        TIMEOUT_SIGNAL_NAME SIGTERM
        TIMEOUT_SIGNAL_GRACE_PERIOD 10
        LABELS "tui;tmux;smoke;opt-in"
        ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  endforeach()

  add_test(
    NAME ava_tui.kitty_image_smoke
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tui_kitty_image_smoke.py
            --protocol kitty
            --ava $<TARGET_FILE:ava>
            --root ${CMAKE_BINARY_DIR}/tui-kitty-image-smoke)
  set_tests_properties(
    ava_tui.kitty_image_smoke
    PROPERTIES
      SKIP_RETURN_CODE 77
      TIMEOUT 35
      LABELS "tui;pty;graphics;kitty;smoke;opt-in"
      ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tui.iterm2_image_smoke
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tui_kitty_image_smoke.py
            --protocol iterm2
            --ava $<TARGET_FILE:ava>
            --root ${CMAKE_BINARY_DIR}/tui-iterm2-image-smoke)
  set_tests_properties(
    ava_tui.iterm2_image_smoke
    PROPERTIES
      SKIP_RETURN_CODE 77
      TIMEOUT 35
      LABELS "tui;pty;graphics;iterm2;smoke;opt-in"
      ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tui.terminal_lifecycle_smoke
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tui_terminal_lifecycle_smoke.py
            --ava $<TARGET_FILE:ava>
            --root ${CMAKE_BINARY_DIR}/tui-terminal-lifecycle-smoke)
  set_tests_properties(
    ava_tui.terminal_lifecycle_smoke
    PROPERTIES
      SKIP_RETURN_CODE 77
      TIMEOUT 75
      LABELS "tui;pty;terminal-lifecycle;smoke;opt-in"
      ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  add_test(
    NAME ava_tui.osc8_smoke
    COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tui_osc8_smoke.py
            --ava $<TARGET_FILE:ava>
            --fake-provider $<TARGET_FILE:ava_fake_provider_server>
            --root ${CMAKE_BINARY_DIR}/tui-osc8-smoke)
  set_tests_properties(
    ava_tui.osc8_smoke
    PROPERTIES
      SKIP_RETURN_CODE 77
      TIMEOUT 60
      LABELS "tui;pty;osc8;osc52;smoke;opt-in"
      ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")

  if(OptionEnableLibcwd)
    # The debug-printer coverage check requires the `ctags-json` target and the generated tags.json,
    # both of which only exist when libcwd debug support is enabled (OptionEnableLibcwd).
    # It rebuilds ctags-json to guarantee a fresh tags.json, then asserts that no src/ava/ header
    # type is missing a print_members opt-in/opt-out marker, printing any offenders on failure.
    add_test(
      NAME ava_debug.print_members_coverage
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/print_members_coverage_test.py
              --source-dir ${CMAKE_SOURCE_DIR}
              --build-dir ${CMAKE_BINARY_DIR})
    set_tests_properties(ava_debug.print_members_coverage PROPERTIES TIMEOUT 60)
  endif()
endif()

if(OptionEnableLibcwd)
  # The print_members_format suite relies on libcwd-backed machinery (ava_debug, CWDEBUG),
  # so it is only registered when libcwd is effectively enabled.
  add_test(
    NAME ava_debug.print_members_format
    COMMAND ava_tests debug)
  set_tests_properties(ava_debug.print_members_format PROPERTIES
    ENVIRONMENT "LIBCWD_NO_STARTUP_MSGS=1;AVA_NO_DEBUG_OUTPUT=1")

  if(Python3_Interpreter_FOUND)
    add_test(
      NAME ava_debug.libcwd_output_routing
      COMMAND ${Python3_EXECUTABLE}
              ${CMAKE_CURRENT_SOURCE_DIR}/libcwd_debug_output_test.py
              --ava $<TARGET_FILE:ava_tests>
              --ava-exe $<TARGET_FILE:ava>)
    set_tests_properties(ava_debug.libcwd_output_routing PROPERTIES
      TIMEOUT 120
      TIMEOUT_SIGNAL_NAME SIGTERM
      TIMEOUT_SIGNAL_GRACE_PERIOD 10
      ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1;LIBCWD_NO_STARTUP_MSGS=1")
  endif()
endif()

# Existing integration providers use exact finite response scripts. Automatic
# title generation has dedicated fake-transport coverage and must not consume
# those scripts or make any external provider call during ordinary CTest runs.
get_property(AVA_REGISTERED_TESTS DIRECTORY PROPERTY TESTS)
if(AVA_REGISTERED_TESTS)
  set_property(TEST ${AVA_REGISTERED_TESTS} APPEND PROPERTY ENVIRONMENT "AVA_SESSION_TITLES=off")
  # A developer's AVA_DEBUG_TERMINAL must not make test-launched `ava` processes
  # open a terminal window and wait for a debugger; an empty value disables it.
  set_property(TEST ${AVA_REGISTERED_TESTS} APPEND PROPERTY ENVIRONMENT "AVA_DEBUG_TERMINAL=")
  foreach(_ava_test IN LISTS AVA_REGISTERED_TESTS)
    # One canonical identity tells any child `ava` process both that it is
    # running under CTest and which per-test libcwd filename it must use.
    set_property(TEST ${_ava_test} APPEND PROPERTY ENVIRONMENT "AVA_TEST_NAME=${_ava_test}")
  endforeach()
endif()

# ava_cli.* and ava_tui.* drive the real `ava` binary (cmake -P shell drivers
# or python harnesses). Give them the same libcwd-suppression pair ava_tests.*
# gets above so ava::app::debug_init() skips NAMESPACE_DEBUG::init() and cannot
# emit on the stdout/stderr those tests parse. The pair is inherited by the
# cmake driver processes (and thus their `ava` child) and by python harnesses
# that start from os.environ.copy(). ava_debug.libcwd_output_routing is
# deliberately excluded: it runs libcwd_debug_output_test.py, which exercises
# debug-output routing and must not suppress it.
set(AVA_AVA_LAUNCHING_TESTS "")
foreach(_ava_test IN LISTS AVA_REGISTERED_TESTS)
  if(_ava_test MATCHES "^(ava_cli\\.|ava_tui\\.)")
    list(APPEND AVA_AVA_LAUNCHING_TESTS "${_ava_test}")
  endif()
endforeach()
if(AVA_AVA_LAUNCHING_TESTS)
  set_property(TEST ${AVA_AVA_LAUNCHING_TESTS} APPEND PROPERTY ENVIRONMENT "LIBCWD_NO_STARTUP_MSGS=1;AVA_NO_DEBUG_OUTPUT=1")
endif()

# Keep scheduling priorities and workload labels descriptive without reserving
# a fixed share of every host. Resource locks are reserved for genuinely shared
# fixtures; ordinary smoke and lifecycle suites remain eligible for parallel work.
foreach(_ava_test IN LISTS AVA_REGISTERED_TESTS)
  if(_ava_test MATCHES "^ava_tests\\.")
    set_property(TEST ${_ava_test} PROPERTY SKIP_RETURN_CODE 77)
  endif()
  if(_ava_test MATCHES "^(ava_tui\\.|ava_tests\\.(tui_|terminal_))")
    # Schedule the longest terminal scenarios early on fresh build trees.
    if(_ava_test MATCHES "^ava_tui\\.tmux_smoke_(main_startup_trust_keybinds|main_session_mgmt|main_permission_flow|active_run)$")
      set_tests_properties(${_ava_test} PROPERTIES COST 12)
    elseif(_ava_test MATCHES "^ava_tui\\.tmux_smoke_")
      set_tests_properties(${_ava_test} PROPERTIES COST 4)
    endif()
    get_property(_ava_terminal_timeout_set TEST ${_ava_test} PROPERTY TIMEOUT SET)
    if(NOT _ava_terminal_timeout_set)
      set_property(TEST ${_ava_test} PROPERTY TIMEOUT 120)
    endif()
    continue()
  endif()
  if(_ava_test STREQUAL "ava_tests.provider_live_smoke")
    set_property(TEST ${_ava_test} APPEND PROPERTY LABELS "provider;optional;network")
  else()
    set_property(TEST ${_ava_test} APPEND PROPERTY LABELS offline)
  endif()
  if(_ava_test MATCHES "^ava_cli\\.")
    set_property(TEST ${_ava_test} APPEND PROPERTY LABELS cli)
  elseif(_ava_test MATCHES "^ava_release\\.")
    set_property(TEST ${_ava_test} APPEND PROPERTY LABELS release)
  elseif(_ava_test MATCHES "^ava_build\\.")
    set_property(TEST ${_ava_test} APPEND PROPERTY LABELS infrastructure)
  elseif(_ava_test MATCHES "^ava_tests\\.")
    set_property(TEST ${_ava_test} APPEND PROPERTY LABELS backend)
  endif()
  get_property(_ava_environment TEST ${_ava_test} PROPERTY ENVIRONMENT)
  if("PYTHONDONTWRITEBYTECODE=1" IN_LIST _ava_environment)
    set_property(TEST ${_ava_test} APPEND PROPERTY LABELS python)
  endif()
  if(_ava_test STREQUAL "ava_build.parallel_test_runner")
    set_tests_properties(${_ava_test} PROPERTIES SKIP_RETURN_CODE 77 COST 8)
    set_property(TEST ${_ava_test} APPEND PROPERTY LABELS "process;self-test")
  endif()
  if(_ava_test MATCHES "^ava_cli\\.headless_")
    set_tests_properties(${_ava_test} PROPERTIES COST 5)
  endif()
  # Use explicit priorities even on an existing tree: CTest's recorded
  # averages can lag after a suite is split or its waits change. COST does
  # not reserve extra job slots.
  if(_ava_test MATCHES "^ava_release\\.package_linux($|\\.)" OR _ava_test STREQUAL "ava_tests.session")
    set_tests_properties(${_ava_test} PROPERTIES COST 12)
  elseif(_ava_test MATCHES "^ava_tests\\.(mermaid_render|agent_loop|app_runtime|subagent_coordinator|branch_summary_coordinator|plugin_ui)$"
      OR _ava_test MATCHES "^ava_release\\.(candidate_contract|publication_dry_run|package_timeout_cleanup)$"
      OR _ava_test STREQUAL "ava_debug.libcwd_output_routing")
    # These multi-second integration tests otherwise start behind the
    # short source checks and leave cores idle at the end of the run.
    set_tests_properties(${_ava_test} PROPERTIES COST 6)
  endif()
  if(_ava_test MATCHES "^ava_tests\\.(process_|(acp|curl_transport_process|clipboard_image_process|mcp|lsp)($|\\.)|plugin_runner_process$|tools$|plugin$|app_rpc$)"
      OR _ava_test STREQUAL "ava_cli.headless_rpc_bash_process_cleanup")
    set_tests_properties(${_ava_test} PROPERTIES COST 10)
    set_property(TEST ${_ava_test} APPEND PROPERTY LABELS "process;process-heavy;load-sensitive")
  endif()
  if(_ava_test MATCHES "^ava_benchmark\\.")
    set_tests_properties(${_ava_test} PROPERTIES SKIP_RETURN_CODE 77)
  endif()
  if(_ava_test MATCHES "^ava_benchmark\\.(process_smoke|smoke)$")
    set_tests_properties(${_ava_test} PROPERTIES COST 20
      TIMEOUT_SIGNAL_NAME SIGTERM TIMEOUT_SIGNAL_GRACE_PERIOD 10)
    set_property(TEST ${_ava_test} APPEND PROPERTY LABELS "process-heavy;load-sensitive")
  endif()
endforeach()

# Apply the finite default per-test TIMEOUT (60s) to every registered test
# without an explicit limit, then the configure-time AVA_DEBUG_NO_TIMEOUT
# debug override. Both layers live in test_timeout_policy.cmake so the
# focused ava_tests.test_timeout_policy self-test exercises the real policy;
# see that file for the debug-knob semantics and rationale.
ava_apply_test_timeout_policy(${AVA_REGISTERED_TESTS})
