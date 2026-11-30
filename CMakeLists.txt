cmake_minimum_required(VERSION 4.4)

if(APPLE AND NOT DEFINED CMAKE_C_COMPILER AND NOT DEFINED ENV{CC} AND EXISTS "/usr/bin/clang")
	set(CMAKE_C_COMPILER "/usr/bin/clang")
endif()

project(rime C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(APPLE)
	add_compile_definitions(_DARWIN_C_SOURCE)
endif()

add_library(rime_third_party STATIC
	third_party/tomlc99/toml.c
	third_party/yyjson/yyjson.c
)
target_include_directories(rime_third_party PUBLIC
	${CMAKE_CURRENT_SOURCE_DIR}/third_party
)
target_compile_options(rime_third_party PRIVATE -w)

add_library(rime_core STATIC
	src/core/scope.c
	src/core/hash.c
	src/core/fs.c
	src/core/proc.c
	src/db/db.c
)
target_include_directories(rime_core PUBLIC
	${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_options(rime_core PRIVATE -Wall -Wextra)
target_link_libraries(rime_core PUBLIC
	rime_third_party
	sqlite3
	curl
	"-framework CoreFoundation"
)

add_executable(rime main.c)
target_compile_options(rime PRIVATE -Wall -Wextra)
target_link_libraries(rime PRIVATE rime_core)

enable_testing()

add_executable(test_core tests/test_core.c)
target_compile_options(test_core PRIVATE -Wall -Wextra)
target_link_libraries(test_core PRIVATE rime_core)
add_test(NAME test_core COMMAND test_core)

add_executable(test_db tests/test_db.c)
target_compile_options(test_db PRIVATE -Wall -Wextra)
target_link_libraries(test_db PRIVATE rime_core)
add_test(NAME test_db COMMAND test_db)
