cmake_minimum_required(VERSION 3.16)
project(aflmae C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(AFLMAE_COMMON_SOURCES
    ablation.c
    distance.c
    forkserver_client.c
    generator.c
    map_analyzer.c
    mutator.c
    mutator_local.c
    mutator_sensitivity.c
    mutator_test.c
    parser.c
    parser_test.c
    parser_util.c
    path_relinking.c
    queue.c
    rb_tree.c
    scanner.c
    scheduler.c
    semantic.c
    sfd_selector.c
    stack.c
    stats.c
)

add_executable(aflmae main.c ${AFLMAE_COMMON_SOURCES})
target_compile_definitions(aflmae PRIVATE _GNU_SOURCE)
target_compile_options(aflmae PRIVATE
    $<$<CONFIG:Release>:-O2>
)
target_include_directories(aflmae PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aflmae PRIVATE m)

install(TARGETS aflmae RUNTIME DESTINATION bin)
