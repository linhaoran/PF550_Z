cmake_minimum_required(VERSION 3.20.0)

list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/modules/sdk-ant")
    list(APPEND ZEPHYR_EXTRA_MODULES "${CMAKE_CURRENT_SOURCE_DIR}/modules/sdk-ant")
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(pf550_z)

target_sources(app PRIVATE
    src/main.c
    src/dual_adv.c
    src/pf550_service.c
    src/ftms_service.c
    src/rower_central.c
    src/status_led.c
    src/ant_fec.c
    src/flight_log.c
)
target_sources_ifdef(CONFIG_PF550_ENABLE_PM5 app PRIVATE src/pm5_service.c)
