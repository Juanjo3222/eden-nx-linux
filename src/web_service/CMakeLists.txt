# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-FileCopyrightText: 2018 yuzu Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

add_library(web_service STATIC
    announce_room_json.cpp
    announce_room_json.h
    game_catalog.cpp
    game_catalog.h
    game_catalog_manifest.cpp
    game_catalog_manifest.h
    online_api.cpp
    online_api.h
    online_activity.h
    online_badge.h
    npln_catalog_transport.h
    npln_patch_catalog.cpp
    npln_patch_catalog.h
    npln_patch_manifest.cpp
    npln_patch_manifest.h
    npln_patch_state.h
    population_scraper_client.cpp
    population_scraper_client.h
    github_releases.cpp
    github_releases.h
    verify_login.cpp
    verify_login.h
    verify_user_jwt.cpp
    verify_user_jwt.h
    web_backend.cpp
    web_backend.h
    web_result.h
)

create_target_directory_groups(web_service)
target_compile_definitions(web_service PRIVATE NX_VERSION="${NX_VERSION}")
target_include_directories(web_service PUBLIC ${cpp-jwt_SOURCE_DIR}/include)
target_link_libraries(web_service PRIVATE common network nlohmann_json::nlohmann_json httplib::httplib cpp-jwt::cpp-jwt)

find_package(OpenSSL REQUIRED)
target_link_libraries(web_service PRIVATE OpenSSL::SSL OpenSSL::Crypto)

add_executable(online_activity_tests EXCLUDE_FROM_ALL
    ../../tools/tests/online_activity_test.cpp
    ../../tools/tests/online_app_field_test.cpp
    ../../tools/tests/presence_event_parser_test.cpp)
set_target_properties(online_activity_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/tests")
target_include_directories(online_activity_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(online_activity_tests PRIVATE nlohmann_json::nlohmann_json)

add_executable(npln_catalog_tests EXCLUDE_FROM_ALL
    ../../tools/tests/npln_catalog_test.cpp
    npln_patch_manifest.cpp)
set_target_properties(npln_catalog_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/tests")
target_include_directories(npln_catalog_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(npln_catalog_tests PRIVATE nlohmann_json::nlohmann_json OpenSSL::Crypto)

if (WIN32)
    target_link_libraries(npln_catalog_tests PRIVATE ws2_32 crypt32)
endif()

add_executable(online_compatible_titles_tests EXCLUDE_FROM_ALL
    ../../tools/tests/online_compatible_titles_test.cpp)
set_target_properties(online_compatible_titles_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/tests")
target_include_directories(online_compatible_titles_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(online_compatible_titles_tests PRIVATE Threads::Threads)
