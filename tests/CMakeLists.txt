# Tests are self-contained: no game data, no ROMs, no disc images. Every input
# is either a hand-written instruction encoding or a synthetic buffer built in
# the test itself.

add_executable(test_decode test_decode.c)
target_link_libraries(test_decode PRIVATE allegrex_core)
add_test(NAME decode COMMAND test_decode)

add_executable(test_dispatch test_dispatch.c)
target_link_libraries(test_dispatch PRIVATE psprecomp)
add_test(NAME dispatch COMMAND test_dispatch)

add_executable(test_runtime test_runtime.c)
target_link_libraries(test_runtime PRIVATE psprecomp)
add_test(NAME runtime COMMAND test_runtime)

add_executable(test_container test_container.c)
target_link_libraries(test_container PRIVATE allegrex_core)
add_test(NAME container COMMAND test_container)

# Published standard vectors only (FIPS-197, SP 800-38A, RFC 4493) — no PSP
# key material, no game data.
add_executable(test_crypto test_crypto.c)
target_link_libraries(test_crypto PRIVATE allegrex_core)
add_test(NAME crypto COMMAND test_crypto)

add_executable(test_kirk test_kirk.c)
target_link_libraries(test_kirk PRIVATE allegrex_core)
add_test(NAME kirk COMMAND test_kirk)

add_executable(test_emit test_emit.c)
target_link_libraries(test_emit PRIVATE allegrex_core)
add_test(NAME emit COMMAND test_emit)

# The C that `emit --trampoline` writes for test_emit's fixtures, compiled by
# the build's own compiler and flags: a header or body that does not compile
# fails the build, which string checks alone would not catch.
set(EMITTED_TRAMPOLINE_DIR "${CMAKE_CURRENT_BINARY_DIR}/emitted-trampoline")
set(EMITTED_TRAMPOLINE_SOURCES "")
foreach(case tt_gap tt_jump tt_likely tt_jr tt_bal)
    foreach(unit funcs_000 imports register)
        list(APPEND EMITTED_TRAMPOLINE_SOURCES "${EMITTED_TRAMPOLINE_DIR}/${case}_${unit}.c")
    endforeach()
endforeach()
add_custom_command(
    OUTPUT "${EMITTED_TRAMPOLINE_DIR}/stamp"
    BYPRODUCTS ${EMITTED_TRAMPOLINE_SOURCES}
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EMITTED_TRAMPOLINE_DIR}"
    COMMAND test_emit --emit-trampoline-fixtures "${EMITTED_TRAMPOLINE_DIR}"
    COMMAND ${CMAKE_COMMAND} -E touch "${EMITTED_TRAMPOLINE_DIR}/stamp"
    DEPENDS test_emit
    COMMENT "Emitting the trampoline fixtures")
add_custom_target(emitted_trampoline_fixtures DEPENDS "${EMITTED_TRAMPOLINE_DIR}/stamp")
add_library(emitted_trampoline OBJECT ${EMITTED_TRAMPOLINE_SOURCES})
add_dependencies(emitted_trampoline emitted_trampoline_fixtures)
target_link_libraries(emitted_trampoline PRIVATE psprecomp)
# Every address gets a label whether or not a branch uses it.
if(MSVC)
    target_compile_options(emitted_trampoline PRIVATE /wd4102)
else()
    target_compile_options(emitted_trampoline PRIVATE -Wno-unused-label)
endif()

add_executable(test_hle test_hle.c)
target_link_libraries(test_hle PRIVATE psprecomp allegrex_core)
add_test(NAME hle COMMAND test_hle)

set(IO_OPEN_ROOT "${CMAKE_CURRENT_BINARY_DIR}/io-open-root")
file(MAKE_DIRECTORY "${IO_OPEN_ROOT}/disc")
file(WRITE "${IO_OPEN_ROOT}/disc/probe.txt" "ok")
add_executable(test_io_open test_io_open.c)
target_link_libraries(test_io_open PRIVATE psprecomp)
target_compile_definitions(test_io_open PRIVATE PSP_TEST_IO_ROOT="${IO_OPEN_ROOT}")
add_test(NAME io_open COMMAND test_io_open)

add_executable(test_scheduler test_scheduler.c)
target_link_libraries(test_scheduler PRIVATE psprecomp allegrex_core)
add_test(NAME scheduler COMMAND test_scheduler)
set_tests_properties(hle scheduler PROPERTIES TIMEOUT 60)

add_executable(test_thread_lifecycle test_thread_lifecycle.c)
target_link_libraries(test_thread_lifecycle PRIVATE psprecomp allegrex_core)
foreach(case delete pinned pending checkpoint0 checkpoint1 checkpoint2 checkpoint3 mask reset)
    add_test(NAME thread_${case} COMMAND test_thread_lifecycle ${case})
    set_tests_properties(thread_${case} PROPERTIES TIMEOUT 60)
endforeach()

add_executable(test_vfpu test_vfpu.c)
target_link_libraries(test_vfpu PRIVATE psprecomp)
add_test(NAME vfpu COMMAND test_vfpu)

add_executable(test_ctors test_ctors.c)
target_link_libraries(test_ctors PRIVATE psprecomp)
add_test(NAME ctors COMMAND test_ctors)

add_executable(test_raster test_raster.c)
target_link_libraries(test_raster PRIVATE psprecomp)
add_test(NAME raster COMMAND test_raster)

add_executable(test_guest_calls test_guest_calls.c)
target_link_libraries(test_guest_calls PRIVATE psprecomp)
add_test(NAME guest_calls COMMAND test_guest_calls)

add_executable(test_module test_module.c)
target_link_libraries(test_module PRIVATE psprecomp)
add_test(NAME module COMMAND test_module)

# Real host metadata, but only synthetic files: no game data.
set(io_stat_root "${CMAKE_CURRENT_BINARY_DIR}/io_stat_fixture")
file(MAKE_DIRECTORY "${io_stat_root}/disc/subdir")
file(WRITE "${io_stat_root}/disc/probe.txt" "ok")
add_executable(test_io_stat test_io_stat.c)
target_link_libraries(test_io_stat PRIVATE psprecomp)
target_compile_definitions(test_io_stat PRIVATE PSP_TEST_IO_ROOT="${io_stat_root}")
add_test(NAME io_stat COMMAND test_io_stat)
if(APPLE)
    # POSIX seek-and-write is sparse here. Windows needs explicit sparse-file
    # APIs, so its >4 GiB coverage is not registered or claimed by this test.
    add_test(NAME io_stat_large_file COMMAND test_io_stat --large-file)
else()
    message(STATUS "io_stat_large_file excluded: >4 GiB sparse fixture is macOS-only; no Windows large-file coverage")
endif()
add_executable(test_ctrl_latch test_ctrl_latch.c)
target_link_libraries(test_ctrl_latch PRIVATE psprecomp)
add_test(NAME ctrl_latch COMMAND test_ctrl_latch)
set_tests_properties(ctrl_latch PROPERTIES TIMEOUT 30)
# The hints file: a TOML subset written by the game's author, and the entries it
# forces into emission. Synthetic code only, like every other suite here.
add_executable(test_hints test_hints.c)
target_link_libraries(test_hints PRIVATE allegrex_core)
add_test(NAME hints COMMAND test_hints)
