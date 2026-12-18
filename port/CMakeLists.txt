cmake_minimum_required(VERSION 3.25)
project(VagrantStoryPC C)

# Phase 1: 32-bit build so PS1 pointer/u_long assumptions hold unchanged.
option(VS_PORT_M32 "Build as 32-bit x86" ON)

set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
if(VS_PORT_M32)
    add_compile_options(-m32)
    add_link_options(-m32)
endif()

# Flags for the decompiled game sources (kept close to the original build).
set(GAME_FLAGS -std=gnu89 -w -fno-builtin -fno-strict-aliasing -fwrapv -fcommon
    -include ${CMAKE_CURRENT_SOURCE_DIR}/include/port_compat.h --embed-dir=${ROOT})
set(GAME_DEFS PLATFORM_PC NON_MATCHING OBJDIFF _LANGUAGE_C)
set(GAME_INCS ${CMAKE_CURRENT_SOURCE_DIR}/include/psxsys ${ROOT}/src/include ${ROOT})

# One object library per PS1 binary (main executable and each overlay).
file(GLOB_RECURSE GAME_C RELATIVE ${ROOT} CONFIGURE_DEPENDS ${ROOT}/src/*.c)
list(FILTER GAME_C EXCLUDE REGEX "/lib[a-z]+/")   # PsyQ libs: replaced by port/src
set(UNITS "")
foreach(f IN LISTS GAME_C)
    get_filename_component(d ${f} DIRECTORY)
    string(MAKE_C_IDENTIFIER ${d} u)
    list(APPEND UNIT_${u} ${ROOT}/${f})
    list(APPEND UNITS ${u})
endforeach()
list(REMOVE_DUPLICATES UNITS)
foreach(u IN LISTS UNITS)
    add_library(${u} OBJECT ${UNIT_${u}})
    target_compile_options(${u} PRIVATE ${GAME_FLAGS})
    target_compile_definitions(${u} PRIVATE ${GAME_DEFS})
    target_include_directories(${u} PRIVATE ${GAME_INCS})
    target_include_directories(${u} SYSTEM AFTER PRIVATE ${ROOT}/include/psx)
endforeach()
set(VS_UNITS ${UNITS} CACHE INTERNAL "")
