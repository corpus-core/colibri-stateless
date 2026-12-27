# Copyright (c) 2025,2026 corpus.core GmbH
# SPDX-License-Identifier: MIT

# The static library of the Go bindings: the bridge (bridge/c4go.c) and everything it needs from
# the core and its dependencies, in one archive.
#
# The archive holds a single relocatable object (`ld -r`) in which only the `c4go_*` functions are
# global. A Go program can link other modules with their own copy of blst or evmone (go-ethereum
# does); with global symbols both copies would clash or, worse, be mixed silently.
#
# scripts/build_native.sh builds the target `c4go` and copies the archive next to the Go sources.

if(MSVC)
    c4_invalid_options("GO_BINDING=ON needs GCC or Clang (MinGW on Windows): cgo can not link MSVC libraries.")
endif()

# CMake resolves the transitive static libraries of an executable, so the relocatable object is
# declared as one. `-nostdlib` leaves the C and C++ runtime to the final link done by Go.
add_executable(c4go_object bridge/c4go.c)
target_include_directories(c4go_object PRIVATE internal/capi)
target_link_libraries(c4go_object PRIVATE api_ffi)
set_target_properties(c4go_object PROPERTIES OUTPUT_NAME c4go SUFFIX .o)
target_link_options(c4go_object PRIVATE -r -nostdlib)

set(C4GO_ARCHIVE ${CMAKE_CURRENT_BINARY_DIR}/libcolibri.a)

if(APPLE)
    # The linker turns every symbol that is not exported into a local one.
    target_link_options(c4go_object PRIVATE "LINKER:-exported_symbol,_c4go_*")
    set(C4GO_LOCALIZE)
else()
    # Resolve COMDAT groups now. Otherwise the final link could replace a group by the one of
    # another C++ library, while the localized symbols still point into the dropped sections.
    target_link_options(c4go_object PRIVATE "LINKER:--force-group-allocation")
    set(C4GO_LOCALIZE COMMAND ${CMAKE_OBJCOPY} --wildcard "--keep-global-symbol=c4go_*" $<TARGET_FILE:c4go_object>)
endif()

add_custom_command(
    OUTPUT ${C4GO_ARCHIVE}
    ${C4GO_LOCALIZE}
    COMMAND ${CMAKE_COMMAND} -E rm -f ${C4GO_ARCHIVE}
    COMMAND ${CMAKE_AR} rcs ${C4GO_ARCHIVE} $<TARGET_FILE:c4go_object>
    DEPENDS c4go_object
    COMMENT "Creating the static library for the Go bindings"
    VERBATIM
)
add_custom_target(c4go DEPENDS ${C4GO_ARCHIVE})
