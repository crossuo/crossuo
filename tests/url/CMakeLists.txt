# SPDX-License-Identifier: AGPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CrossUO Team

#
# url safety tests (IsSafeWebUrl / WebLinkFromInput in src/UrlSafety.h)
#
set(PROJECT_NAME url_tests)
project(${PROJECT_NAME})

add_executable(${PROJECT_NAME} test_url.cpp)
add_dependencies(${PROJECT_NAME} ${COMMON_PROJECT})
target_link_libraries(${PROJECT_NAME} PUBLIC ${COMMON_PROJECT})
target_include_directories(
  ${PROJECT_NAME}
  PUBLIC ${COMMON_INCLUDE} ${CMAKE_CURRENT_SOURCE_DIR}/../../src
)
