cmake_minimum_required(VERSION 3.16)

project(rudp_bench_weir C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_subdirectory(../../benchkit benchkit-build)

# UDP だけを使うので、WebTransport が使う ngtcp2 に依存させない
set(WEIR_WEBTRANSPORT OFF CACHE BOOL "" FORCE)
add_subdirectory(../../third_party/weir weir-build EXCLUDE_FROM_ALL)

foreach(target IN ITEMS weir_sut weir_slot_sut weir_budget_sut)
  add_executable(${target} weir.c)
  target_link_libraries(${target} PRIVATE benchkit weir_rt)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
endforeach()
target_compile_definitions(weir_slot_sut PRIVATE WEIR_SLOT)
target_compile_definitions(weir_budget_sut PRIVATE WEIR_BUDGET)
