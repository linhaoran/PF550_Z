cmake_minimum_required(VERSION 3.20.0)

list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/modules/sdk-ant")
    list(APPEND ZEPHYR_EXTRA_MODULES "${CMAKE_CURRENT_SOURCE_DIR}/modules/sdk-ant")
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(pf550_z)

# --- Firmware Version & Git Metadata Injection ---
set(PF550_VERSION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PF550_VERSION_FILE}")
if(DEFINED APP_VERSION_STRING AND NOT "${APP_VERSION_STRING}" STREQUAL "")
    set(PF550_FW_VERSION "${APP_VERSION_STRING}")
elseif(DEFINED APPLICATION_VERSION_STRING AND NOT "${APPLICATION_VERSION_STRING}" STREQUAL "")
    set(PF550_FW_VERSION "${APPLICATION_VERSION_STRING}")
else()
    set(PF550_FW_VERSION "0.0.0-unknown")
endif()

set(PF550_GIT_SHA "nogit")
set(PF550_GIT_BRANCH "unknown")
find_package(Git QUIET)
if(GIT_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD")
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD" _git_head_line LIMIT_COUNT 1)
    if(_git_head_line MATCHES "^ref: (.+)$")
        set(_git_ref_path "${CMAKE_CURRENT_SOURCE_DIR}/.git/${CMAKE_MATCH_1}")
        if(EXISTS "${_git_ref_path}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_git_ref_path}")
        endif()
    endif()

    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _git_sha
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE _git_sha_rc
    )
    if(_git_sha_rc EQUAL 0 AND NOT "${_git_sha}" STREQUAL "")
        set(PF550_GIT_SHA "${_git_sha}")
    endif()

    execute_process(
        COMMAND "${GIT_EXECUTABLE}" status --porcelain --untracked-files=no
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _git_dirty
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(NOT "${_git_dirty}" STREQUAL "")
        set(PF550_GIT_SHA "${PF550_GIT_SHA}-dirty")
    endif()

    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --abbrev-ref HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _git_branch
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE _git_br_rc
    )
    if(_git_br_rc EQUAL 0 AND NOT "${_git_branch}" STREQUAL "")
        set(PF550_GIT_BRANCH "${_git_branch}")
    endif()
endif()

string(TIMESTAMP PF550_BUILD_TIME "%Y-%m-%d %H:%M")

set(PF550_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/pf550_version.h.in"
    "${PF550_GEN_DIR}/pf550_version.h"
    @ONLY
)
target_include_directories(app PRIVATE "${PF550_GEN_DIR}")

target_sources(app PRIVATE
    src/main.c
    src/dual_adv.c
    src/pf550_service.c
    src/ftms_service.c
    src/rower_central.c
    src/status_led.c
    src/ant_fec.c
    src/flight_log.c
    src/ble_sync.c
)
target_sources_ifdef(CONFIG_PF550_ENABLE_PM5 app PRIVATE src/pm5_service.c)
