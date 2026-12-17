# The CMake file, to make final build
cmake_minimum_required(VERSION 3.16)
project(csync C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# 경고 옵션 (실제 돌려보면서 막히는 부분은 -Werror를 잠시 빼고 조정 가능)
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

# 필수 라이브러리 탐색: OpenSSL (SHA-256)
find_package(OpenSSL REQUIRED)

# 선택 라이브러리 탐색: xxHash (없어도 폴백 해시로 빌드 가능)
find_path(XXHASH_INCLUDE_DIR xxhash.h)
find_library(XXHASH_LIBRARY NAMES xxhash)

set(CSYNC_SOURCES
    src/main.c
    src/master.c
    src/scanner.c
    src/worker.c
    src/journaler.c
    src/fs_ops.c
    src/checksum.c
    src/ipc.c
    src/net_server.c
    src/net_client.c
)

add_executable(csync ${CSYNC_SOURCES})

target_include_directories(csync PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(csync PRIVATE
    OpenSSL::Crypto
    pthread
    rt
)

if(XXHASH_INCLUDE_DIR AND XXHASH_LIBRARY)
    message(STATUS "Found xxHash: ${XXHASH_LIBRARY} — enabling CSYNC_HAVE_XXHASH")
    target_compile_definitions(csync PRIVATE CSYNC_HAVE_XXHASH)
    target_include_directories(csync PRIVATE ${XXHASH_INCLUDE_DIR})
    target_link_libraries(csync PRIVATE ${XXHASH_LIBRARY})
else()
    message(STATUS "xxHash not found — using built-in fallback hash for CSYNC_HASH_XXHASH64")
endif()