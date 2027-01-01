cmake_minimum_required(VERSION 3.25)

# 32-bit build (default): PS1 pointer/u_long assumptions hold unchanged.
# Set before project() so CMake detects a 32-bit compiler (pointer size 4),
# which find_package needs to accept 32-bit libraries such as SDL3.
# -DVS_PORT_M32=OFF: the 64-bit build. It needs clang: the game sources go
# through port/tools/ptr32.py, which keeps the PS1's 4-byte pointers and
# `long` (clang's __ptr32), so every game structure has its 32-bit layout.
option(VS_PORT_M32 "Build as 32-bit x86" ON)
if(VS_PORT_M32)
    set(CMAKE_C_FLAGS_INIT "-m32")
    set(CMAKE_CXX_FLAGS_INIT "-m32")
    set(CMAKE_EXE_LINKER_FLAGS_INIT "-m32")
endif()
project(VagrantStoryPC C CXX)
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
else()
    if(NOT CMAKE_C_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR "The 64-bit build (VS_PORT_M32=OFF) needs a 64-bit clang: "
            "configure with -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++")
    endif()
endif()

set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)

# Optimised with debug info unless asked otherwise (FORTIFY needs -O).
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

# Flags for the decompiled game sources (kept close to the original build).
# (64-bit: position-independent code, which reaches the image at
# 0x80400000 RIP-relative; the small code model ends at 2 GiB.)
if(VS_PORT_M32)
    add_compile_options(-fno-pic -fno-stack-protector)
else()
    # DWARF 4: what port/tools/typedb.py reads (clang's DWARF 5 indexes
    # addresses and names in tables it does not follow).
    add_compile_options(-fpie -fno-stack-protector -gdwarf-4)
endif()
# -funsigned-char: the PS1 compiler treats plain `char` as unsigned (it
# loads bytes with lbu); x86 GCC defaults to signed, which turns data bytes
# >= 0x80 into negative indices (e.g. sound sequence opcodes).
set(GAME_FLAGS -std=gnu89 -w -fno-builtin -fno-strict-aliasing -fwrapv -fcommon -funsigned-char
    -include ${CMAKE_CURRENT_SOURCE_DIR}/include/psxsys/port_compat.h)
if(CMAKE_C_COMPILER_ID STREQUAL "Clang")
    # Decompiled functions that fall off the end without a value are errors
    # in clang; GCC accepts them (the PS1 compiler did too).
    list(APPEND GAME_FLAGS -Wno-return-mismatch)
endif()
if(NOT VS_PORT_M32)
    list(APPEND GAME_FLAGS -fms-extensions)   # __ptr32
