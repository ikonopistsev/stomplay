cmake_minimum_required(VERSION 3.21)
project(stomplay CXX)

# Зависимости из deps/, если их ещё не подключил тот, кто собирает stomplay внутри себя.
if(NOT TARGET stomptalk)
    add_subdirectory(deps/stomptalk)
endif()

add_library(stomplay INTERFACE)
add_library(stomplay::stomplay ALIAS stomplay)
target_include_directories(stomplay INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(stomplay INTERFACE stomptalk)
target_compile_features(stomplay INTERFACE cxx_std_20)

if(NOT PROJECT_IS_TOP_LEVEL)
    return()
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(stomplay_test tests/test.cpp)
target_compile_options(stomplay_test PRIVATE -Wall -Wextra -g -UNDEBUG)
target_link_libraries(stomplay_test PRIVATE stomplay)

enable_testing()
add_test(NAME stomplay_test COMMAND stomplay_test)
