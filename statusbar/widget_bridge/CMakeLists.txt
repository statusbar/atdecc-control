# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT

statusbar_add_module(
  NAME
  widget_bridge
  SOURCES
  clock_domains.cpp
  connection_model.cpp
  galaxy_widget_labels.cpp
  offline_scenes.cpp
  offline_service.cpp
  widget_bridge.cpp
  widget_bridge_options.cpp
  widget_controls.cpp
  widget_json.cpp
  DEPS
  statusbar-galaxy_proxy
  statusbar::atdecc
  statusbar::atdecc_tools
  statusbar::avtp
  statusbar::http
  statusbar::nanoavb
  statusbar::net
  TESTS
  clock_domains_test.cpp
  connection_model_test.cpp
  galaxy_widget_labels_test.cpp
  offline_service_test.cpp
  widget_bridge_options_test.cpp
  widget_bridge_test.cpp
  widget_json_test.cpp
  FUNCTIONAL_TESTS
  offline_scenes_functional_test.cpp
  widget_bridge_functional_test.cpp)

add_executable(widget_bridge_tool
               ${CMAKE_CURRENT_LIST_DIR}/widget_bridge_tool.cpp)
target_link_libraries(widget_bridge_tool PRIVATE statusbar)
set_target_properties(widget_bridge_tool PROPERTIES OUTPUT_NAME
                                                    statusbar-widget-bridge)
# Where the reference web app is installed: the tool serves it when no
# --manifest is given.
set(STATUSBAR_WIDGET_BRIDGE_SITE_DIR
    ${CMAKE_INSTALL_FULL_DATADIR}/statusbar-atdecc-control/widget-bridge-site)
target_compile_definitions(
  widget_bridge_tool
  PRIVATE
    STATUSBAR_WIDGET_BRIDGE_SITE_MANIFEST="${STATUSBAR_WIDGET_BRIDGE_SITE_DIR}/manifest.toml"
)
set_property(GLOBAL APPEND PROPERTY STATUSBAR_INSTALL_TARGETS
                                    widget_bridge_tool)

# The reference web app (PLAN §12.5), installed so a deployed node can serve it
# directly: statusbar-widget-bridge eth0 \ --manifest
# /usr/local/share/statusbar-atdecc-control/widget-bridge-site/manifest.toml
if(NOT STATUSBAR_AGGREGATE_BUILD)
  install(
    FILES ${CMAKE_CURRENT_LIST_DIR}/site/index.html
          ${CMAKE_CURRENT_LIST_DIR}/site/manifest.toml
    DESTINATION
      ${CMAKE_INSTALL_DATADIR}/statusbar-atdecc-control/widget-bridge-site
    COMPONENT runtime)
endif()

# On a Mac the bridge runs as a launchd agent of the user logged in;
# statusbar-widget-bridge-agent installs and removes it.
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND NOT STATUSBAR_AGGREGATE_BUILD)
  install(
    PROGRAMS
      ${CMAKE_CURRENT_LIST_DIR}/../../packaging/macos/statusbar-widget-bridge-agent
    DESTINATION ${CMAKE_INSTALL_BINDIR}
    COMPONENT runtime)
endif()

# The agent script against a scratch LaunchAgents directory and a stand-in
# launchctl. It needs no launchd, so it runs on every system.
add_test(
  NAME statusbar/widget_bridge/bridge_agent
  COMMAND
    sh "${CMAKE_CURRENT_LIST_DIR}/../../packaging/test/bridge_agent_test.sh"
    "${CMAKE_CURRENT_LIST_DIR}/../..")
