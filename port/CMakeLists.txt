cmake_minimum_required(VERSION 3.25)

# Phase 1: 32-bit build so PS1 pointer/u_long assumptions hold unchanged.
# Set before project() so CMake detects a 32-bit compiler (pointer size 4),
# which find_package needs to accept 32-bit libraries such as SDL3.
option(VS_PORT_M32 "Build as 32-bit x86" ON)
if(VS_PORT_M32)
    set(CMAKE_C_FLAGS_INIT "-m32")
    set(CMAKE_EXE_LINKER_FLAGS_INIT "-m32")
endif()
project(VagrantStoryPC C)
if(VS_PORT_M32)
    # Also as explicit options: CMAKE_C_FLAGS_INIT is ignored when the user
    # sets CMAKE_C_FLAGS or the cache already holds it.
    add_compile_options(-m32)
    add_link_options(-m32)
    if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
        message(FATAL_ERROR "VS_PORT_M32 is on but the compiler was detected as "
            "${CMAKE_SIZEOF_VOID_P}-byte pointers: configure a fresh build directory "
            "without overriding CMAKE_C_FLAGS' -m32")
    endif()
endif()

set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)

# Optimised with debug info unless asked otherwise (FORTIFY needs -O).
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

# Flags for the decompiled game sources (kept close to the original build).
add_compile_options(-fno-pic -fno-stack-protector)
# -funsigned-char: the PS1 compiler treats plain `char` as unsigned (it
# loads bytes with lbu); x86 GCC defaults to signed, which turns data bytes
# >= 0x80 into negative indices (e.g. sound sequence opcodes).
set(GAME_FLAGS -std=gnu89 -w -fno-builtin -fno-strict-aliasing -fwrapv -fcommon -funsigned-char
    -include ${CMAKE_CURRENT_SOURCE_DIR}/include/psxsys/port_compat.h --embed-dir=${ROOT})
# const= : the PS1 has no write protection, and some objects the
# decompilation declares `const` are written at run time (e.g. the battle
# skybox primitives). Dropping the qualifier puts them in writable data.
set(GAME_DEFS PLATFORM_PC NON_MATCHING OBJDIFF _LANGUAGE_C const=)
set(GAME_INCS ${CMAKE_CURRENT_SOURCE_DIR}/include/psxsys ${ROOT}/src/include ${ROOT})

# Game sources are compiled through port/tools/vs_cc.py, which encodes the
# string/character literals of `#pragma vsstring` blocks in the game's font
# encoding, like the PS1 build (needs Python 3 with PyYAML).
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(VS_CC_LAUNCHER ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/vs_cc.py)
execute_process(COMMAND ${Python3_EXECUTABLE} -c "import yaml"
    RESULT_VARIABLE VS_HAVE_YAML OUTPUT_QUIET ERROR_QUIET)
if(NOT VS_HAVE_YAML EQUAL 0)
    message(FATAL_ERROR "Python module 'yaml' (PyYAML) not found for ${Python3_EXECUTABLE}: "
        "it is needed to encode the game's text (port/tools/vs_cc.py).")
endif()
# Rebuild the game objects when the text encoder changes (the launcher
# itself is not a dependency Ninja would see).
set(VS_CC_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/vs_cc.py
    ${ROOT}/tools/etc/textTransformer.py ${ROOT}/tools/etc/vsString.py)

# One object library per PS1 binary (main executable and each overlay).
file(GLOB_RECURSE GAME_C RELATIVE ${ROOT} CONFIGURE_DEPENDS ${ROOT}/src/*.c)
list(FILTER GAME_C EXCLUDE REGEX "/lib[a-z]+/")   # PsyQ libs: replaced by port/src
# ...except libspu's reverb preset tables, plain data that spu.c uses.
list(APPEND GAME_C src/SLUS_010.40/libspu/S_RMP0.c src/SLUS_010.40/libspu/S_RMP2.c)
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
    set_target_properties(${u} PROPERTIES C_COMPILER_LAUNCHER "${VS_CC_LAUNCHER}")
    set_source_files_properties(${UNIT_${u}} PROPERTIES OBJECT_DEPENDS "${VS_CC_DEPENDS}")
endforeach()
set(VS_UNITS ${UNITS} CACHE INTERNAL "")

# The PS1 build passes the byte size of the titleScreenBg block (TITLE.PRG,
# measured from the converted asset); same value as in src/assets_list.h.
set_source_files_properties(${ROOT}/src/TITLE/TITLE.PRG/22C.c
    PROPERTIES COMPILE_DEFINITIONS MENUBGSZ=0x366D4)

# Platform layer and the executable.
file(GLOB PORT_SRC CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
set(UNIT_OBJS "")
foreach(u IN LISTS UNITS)
    list(APPEND UNIT_OBJS $<TARGET_OBJECTS:${u}>)
endforeach()
add_executable(vagrantstory ${PORT_SRC} ${UNIT_OBJS})
# Platform sources include the PsyQ headers (after the system ones) so they
# implement the libraries with the exact PS1 types and constants.
target_include_directories(vagrantstory PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include/psxsys)
# The platform layer parses untrusted input (the disc image): harden it.
# (The game objects keep -fno-stack-protector, closer to the original.)
target_compile_options(vagrantstory PRIVATE -std=gnu11 -Wall -Wextra
    -fstack-protector-strong $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=2>
    $<$<COMPILE_LANGUAGE:C>:-idirafter ${ROOT}/include/psx>)
# Executable placed inside the PS1 24-bit address window (see pc_platform.h).
# SDL3 (32-bit): window and input. Point CMAKE_PREFIX_PATH at a 32-bit SDL3
# install, e.g. -DCMAKE_PREFIX_PATH=$HOME/.local/opt/sdl3-32.
find_package(SDL3 REQUIRED CONFIG COMPONENTS SDL3-shared)
target_link_libraries(vagrantstory PRIVATE m SDL3::SDL3)
target_link_options(vagrantstory PRIVATE -no-pie -Wl,-Ttext-segment=0x80400000
    -Wl,-z,relro,-z,now,-z,noexecstack
    -Wl,--defsym=vs_scratch=0x1F800000
    -Wl,--defsym=D_80030FE4=0x80030FE4 -Wl,--defsym=D_80069C0C=0x80069C0C
    -Wl,--defsym=toVsStringPercentAlias=0x80106D5C)

# Solus ships no 32-bit crt files without glibc-32bit-devel: allow a local copy.
set(VS_GLIBC32_DIR "" CACHE PATH "Directory with 32-bit crt1.o/crti.o/libc.so script")
if(VS_GLIBC32_DIR)
    target_link_options(vagrantstory PRIVATE -B${VS_GLIBC32_DIR} -L${VS_GLIBC32_DIR})
endif()
