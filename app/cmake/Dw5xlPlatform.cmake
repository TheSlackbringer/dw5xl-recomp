# Compiler and platform options shared by the dw5xl targets.
# With GCC-style compilers (the Linux build) these expand to exactly the flags
# the targets used before Windows support: -march=x86-64-v3 and, for lifted VU1
# code, -frounding-math -ffp-contract=off.

# The CPU the game is compiled for (issue 056). The player's PC compiles its own copy, so the launcher picks the level
# from the PC's CPU (setup/cpu_level.cpp). Developer builds and CI stay on the default.
set(DW5XL_CPU_LEVEL x86-64-v3 CACHE STRING "CPU to compile the game for: x86-64-v3 (AVX2), or avx (older CPUs)")
set_property(CACHE DW5XL_CPU_LEVEL PROPERTY STRINGS x86-64-v3 avx)
if(DW5XL_CPU_LEVEL STREQUAL "x86-64-v3")
    set(DW5XL_MARCH -march=x86-64-v3)
elseif(DW5XL_CPU_LEVEL STREQUAL "avx")
    set(DW5XL_MARCH -march=x86-64-v2 -mavx)
else()
    message(FATAL_ERROR "DW5XL_CPU_LEVEL must be x86-64-v3 or avx")
endif()

if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # clang-cl (recommended on Windows): same LLVM code generation as Linux.
    # Plain -f options are ignored by clang-cl, so pass them through /clang:.
    set(DW5XL_ARCH_FLAGS ${DW5XL_MARCH})
    set(DW5XL_STRICT_FP_FLAGS /clang:-frounding-math /clang:-ffp-contract=off)
elseif(MSVC)
    # cl.exe: nearest equivalents. Not bit-identical with the clang builds.
    set(DW5XL_ARCH_FLAGS /arch:AVX2)
    if(DW5XL_CPU_LEVEL STREQUAL "avx")
        set(DW5XL_ARCH_FLAGS /arch:AVX)
    endif()
    set(DW5XL_STRICT_FP_FLAGS /fp:strict)
else()
    set(DW5XL_ARCH_FLAGS ${DW5XL_MARCH})
    set(DW5XL_STRICT_FP_FLAGS -frounding-math -ffp-contract=off)
endif()

# Windows-only target settings; a no-op elsewhere.
function(dw5xl_windows_target_options target)
    if(NOT WIN32)
        return()
    endif()
    get_target_property(target_type ${target} TYPE)
    if(MSVC)
        # Unity batches of generated code exceed the default COFF section limit.
        target_compile_options(${target} PRIVATE /bigobj)
        if(target_type STREQUAL "EXECUTABLE")
            # Windows reserves 1 MiB of stack per thread by default (Linux: 8 MiB);
            # std::thread uses the executable's reserve. Same values as ps2EntryRunner.
            target_link_options(${target} PRIVATE /STACK:16777216 /FORCE:MULTIPLE /MANIFEST:NO)
        endif()
    elseif(target_type STREQUAL "EXECUTABLE") # MinGW (llvm-mingw): same stack reserve
        target_link_options(${target} PRIVATE -Wl,--stack,16777216)
    endif()
    if(target_type STREQUAL "EXECUTABLE")
        # UTF-8 process code page (Windows 10 1903+): argv and narrow file APIs take UTF-8 paths, so folders with
        # non-ASCII characters work (issue 011). MSVC: /MANIFEST:NO above, this resource is the manifest.
        target_sources(${target} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../../tools/windows/utf8.rc")
    endif()
    if(target_type STREQUAL "EXECUTABLE")
        # The DLLs every executable needs, copied once by one target the executables wait for. A copy after
        # each link raced when several executables linked at once (CI: "Error copying file ... libwebp.dll").
        dw5xl_runtime_dlls_target()
        add_dependencies(${target} dw5xl_runtime_dlls)
    endif()
endfunction()

# Copies the FFmpeg DLLs and llvm-mingw's C++ runtime (a player's PC has no other copy, issue 011) into the
# folder of the app's executables (the app build folder).
function(dw5xl_runtime_dlls_target)
    if(TARGET dw5xl_runtime_dlls)
        return()
    endif()
    set(dest "${CMAKE_CURRENT_BINARY_DIR}")
    set(commands)
    if(PS2X_FFMPEG_BIN_DIR AND PS2X_COPY_FFMPEG_DLLS_SCRIPT)
        list(APPEND commands COMMAND "${CMAKE_COMMAND}" "-Dsource_dir=${PS2X_FFMPEG_BIN_DIR}" "-Ddest_dir=${dest}"
             -P "${PS2X_COPY_FFMPEG_DLLS_SCRIPT}")
    endif()
    if(NOT MSVC AND LLVM_MINGW_ROOT)
        list(APPEND commands COMMAND "${CMAKE_COMMAND}" -E copy_if_different
             "${LLVM_MINGW_ROOT}/x86_64-w64-mingw32/bin/libc++.dll"
             "${LLVM_MINGW_ROOT}/x86_64-w64-mingw32/bin/libunwind.dll" "${dest}")
    endif()
    if(NOT commands)
        set(commands COMMAND "${CMAKE_COMMAND}" -E true)
    endif()
    add_custom_target(dw5xl_runtime_dlls ALL ${commands} VERBATIM)
    if(TARGET ffmpeg_external)
        add_dependencies(dw5xl_runtime_dlls ffmpeg_external)
    endif()
endfunction()
