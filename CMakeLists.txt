cmake_minimum_required(VERSION 3.20)
project(lab_OC_06_8 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

# The application is C11. libzmq is a third-party library with a C API.
set(BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZMQ_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(WITH_PERF_TOOL OFF CACHE BOOL "" FORCE)
set(ENABLE_CPACK OFF CACHE BOOL "" FORCE)
set(ENABLE_CURVE OFF CACHE BOOL "" FORCE)
# This MinGW toolchain has afunix.h but lacks sys/socket.h needed by libzmq IPC.
set(ZMQ_HAVE_IPC OFF CACHE INTERNAL "" FORCE)
add_subdirectory(third_party/libzmq EXCLUDE_FROM_ALL)

add_executable(lab_OC_06_8
    src/main.c
    src/controller.c
    src/worker.c
    src/ipc.c
)
target_include_directories(lab_OC_06_8 PRIVATE include)
target_link_libraries(lab_OC_06_8 PRIVATE libzmq-static ws2_32)
if (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(lab_OC_06_8 PRIVATE -Wall -Wextra -Wpedantic)
endif ()
target_compile_definitions(lab_OC_06_8 PRIVATE UNICODE _UNICODE)
if (MINGW)
    target_link_options(lab_OC_06_8 PRIVATE -municode)
    get_filename_component(MINGW_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    add_custom_command(TARGET lab_OC_06_8 POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${MINGW_BIN_DIR}/libwinpthread-1.dll"
            "${MINGW_BIN_DIR}/libgcc_s_seh-1.dll"
            "${MINGW_BIN_DIR}/libstdc++-6.dll"
            "$<TARGET_FILE_DIR:lab_OC_06_8>"
        COMMENT "Copying MinGW runtime libraries next to the executable")
endif ()
