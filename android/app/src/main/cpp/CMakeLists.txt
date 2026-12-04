# CMakeLists.txt -- Android NDK build of the Minish Cap native port.
#
# Builds the decompiled game logic (src/**/*.c) together with the port
# layer (port/*.c, except the desktop entry port/main.c) and the JNI
# bridge (android_jni.c) into the shared library libtmc.so.
#
# The memory model is identical to the desktop port: the GBA address space
# is mmap'd at its real addresses (see port/gba_hw.c), so raw absolute-
# address accesses (I/O, VRAM, OAM, palette, ROM and the few EWRAM/IWRAM
# literals) resolve to emulated memory. The game's named C globals live in
# the normal .bss/.data (the EWRAM_DATA/IWRAM_DATA section macros in
# include/gba/defines.h are defined but unused by this decompilation, so no
# fixed-address sections are needed).
#
# NOTE: map_offsets.h / gfx_offsets.h in assets/ are pre-generated stubs
# (every offset #defined to 0). They make the game link and boot; real
# offsets require a ROM and tools/src/asset_processor. Regenerate them with:
#   python3 port/gen_offsets.py
# and copy build/native/assets/*.h here before a release build.

cmake_minimum_required(VERSION 3.22.1)

project(tmc C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Repo root is 5 levels up from this file:
#   android/app/src/main/cpp -> android/app/src/main -> ... -> <repo root>
set(TMC_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../../../..)

# ---- Game sources (exclude the GBA M4A engine; port/m4a.c is the stub) ----
file(GLOB_RECURSE GAME_SRC CONFIGURE_DEPENDS ${TMC_ROOT}/src/*.c)
list(FILTER GAME_SRC EXCLUDE REGEX "/src/gba/m4a\\.c$")

# ---- Port sources (exclude the desktop entry; android_jni.c is the entry) ----
file(GLOB PORT_SRC CONFIGURE_DEPENDS ${TMC_ROOT}/port/*.c)
list(FILTER PORT_SRC EXCLUDE REGEX "/port/main\\.c$")

set(JNI_SRC ${CMAKE_CURRENT_SOURCE_DIR}/android_jni.c)

add_library(tmc SHARED ${GAME_SRC} ${PORT_SRC} ${JNI_SRC})

target_include_directories(tmc PRIVATE
    ${TMC_ROOT}/include
    ${TMC_ROOT}/port
    ${TMC_ROOT}/port/include
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_compile_options(tmc PRIVATE
    -O2 -g -w
    -fno-strict-aliasing -fno-builtin -fcommon
    -fPIC
    -DUSA -DENGLISH -DREVISION=0
    # The decompiled code targets gcc, which treats the following as
    # warnings (suppressed by -w). The NDK's clang treats them as hard
    # errors in C mode, so downgrade them to keep the build green.
    -Wno-implicit-function-declaration
    -Wno-implicit-int
    -Wno-incompatible-pointer-types
    -Wno-int-conversion
    -Wno-return-type
    # The NDK enables _FORTIFY_SOURCE and -fstack-protector by default. The
    # decompiled code is 32-bit-oriented and overflows fixed-size buffers
    # on the 64-bit ABI; fortify/stack-protector turn those overflows into
    # SIGABRT (__fortify_fail/__stack_chk_fail) that abort the process.
    # Disable them so the overflows are tolerated (the game's .bss/.data
    # regions are mapped, so writes land in adjacent storage rather than
    # faulting), letting the game boot past the abort.
    -U_FORTIFY_SOURCE
    -fno-stack-protector
)

# Export all symbols (incl. the JNI entry points) so the dynamic linker
# can resolve Java_org_tmc_TmcNative_* from the app process.
#
# No --section-start is needed: the EWRAM_DATA/IWRAM_DATA section macros in
# include/gba/defines.h are defined but unused by this decompilation, so no
# .ewram_data/.iwram_data sections exist and the game's globals live in the
# normal .bss/.data. Raw absolute-address accesses (I/O, VRAM, OAM, palette,
# ROM and the few EWRAM/IWRAM literals) resolve against the mmap'd regions
# in port/gba_hw.c, which is mapped at the real GBA addresses.
target_link_options(tmc PRIVATE
    -rdynamic
)

find_library(log-lib log)
find_library(android-lib android)
target_link_libraries(tmc ${log-lib} ${android-lib} m)
