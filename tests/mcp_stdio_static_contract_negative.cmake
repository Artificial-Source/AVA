if(NOT DEFINED AVA_MCP_STDIO_SCANNER OR NOT DEFINED AVA_MCP_STDIO_NEGATIVE_ROOT)
  message(FATAL_ERROR "MCP stdio scanner self-test requires scanner and scratch paths")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/process_authority_static_contract_negative_fixture.cmake")
check_process_authority_scanner(
  "${AVA_MCP_STDIO_SCANNER}" "${AVA_MCP_STDIO_NEGATIVE_ROOT}" "MCP stdio"
  AVA_MCP_STDIO_DIR AVA_MCP_CMAKE stdio_client stdio_client Mcp make_mcp_environment_v1)
