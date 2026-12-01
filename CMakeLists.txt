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
	third_party/tree-sitter/src/lib.c
	third_party/tree-sitter-nix/src/parser.c
	third_party/tree-sitter-nix/src/scanner.c
)
target_include_directories(rime_third_party PUBLIC
	${CMAKE_CURRENT_SOURCE_DIR}/third_party
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/tree-sitter/include
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/tree-sitter-nix/src
)
target_include_directories(rime_third_party PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/tree-sitter/src
)
target_compile_options(rime_third_party PRIVATE -w)

add_library(rime_core STATIC
	src/core/scope.c
	src/core/hash.c
	src/core/fs.c
	src/core/proc.c
	src/core/dag.c
	src/db/db.c
	src/recipe/recipe.c
	src/recipe/recipe_serialize.c
	src/fetch/fetch.c
	src/build/builder.c
	src/macho/macho.c
	src/macho/relocate.c
	src/store/hash_input.c
	src/store/store.c
	src/cask/plist.c
	src/cask/extract.c
	src/cask/cask.c
	src/import/brew_cask.c
	src/import/brew_formula.c
	src/import/nix_ast.c
	src/registry/registry.c
	src/cli/cli.c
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

add_executable(test_recipe tests/test_recipe.c)
target_compile_options(test_recipe PRIVATE -Wall -Wextra)
target_link_libraries(test_recipe PRIVATE rime_core)
add_test(NAME test_recipe COMMAND test_recipe)

add_executable(test_dag tests/test_dag.c)
target_compile_options(test_dag PRIVATE -Wall -Wextra)
target_link_libraries(test_dag PRIVATE rime_core)
add_test(NAME test_dag COMMAND test_dag)

add_executable(test_cli tests/test_cli.c)
target_compile_options(test_cli PRIVATE -Wall -Wextra)
target_compile_definitions(test_cli PRIVATE
	RIME_BIN_PATH="$<TARGET_FILE:rime>"
)
target_link_libraries(test_cli PRIVATE rime_core)
add_test(NAME test_cli COMMAND test_cli)

add_executable(test_cli_build tests/test_cli_build.c)
target_compile_options(test_cli_build PRIVATE -Wall -Wextra)
target_compile_definitions(test_cli_build PRIVATE
	RIME_BIN_PATH="$<TARGET_FILE:rime>"
)
target_link_libraries(test_cli_build PRIVATE rime_core)
add_test(NAME test_cli_build COMMAND test_cli_build)
set_tests_properties(test_cli_build PROPERTIES TIMEOUT 30)

add_executable(test_cask tests/test_cask.c)
target_compile_options(test_cask PRIVATE -Wall -Wextra)
target_compile_definitions(test_cask PRIVATE
	RIME_BIN_PATH="$<TARGET_FILE:rime>"
)
target_link_libraries(test_cask PRIVATE rime_core)
add_test(NAME test_cask COMMAND test_cask)
set_tests_properties(test_cask PROPERTIES TIMEOUT 30)

add_executable(test_importers tests/test_importers.c)
target_compile_options(test_importers PRIVATE -Wall -Wextra)
target_compile_definitions(test_importers PRIVATE
	RIME_BIN_PATH="$<TARGET_FILE:rime>"
	RIME_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(test_importers PRIVATE rime_core)
add_test(NAME test_importers COMMAND test_importers)

add_executable(test_brew_importers tests/test_brew_importers.c)
target_compile_options(test_brew_importers PRIVATE -Wall -Wextra)
target_compile_definitions(test_brew_importers PRIVATE
	RIME_BIN_PATH="$<TARGET_FILE:rime>"
	RIME_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(test_brew_importers PRIVATE rime_core)
add_dependencies(test_brew_importers rime)
add_test(NAME test_brew_importers COMMAND test_brew_importers)

add_executable(test_cli_registry tests/test_cli_registry.c)
target_compile_options(test_cli_registry PRIVATE -Wall -Wextra)
target_compile_definitions(test_cli_registry PRIVATE
	RIME_BIN_PATH="$<TARGET_FILE:rime>"
)
target_link_libraries(test_cli_registry PRIVATE rime_core)
add_dependencies(test_cli_registry rime)
add_test(NAME test_cli_registry COMMAND test_cli_registry)
set_tests_properties(test_cli_registry PROPERTIES TIMEOUT 30)