endif()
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
if(NOT VS_PORT_M32)
    # ptr32.py parses the game sources with libclang's Python bindings
    # (pip install libclang), and the launcher needs PyYAML as well.
    set(VS_PTR32_PYTHON "${Python3_EXECUTABLE}" CACHE FILEPATH
        "Python with PyYAML and libclang's bindings, for the 64-bit build")
    execute_process(COMMAND ${VS_PTR32_PYTHON} -c "import yaml, clang.cindex"
        RESULT_VARIABLE VS_HAVE_CINDEX OUTPUT_QUIET ERROR_QUIET)
    if(NOT VS_HAVE_CINDEX EQUAL 0)
        message(FATAL_ERROR "${VS_PTR32_PYTHON} lacks PyYAML or clang.cindex "
            "(pip install pyyaml libclang): set VS_PTR32_PYTHON")
    endif()
    set(VS_CC_LAUNCHER ${VS_PTR32_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/tools/vs_cc.py --ptr32)
    set(VS_HOST_LAUNCHER ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/vs_cc.py --long32)
endif()
execute_process(COMMAND ${Python3_EXECUTABLE} -c "import yaml"
    RESULT_VARIABLE VS_HAVE_YAML OUTPUT_QUIET ERROR_QUIET)
if(NOT VS_HAVE_YAML EQUAL 0)
    message(FATAL_ERROR "Python module 'yaml' (PyYAML) not found for ${Python3_EXECUTABLE}: "
        "it is needed to encode the game's text (port/tools/vs_cc.py).")
endif()
# Rebuild the game objects when the text encoder changes (the launcher
# itself is not a dependency Ninja would see).
set(VS_CC_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/vs_cc.py ${CMAKE_CURRENT_SOURCE_DIR}/tools/ptr32.py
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

# Overlay data reset. On the PS1 each .PRG overlay (title, battle, menus...)
# is read from the disc every time the game loads it, which puts its static
# variables (.data and .bss, both inside the file) back to their initial
# values; some code relies on that (e.g. MAINMENU.PRG's quitDelay counter).
# Here overlays are linked in, so the linker script below gathers each
# overlay's data into its own section, and port/src/overlay_data.c restores
# a startup snapshot of it whenever the game finishes loading that file.
set(VS_OVL_LD ${CMAKE_CURRENT_BINARY_DIR}/overlays.ld)
set(VS_OVL_TABLE ${CMAKE_CURRENT_BINARY_DIR}/generated/pc_overlay_table.h)
set(ovl_ld "/* Generated by port/CMakeLists.txt: one data section per overlay. */\nSECTIONS\n{\n")
set(ovl_table "/* Generated by port/CMakeLists.txt: overlay units and their disc files. */\n")
foreach(f IN LISTS GAME_C)
    get_filename_component(d ${f} DIRECTORY)
    if(d MATCHES "^src/(.+\\.(PRG|BIN))$")
        set(disc_path ${CMAKE_MATCH_1})
        string(MAKE_C_IDENTIFIER ${d} u)
        if(NOT u IN_LIST ovl_units)
            list(APPEND ovl_units ${u})
            string(APPEND ovl_ld "    .vsovl_${u} : {\n        __vsovl_${u}_start = .;\n"
                "        *${u}.dir/*(.data .data.* .bss .bss.* COMMON)\n"
                "        __vsovl_${u}_end = .;\n    }\n")
            string(APPEND ovl_table "PC_OVERLAY(${u}, \"${disc_path}\")\n")
        endif()
    endif()
endforeach()
string(APPEND ovl_ld "}\nINSERT AFTER .data;\n")
file(CONFIGURE OUTPUT ${VS_OVL_LD} CONTENT "${ovl_ld}" @ONLY)
file(CONFIGURE OUTPUT ${VS_OVL_TABLE} CONTENT "${ovl_table}" @ONLY)

# The PS1 build passes the byte size of the titleScreenBg block (TITLE.PRG,
# measured from the converted asset); same value as in src/assets_list.h.
set_source_files_properties(${ROOT}/src/TITLE/TITLE.PRG/22C.c
    PROPERTIES COMPILE_DEFINITIONS MENUBGSZ=0x366D4)

# Port code that reads game structures (e.g. the test bot's state): built
# like the game sources so the structure layouts are identical.
file(GLOB PORT_GAME_SRC CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/game/*.c)
add_library(vs_port_game OBJECT ${PORT_GAME_SRC})
target_compile_options(vs_port_game PRIVATE ${GAME_FLAGS})
target_compile_definitions(vs_port_game PRIVATE ${GAME_DEFS})
target_include_directories(vs_port_game PRIVATE ${GAME_INCS})
target_include_directories(vs_port_game SYSTEM AFTER PRIVATE ${ROOT}/include/psx)
if(NOT VS_PORT_M32)
    set_target_properties(vs_port_game PROPERTIES C_COMPILER_LAUNCHER "${VS_CC_LAUNCHER}")
    set_source_files_properties(${PORT_GAME_SRC} PROPERTIES OBJECT_DEPENDS "${VS_CC_DEPENDS}")
endif()

# Platform layer and the executable.
file(GLOB PORT_SRC CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
set(UNIT_OBJS $<TARGET_OBJECTS:vs_port_game>)
foreach(u IN LISTS UNITS)
    list(APPEND UNIT_OBJS $<TARGET_OBJECTS:${u}>)
endforeach()
add_executable(vagrantstory ${PORT_SRC} ${UNIT_OBJS})
# Platform sources include the PsyQ headers (after the system ones) so they
# implement the libraries with the exact PS1 types and constants.
target_include_directories(vagrantstory PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include/psxsys
    ${CMAKE_CURRENT_BINARY_DIR}/generated)
# The platform layer parses untrusted input (the disc image): harden it.
# (The game objects keep -fno-stack-protector, closer to the original.)
target_compile_options(vagrantstory PRIVATE -std=gnu11 -Wall -Wextra
    -fstack-protector-strong $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=2>
    $<$<COMPILE_LANGUAGE:C>:-idirafter ${ROOT}/include/psx>)
# Optimised in Debug builds too (the AppImage is one): the game's code stays
# at -O0 there, this layer is most of the processor's work.
target_compile_options(vagrantstory PRIVATE $<$<CONFIG:Debug>:-O2>)
# A million pixels per movie picture: 370 ms on the x87, 17 ms with SSE.
set_source_files_properties(src/movie.c PROPERTIES COMPILE_OPTIONS "-O3;-ffast-math;$<$<BOOL:${VS_PORT_M32}>:-msse2;-mfpmath=sse>")
if(NOT VS_PORT_M32)
    # The PsyQ types it shares with the game keep their 32-bit `long`.
    set_target_properties(vagrantstory PROPERTIES C_COMPILER_LAUNCHER "${VS_HOST_LAUNCHER}")
    set_source_files_properties(${PORT_SRC} PROPERTIES OBJECT_DEPENDS "${VS_CC_DEPENDS}")
endif()
# Executable placed inside the PS1 24-bit address window (see pc_platform.h).
# SDL3 (32-bit): window and input. Point CMAKE_PREFIX_PATH at a 32-bit SDL3
# install, e.g. -DCMAKE_PREFIX_PATH=$HOME/.local/opt/sdl3-32.
find_package(SDL3 REQUIRED CONFIG COMPONENTS SDL3-shared)
target_link_libraries(vagrantstory PRIVATE m SDL3::SDL3 vs_editor)
# --vulkan needs only Vulkan's headers (the loader comes through SDL).
include(CheckIncludeFile)
check_include_file(vulkan/vulkan_core.h VS_HAVE_VULKAN_HEADERS)
if(VS_HAVE_VULKAN_HEADERS)
    target_compile_definitions(vagrantstory PRIVATE PC_VULKAN)
else()
    message(STATUS "No Vulkan headers: --vulkan will not be available")
endif()

# The editor (F1): Dear ImGui and its tools, in their own shared library so
# that their state is outside the executable's .data/.bss (save states).
file(GLOB EDITOR_SRC CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/editor/*.cpp)
add_library(vs_editor SHARED ${EDITOR_SRC}
    editor/imgui/imgui.cpp editor/imgui/imgui_draw.cpp editor/imgui/imgui_tables.cpp
    editor/imgui/imgui_widgets.cpp editor/imgui/backends/imgui_impl_sdl3.cpp
    editor/imgui/backends/imgui_impl_sdlrenderer3.cpp editor/imgui/backends/imgui_impl_opengl3.cpp)
target_include_directories(vs_editor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/editor/imgui
    ${CMAKE_CURRENT_SOURCE_DIR}/editor ${CMAKE_CURRENT_SOURCE_DIR}/include/psxsys)
target_compile_features(vs_editor PRIVATE cxx_std_17)
target_compile_options(vs_editor PRIVATE -O2 -fPIC -fvisibility=hidden -fstack-protector-strong)
target_compile_definitions(vs_editor PRIVATE "IMGUI_IMPL_API=" "PC_EDITOR_BUILD")
target_link_libraries(vs_editor PRIVATE SDL3::SDL3)
if(VS_GLIBC32_DIR)
    target_link_options(vs_editor PRIVATE -B${VS_GLIBC32_DIR} -L${VS_GLIBC32_DIR})
endif()

# The inspector's types (EXE.types) from the debug info, after each link.
# Needs pyelftools; VS_TYPEDB_PYTHON can name a Python that has it (a venv).
find_package(Python3 COMPONENTS Interpreter)
set(VS_TYPEDB_PYTHON "${Python3_EXECUTABLE}" CACHE FILEPATH "Python with pyelftools, for the editor's types")
if(VS_TYPEDB_PYTHON)
    add_custom_command(TARGET vagrantstory POST_BUILD
        COMMAND ${VS_TYPEDB_PYTHON} ${CMAKE_CURRENT_SOURCE_DIR}/tools/typedb.py $<TARGET_FILE:vagrantstory>
        VERBATIM)
endif()
target_link_options(vagrantstory PRIVATE -no-pie -Wl,-Ttext-segment=0x80400000
    -Wl,-z,relro,-z,now,-z,noexecstack
    -Wl,--defsym=vs_scratch=0x1F800000
    -Wl,--defsym=D_80030FE4=0x80030FE4 -Wl,--defsym=D_80069C0C=0x80069C0C
    -Wl,-T,${VS_OVL_LD})
set_property(TARGET vagrantstory APPEND PROPERTY LINK_DEPENDS ${VS_OVL_LD})
if(CMAKE_C_COMPILER_ID STREQUAL "Clang")
    # The overlay script (INSERT AFTER) and -Ttext-segment are GNU ld's.
    target_link_options(vagrantstory PRIVATE -fuse-ld=bfd)
endif()
if(NOT VS_PORT_M32)
    # A fixed address above 2 GiB: the C start files of a non-PIE program
    # use 32-bit absolute relocations there, so take the PIE ones (Scrt1.o,
    # crtbeginS.o), which work in any position.
    foreach(f Scrt1.o crti.o crtbeginS.o crtendS.o crtn.o)
        execute_process(COMMAND ${CMAKE_C_COMPILER} -print-file-name=${f}
            OUTPUT_VARIABLE path OUTPUT_STRIP_TRAILING_WHITESPACE)
        string(MAKE_C_IDENTIFIER ${f} id)
        set(VS_CRT_${id} ${path})
    endforeach()
    target_link_options(vagrantstory PRIVATE -nostartfiles
        ${VS_CRT_Scrt1_o} ${VS_CRT_crti_o} ${VS_CRT_crtbeginS_o})
    target_link_libraries(vagrantstory PRIVATE ${VS_CRT_crtendS_o} ${VS_CRT_crtn_o})
endif()

# Solus ships no 32-bit crt files without glibc-32bit-devel: allow a local copy.
set(VS_GLIBC32_DIR "" CACHE PATH "Directory with 32-bit crt1.o/crti.o/libc.so script")
if(VS_GLIBC32_DIR)
    target_link_options(vagrantstory PRIVATE -B${VS_GLIBC32_DIR} -L${VS_GLIBC32_DIR})
endif()
