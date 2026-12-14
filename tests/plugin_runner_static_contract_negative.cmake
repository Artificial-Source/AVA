if(NOT DEFINED AVA_PLUGIN_RUNNER_SCANNER OR NOT DEFINED AVA_PLUGIN_RUNNER_NEGATIVE_ROOT)
  message(FATAL_ERROR "plugin runner scanner self-test requires scanner and scratch paths")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/process_authority_static_contract_negative_fixture.cmake")
check_process_authority_scanner(
  "${AVA_PLUGIN_RUNNER_SCANNER}" "${AVA_PLUGIN_RUNNER_NEGATIVE_ROOT}" "plugin runner"
  AVA_PLUGIN_RUNNER_DIR AVA_PLUGIN_CMAKE runner runner_process Plugin make_plugin_environment_v1)
