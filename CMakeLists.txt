# NSMBU for the Xbox 360: this project's platform layer over nsmbu-recomp's recompiler and runtime. Use ./build.sh.
cmake_minimum_required(VERSION 3.25)
project(nsmbu_x360 C CXX)

if(NOT XSDK)
	message(FATAL_ERROR "configure with xsdk's toolchain file; ./build.sh does")
endif()

set(NSMBU_RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../nsmbu-recomp" CACHE PATH "nsmbu-recomp's checkout")
set(GEN_DIR "${NSMBU_RECOMP_DIR}/build/gen" CACHE PATH "recomp.py's output, made from your own copy of the game")
set(NSMBU_VENDOR_DIR "${NSMBU_RECOMP_DIR}/vendor")
set(ZLIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib")

# The runtime with this project's replacements in place (tools/stage.py). Remade by each configure.
set(STAGE "${CMAKE_CURRENT_BINARY_DIR}/stage")
find_package(Python3 COMPONENTS Interpreter REQUIRED)
execute_process(
	COMMAND ${CMAKE_COMMAND} -E env "NSMBU_RECOMP_DIR=${NSMBU_RECOMP_DIR}"
		"${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/stage.py" "${STAGE}"
	COMMAND_ERROR_IS_FATAL ANY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS tools/stage.py)

add_library(x360_guest INTERFACE)
option(X360_MEASURE_MEMORY "give the game more memory than a console has, to see on an emulator what it asks for" OFF)
if(X360_MEASURE_MEMORY)
	# Not for the game's own code, which has no use for it and takes ten minutes to compile.
	target_compile_definitions(x360_guest INTERFACE
		$<$<NOT:$<STREQUAL:$<TARGET_PROPERTY:NAME>,gamecode>>:X360_MEASURE_MEMORY>)
endif()
target_include_directories(x360_guest INTERFACE "${STAGE}/include" include src)
# Guest address 0 is host address 0, and guest code may alias memory as it likes.
target_compile_options(x360_guest INTERFACE
	-ffp-contract=off -fno-strict-aliasing -fno-delete-null-pointer-checks)

option(X360_TEST_SHORT "free what the renderer keeps as if memory were always short, to try that on an emulator" OFF)
if(X360_TEST_SHORT)
	set_source_files_properties(src/guest_memory.c PROPERTIES COMPILE_DEFINITIONS X360_TEST_SHORT)
endif()

add_executable(nsmbu
	src/main.c
	src/fault_log.c
	src/fault_repair.c
	src/guest_memory.c
	src/selftest.c
	src/test_scene.c
	src/platform/audio_ring.c
	src/platform/pad_map.c
	src/render/d3d9_device.c
	src/render/d3d9_state.c
	src/render/latte_state.c
	"${STAGE}/src/core/espresso_fp.c")
set_target_properties(nsmbu PROPERTIES C_STANDARD 17 C_EXTENSIONS ON)
target_compile_options(nsmbu PRIVATE -Wall -Wextra -Werror)
target_link_libraries(nsmbu PRIVATE x360_guest)
xsdk_add_shaders(nsmbu shaders/sprite.vert shaders/sprite.frag)
xsdk_add_xex(nsmbu TITLE_ID 0x4E534D42 NAME "NSMBU X360" VERSION 0.0.1.0)

# The compatibility layer: the runtime's Cafe OS, GX2 front end and hooks into the game, and this project's platform
# code: `./build.sh cafe`.
file(GLOB CAFE_SOURCES CONFIGURE_DEPENDS "${STAGE}/src/core/*.cpp" "${STAGE}/src/hle/*.cpp" "${STAGE}/src/audio/*.cpp"
	"${STAGE}/src/gx2/*.cpp" "${STAGE}/cemu/*.cpp" "${STAGE}/cemu/Cafe/HW/Latte/LatteAddrLib/*.cpp"
	"${STAGE}/src/hooks/*.cpp" "${STAGE}/src/mods/*.cpp" "${STAGE}/src/mods/sdk/*.cpp"
	"${STAGE}/src/mods/hot_reloading/*.cpp" "${STAGE}/src/save/*.cpp" "${STAGE}/src/scripting/*.cpp"
	"${STAGE}/src/text/*.cpp" "${STAGE}/src/input/*.cpp" "${STAGE}/src/input/motion/*.cpp" "${STAGE}/src/gfx/*.cpp")
# The first makes the PC renderers' shader translators; the second draws on the PC's overlay. src/platform/pc_parts.cpp
# answers for both.
list(FILTER CAFE_SOURCES EXCLUDE REGEX "(decompiler_glue|collision_wireframe)\\.cpp$")
list(APPEND CAFE_SOURCES
	"${STAGE}/src/crash/crash_context.cpp"
	"${STAGE}/src/crash/report_header.cpp"
	"${STAGE}/src/core/espresso_fp.c"
	"${STAGE}/src/overlay/game_rect.cpp"
	"${STAGE}/src/perf_metrics.cpp"
	"${STAGE}/src/platform/core_choice.cpp"
	"${STAGE}/src/platform/input_sdl.cpp"
	"${STAGE}/src/platform/memory_trim.cpp"
	"${STAGE}/src/platform/perf_hint.cpp"
	"${STAGE}/src/platform/touch_pad.cpp"
	"${STAGE}/src/test/script_frame.cpp"
	"${STAGE}/src/test/status_trace.cpp")
file(GLOB ZLIB_SOURCES "${ZLIB_DIR}/*.c")
list(FILTER ZLIB_SOURCES EXCLUDE REGEX "/gz[a-z]+\\.c$")
if(NOT ZLIB_SOURCES)
	message(FATAL_ERROR "no zlib in ${ZLIB_DIR}: run ./build.sh, which fetches it")
endif()
add_library(cafe STATIC EXCLUDE_FROM_ALL ${CAFE_SOURCES} ${ZLIB_SOURCES}
	src/dispatch_recent.cpp
	src/platform/file_reads.cpp
	src/platform/content_index.cpp
	src/platform/sound_driver.cpp
	src/platform/pc_parts.cpp
	src/platform/save_x360.cpp
	src/platform/sound_stream.cpp
	src/platform/sound_stream_host.cpp
	src/platform/thread_exit_order.cpp
	src/render/debug_panel.cpp
	src/render/dxt5.cpp
	src/render/gpu_pool.cpp
	src/render/gpu_upload.cpp
	src/render/latte_draw.cpp
	src/render/latte_shader.cpp
	src/render/latte_texture.cpp
	src/render/latte_texture_upload.cpp
	src/render/render_targets.cpp
	src/render/shader_cache.cpp
	src/render/shader_pack.cpp
	src/render/streamed_data.cpp
	src/render/streamed_data_host.cpp
	src/render/texture_cache.cpp
	src/render/vertex_stream.cpp
	src/render/x360_backend.cpp)
xsdk_add_shaders(cafe shaders/quad.vert shaders/fill.frag shaders/copy.frag shaders/copy_depth.frag)
set_target_properties(cafe PROPERTIES CXX_STANDARD 20 CXX_EXTENSIONS ON)
target_link_libraries(cafe PUBLIC x360_guest)
target_include_directories(cafe PRIVATE "${STAGE}/src" src/platform src/render "${ZLIB_DIR}" "${STAGE}/cemu"
	"${STAGE}/cemu/Cafe" "${NSMBU_VENDOR_DIR}/fmt/include" "${NSMBU_VENDOR_DIR}/xxHash")
target_compile_definitions(cafe PRIVATE FMT_HEADER_ONLY)
set(X360_TRACE_FRAME 0 CACHE STRING "log all that every frame whose number divides by this draws; 0 for none")
set_property(SOURCE src/render/x360_backend.cpp APPEND PROPERTY COMPILE_DEFINITIONS X360_TRACE_FRAME=${X360_TRACE_FRAME})
target_compile_options(cafe PRIVATE -w "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/include/x360_no_rldic.h" "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include ${STAGE}/cemu/cemu_shim.h>")

# The recompiled game: `./build.sh gamecode`.
file(GLOB GEN_WHOLE CONFIGURE_DEPENDS "${GEN_DIR}/code_*.c")
if(NOT GEN_WHOLE)
	message(STATUS "no recompiled code in ${GEN_DIR}: building stage 0 only")
	return()
endif()
# The same with cheaper calls. Remade by each configure; what stays the same isn't compiled again.
set(LEAN_DIR "${CMAKE_CURRENT_BINARY_DIR}/lean")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/lean_calls.py" "${GEN_DIR}" "${LEAN_DIR}"
	COMMAND_ERROR_IS_FATAL ANY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS tools/lean_calls.py)
file(GLOB GEN_SOURCES "${LEAN_DIR}/code_*.c")
list(LENGTH GEN_SOURCES GEN_COUNT)
math(EXPR GEN_MIDDLE "${GEN_COUNT} / 2")
list(INSERT GEN_SOURCES ${GEN_MIDDLE} src/tail_island_high.c)
add_library(gamecode STATIC EXCLUDE_FROM_ALL ${GEN_SOURCES} "${GEN_DIR}/table.c" "${GEN_DIR}/imports.c")
target_link_libraries(gamecode PUBLIC x360_guest)
target_include_directories(gamecode PRIVATE "${GEN_DIR}")
# As lean_calls.py leaves it, -O2 makes it no larger than -Os did before.
target_compile_options(gamecode PRIVATE -O2 -w "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/include/x360_no_rldic.h")

# The game on the layer, one title: `./build.sh nsmbu_game`. It takes the libraries' objects and not the archives:
# xsdk's link rule has no archives in it, and an archive would drop the Cafe OS functions, which nothing refers to by
# name (each registers itself in a constructor), leaving the game on imports.c's empty ones.
add_executable(nsmbu_game EXCLUDE_FROM_ALL
	src/tail_island_low.c
	src/game_main.cpp
	src/missing_in_build.c
	src/fault_log.c
	src/fault_repair.c
	src/guest_memory.c
	src/world_cache.c
	src/text_run.c
	src/yaz0.c
	src/platform/audio_ring.c
	src/platform/course_menu.c
	src/platform/pad_map.c
	src/platform/posix_missing.c
	src/render/d3d9_device.c
	src/render/d3d9_state.c
	src/render/latte_state.c
	$<TARGET_OBJECTS:cafe>
	$<TARGET_OBJECTS:gamecode>)
set_target_properties(nsmbu_game PROPERTIES C_STANDARD 17 C_EXTENSIONS ON CXX_STANDARD 20 CXX_EXTENSIONS ON)
target_compile_options(nsmbu_game PRIVATE -Wall -Wextra)
target_link_libraries(nsmbu_game PRIVATE x360_guest)
target_include_directories(nsmbu_game PRIVATE "${STAGE}/src" "${GEN_DIR}")
# A branch reaches 32 MB and the code is larger, so the linker adds a longer way round where one falls short.
target_link_options(nsmbu_game PRIVATE -Wl,--relax "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/nsmbu_game.map")
# Before the .xex is packed: Xenia takes a jump forward to another function for part of the one it is in.
add_custom_command(TARGET nsmbu_game POST_BUILD
	COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/tail_branches.py" "$<TARGET_FILE:nsmbu_game>" VERBATIM)
xsdk_add_xex(nsmbu_game TITLE_ID 0x4E534D43 NAME "New Super Mario Bros. U" VERSION 0.0.2.0)
