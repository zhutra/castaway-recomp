cmake_minimum_required(VERSION 3.20)
project(ps2-native-recomp CXX)

# Only clang builds the project (Clang, AppleClang, llvm-mingw; emcc is clang too): the vector units use clang builtins such as
# __builtin_elementwise_min and __builtin_reduce_or (ps2/vu_ops.hpp) that GCC and MSVC lack. Stop here with a clear message
# instead of hundreds of compile errors later. scripts/cxx.sh finds a clang++.
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "ps2-native-recomp needs clang++ (Clang, AppleClang, llvm-mingw or Emscripten's emcc), but the C++ compiler "
        "is ${CMAKE_CXX_COMPILER_ID} (${CMAKE_CXX_COMPILER}). The code uses clang builtins that other compilers lack. "
        "Install clang and configure again with -DCMAKE_CXX_COMPILER=clang++ in a new build folder (scripts/cxx.sh picks one).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PS2_GENERATED "" CACHE PATH "Folder with the C++ generated for a game")
set(PS2_RUNTIME_LIB "" CACHE FILEPATH "libps2runtime.a built earlier from this source tree (scripts/runtime.sh); a game links it instead of compiling the runtime again")

# ps2run.exe with no DLL next to it (SDL2 and winpthread linked in): the single-file pack (scripts/extract_disc.py bundle). The normal Windows build
# keeps SDL2.dll beside the program.
option(PS2_NETPLAY "Build experimental librats netplay and session discovery" OFF)
option(PS2_WIN_STATIC "Link ps2run.exe fully static, for the single-file pack" OFF)
option(PS2_REQUIRE_SDL2 "Require SDL2 for a playable native runner" OFF)
option(PS2_GS_PCSX2 "Build PCSX2's graphics part (pcsx2-gs, GPL) and link it into ps2run; PS2_GS=pcsx2 draws with it" OFF)

if(PS2_REQUIRE_SDL2)
    if(WIN32)
        list(APPEND CMAKE_PREFIX_PATH "${CMAKE_SOURCE_DIR}/third_party/sdl2")
        set(SDL2_NO_MWINDOWS ON)
    endif()
    find_package(SDL2 QUIET)
    if(NOT TARGET SDL2::SDL2 AND UNIX AND NOT CMAKE_CROSSCOMPILING AND NOT CMAKE_DISABLE_FIND_PACKAGE_SDL2)
        find_program(SDL2_CONFIG_EXECUTABLE NAMES sdl2-config)
        if(SDL2_CONFIG_EXECUTABLE)
            execute_process(COMMAND "${SDL2_CONFIG_EXECUTABLE}" --cflags
                RESULT_VARIABLE SDL2_CFLAGS_STATUS OUTPUT_VARIABLE SDL2_CFLAGS OUTPUT_STRIP_TRAILING_WHITESPACE)
            execute_process(COMMAND "${SDL2_CONFIG_EXECUTABLE}" --libs
                RESULT_VARIABLE SDL2_LIBS_STATUS OUTPUT_VARIABLE SDL2_LIBS OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(SDL2_CFLAGS_STATUS STREQUAL "0" AND SDL2_LIBS_STATUS STREQUAL "0" AND SDL2_LIBS)
                separate_arguments(SDL2_CFLAGS_LIST NATIVE_COMMAND "${SDL2_CFLAGS}")
                separate_arguments(SDL2_LIBS_LIST NATIVE_COMMAND "${SDL2_LIBS}")
                include(CheckCXXSourceCompiles)
                set(PS2_SAVED_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS}")
                set(PS2_SAVED_REQUIRED_LIBRARIES "${CMAKE_REQUIRED_LIBRARIES}")
                set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} ${SDL2_CFLAGS}")
                set(CMAKE_REQUIRED_LIBRARIES ${SDL2_LIBS_LIST})
                unset(PS2_SDL2_CONFIG_WORKS CACHE)
                check_cxx_source_compiles("#include <SDL.h>\nint main() { SDL_Init(0); SDL_Quit(); }" PS2_SDL2_CONFIG_WORKS)
                set(CMAKE_REQUIRED_FLAGS "${PS2_SAVED_REQUIRED_FLAGS}")
                set(CMAKE_REQUIRED_LIBRARIES "${PS2_SAVED_REQUIRED_LIBRARIES}")
                if(PS2_SDL2_CONFIG_WORKS)
                    add_library(SDL2::SDL2 INTERFACE IMPORTED)
                    set_target_properties(SDL2::SDL2 PROPERTIES
                        INTERFACE_COMPILE_OPTIONS "${SDL2_CFLAGS_LIST}"
                        INTERFACE_LINK_LIBRARIES "${SDL2_LIBS_LIST}")
                    set(SDL2_FOUND TRUE)
                endif()
            endif()
        endif()
    endif()
    if(NOT SDL2_FOUND OR NOT TARGET SDL2::SDL2)
        message(FATAL_ERROR "SDL2 development files were not found or are unusable. Install or repair the SDL2 development package again. On SteamOS the package is sdl2; check that its headers and libraries are installed.")
    endif()
endif()

if(WIN32)
    add_link_options(-static-libgcc -static-libstdc++)
    if(PS2_WIN_STATIC)
        add_link_options(-static)
    endif()
endif()

if(PS2_GS_PCSX2)
    include(cmake/pcsx2-gs.cmake)
endif()

add_executable(eerecomp
    recomp/main.cpp
    recomp/r5900.cpp
    recomp/elf.cpp
    recomp/analysis.cpp
    recomp/codegen.cpp
    recomp/eerecomp_gen.cpp
    recomp/snr2.cpp)
target_include_directories(eerecomp PRIVATE runtime/include)
target_compile_options(eerecomp PRIVATE -Wall -Wextra)

add_executable(vurecomp recomp/vurecomp.cpp recomp/vurecomp_gen.cpp)
target_include_directories(vurecomp PRIVATE runtime/include)
target_compile_options(vurecomp PRIVATE -Wall -Wextra)

find_package(Threads REQUIRED)

if(PS2_NETPLAY)
    # Netplay room discovery and peer transport use librats: encrypted/authenticated
    # P2P channels, mDNS on a LAN, and Mainline DHT across the Internet. Pin a
    # known release so the build does not silently change when upstream master moves.
    include(FetchContent)
    set(RATS_BUILD_CLIENT OFF CACHE BOOL "" FORCE)
    set(RATS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(RATS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(RATS_BINDINGS OFF CACHE BOOL "" FORCE)
    set(RATS_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
    set(RATS_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
    set(RATS_STORAGE OFF CACHE BOOL "" FORCE)
    set(RATS_INSTALL OFF CACHE BOOL "" FORCE)
    set(RATS_VERSION_OVERRIDE 3.0.8 CACHE STRING "" FORCE)
    FetchContent_Declare(librats
        GIT_REPOSITORY https://github.com/librats/librats.git
        GIT_TAG a1c29143a8cd82bb43a3b3067410121cfea207b1) # 3.0.8
    FetchContent_MakeAvailable(librats)

    function(ps2_link_librats target)
        target_compile_definitions(${target} PRIVATE PS2_NETPLAY)
        target_link_libraries(${target} PRIVATE rats)
        if(WIN32)
            target_link_libraries(${target} PRIVATE ws2_32 iphlpapi bcrypt advapi32)
        endif()
    endfunction()
endif()

if(PS2_RUNTIME_LIB)
    set(PS2_PREBUILT ON)
    set(PS2_API INTERFACE)
    add_library(ps2runtime STATIC IMPORTED)
    set_target_properties(ps2runtime PROPERTIES IMPORTED_LOCATION "${PS2_RUNTIME_LIB}")
else()
    set(PS2_PREBUILT OFF)
    set(PS2_API PUBLIC)
    add_library(ps2runtime STATIC
        runtime/src/memory.cpp
        runtime/src/os.cpp
        runtime/src/dispatch.cpp
        runtime/src/interp.cpp
        runtime/src/ee_tier1.cpp
        recomp/r5900.cpp
        runtime/src/system.cpp
        runtime/src/snapshot_pages.cpp
        runtime/src/snapshot.cpp
        runtime/src/kernel.cpp
        runtime/src/hw.cpp
        runtime/src/cop.cpp
        runtime/src/disc.cpp
        runtime/src/disc_folder.cpp
        runtime/src/disc_bundle.cpp
        runtime/src/inflate.cpp
        runtime/src/dmac.cpp
        runtime/src/vif.cpp
        runtime/src/vu_micro.cpp
        runtime/src/vu_jit.cpp
        runtime/src/vu_jit_web.cpp
        runtime/src/live_build.cpp
        runtime/src/vu_live.cpp
        runtime/src/ee_live.cpp
        runtime/src/ipu/idct.cpp
        runtime/src/ipu/ipu.cpp
        runtime/src/gs/gs.cpp
        runtime/src/gs/gif.cpp
        runtime/src/gs/queue.cpp
        runtime/src/gs/raster.cpp
        runtime/src/iop/cpu.cpp
        runtime/src/iop/iop_live.cpp
        runtime/src/iop/kernel.cpp
        runtime/src/iop/libs.cpp
        runtime/src/iop/hw.cpp
        runtime/src/iop/spu2.cpp
        runtime/src/iop/usb.cpp
        runtime/src/iop/sio2.cpp
        runtime/src/iop/io.cpp
        runtime/src/iop/cdvd.cpp
        runtime/src/iop/sif.cpp
        runtime/src/iop/romdir.cpp
        runtime/src/iop/mcfs.cpp
        runtime/src/iop/cdvdfsv.cpp)
    target_compile_options(ps2runtime PRIVATE -Wall -Wextra)
    # the interpreter (runtime/src/interp.cpp) decodes with the recompiler's tables
    target_include_directories(ps2runtime PRIVATE recomp)
    # Vector programs the build does not know are compiled while the game runs (runtime/src/vu_live.cpp, docs/vu-live.md): the
    # generator is the one of the vurecomp tool, and the headers its output includes are embedded in the runner.
    target_sources(ps2runtime PRIVATE recomp/vurecomp_gen.cpp)
    # Main processor code that the build does not know is translated, compiled and loaded while the game runs too
    # (runtime/src/ee_live.cpp, docs/ee-live.md): the translator is the one of the eerecomp tool, and the headers its output includes
    # are embedded in the runner as well.
    target_sources(ps2runtime PRIVATE recomp/eerecomp_gen.cpp recomp/codegen.cpp recomp/analysis.cpp recomp/elf.cpp recomp/snr2.cpp)
    foreach(entry "cpu:Cpu" "fpu:Fpu" "vu:Vu" "vu_ops:VuOps" "memory:Memory" "mmi:Mmi" "generated:Generated" "ee_live_abi:EeLiveAbi")
        string(REPLACE ":" ";" pair "${entry}")
        list(GET pair 0 hdr)
        list(GET pair 1 sym)
        set(live_hdr "${CMAKE_BINARY_DIR}/live_hdr_${hdr}.cpp")
        add_custom_command(OUTPUT "${live_hdr}"
            COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/include/ps2/${hdr}.hpp -DOUT=${live_hdr} -DNAME=kLiveHdr${sym} -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
            DEPENDS runtime/include/ps2/${hdr}.hpp cmake/embed.cmake VERBATIM)
        target_sources(ps2runtime PRIVATE "${live_hdr}")
    endforeach()
    # the compiler this runner was built with is the last place vu_live.cpp looks for one
    set(PS2_LIVE_DEFAULT_CXX "${CMAKE_CXX_COMPILER}" CACHE STRING "The compiler the runner tries when no other is beside it; a release names no path of the PC it was built on")
    set_property(SOURCE runtime/src/live_build.cpp APPEND PROPERTY COMPILE_DEFINITIONS "PS2_LIVE_DEFAULT_CXX=\"${PS2_LIVE_DEFAULT_CXX}\"")
endif()
if(NOT WIN32)
    target_link_libraries(ps2runtime ${PS2_API} ${CMAKE_DL_LIBS})  # vu_live.cpp loads libraries with dlopen
endif()
target_include_directories(ps2runtime ${PS2_API} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/include")

set(PS2_WGPU_DIR "${CMAKE_SOURCE_DIR}/third_party/wgpu-native" CACHE PATH "wgpu-native release folder")
if(EXISTS "${PS2_WGPU_DIR}/lib/libwgpu_native.a")
    set(PS2_GS_WGSL "${CMAKE_BINARY_DIR}/gs_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_GS_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/gs.wgsl -DOUT=${PS2_GS_WGSL} -DNAME=kGsShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/gs.wgsl cmake/embed.cmake VERBATIM)
    set(PS2_BLIT_WGSL "${CMAKE_BINARY_DIR}/blit_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_BLIT_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/blit.wgsl -DOUT=${PS2_BLIT_WGSL} -DNAME=kBlitShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/blit.wgsl cmake/embed.cmake VERBATIM)
    # The experimental hardware drawing path (hwdraw*, hwcache*, hwstat*): off unless PS2_GPU_HW=1 is set. The browser build
    # compiles the three files as empty stubs and embeds none of its shaders.
    set(PS2_HW_SOURCES runtime/src/gs/gpu/hwdraw.cpp runtime/src/gs/gpu/hwstat.cpp runtime/src/gs/gpu/hwcache.cpp)
    set(PS2_HW_WGSL "${CMAKE_BINARY_DIR}/hw_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_HW_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/hwdraw.wgsl -DOUT=${PS2_HW_WGSL} -DNAME=kHwShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/hwdraw.wgsl cmake/embed.cmake VERBATIM)
    set(PS2_CACHE_WGSL "${CMAKE_BINARY_DIR}/cache_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_CACHE_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/hwcache.wgsl -DOUT=${PS2_CACHE_WGSL} -DNAME=kCacheShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/hwcache.wgsl cmake/embed.cmake VERBATIM)
    set(PS2_HW_SYNC_WGSL "${CMAKE_BINARY_DIR}/hw_sync_wgsl.cpp")
    add_custom_command(OUTPUT "${PS2_HW_SYNC_WGSL}"
        COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/runtime/src/gs/gpu/hwdraw_sync.wgsl -DOUT=${PS2_HW_SYNC_WGSL} -DNAME=kHwSyncShader -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS runtime/src/gs/gpu/hwdraw_sync.wgsl cmake/embed.cmake VERBATIM)
    list(APPEND PS2_HW_SOURCES "${PS2_HW_WGSL}" "${PS2_HW_SYNC_WGSL}" "${PS2_CACHE_WGSL}")
    if(NOT PS2_PREBUILT)
        target_sources(ps2runtime PRIVATE runtime/src/gs/gpu/gpu.cpp runtime/src/gs/gpu/pcsx2tex.cpp runtime/src/gs/gpu/tiles.cpp runtime/src/gs/gpu/d3d11_probe.cpp "${PS2_GS_WGSL}" "${PS2_BLIT_WGSL}" ${PS2_HW_SOURCES})
    endif()
    target_compile_definitions(ps2runtime ${PS2_API} PS2_GPU)
    if(NOT PS2_PREBUILT)
        target_include_directories(ps2runtime PRIVATE "${PS2_WGPU_DIR}/include")
    endif()
    if(WIN32)
        target_link_libraries(ps2runtime ${PS2_API} "${PS2_WGPU_DIR}/lib/libwgpu_native.a" ws2_32 userenv ntdll synchronization pthread m)
    else()
        target_link_libraries(ps2runtime ${PS2_API} "${PS2_WGPU_DIR}/lib/libwgpu_native.a" dl pthread m)
    endif()
    if(APPLE)
        target_link_libraries(ps2runtime ${PS2_API} "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework CoreFoundation" "-framework IOKit" "-framework IOSurface" objc)
    endif()
endif()

find_package(Threads REQUIRED)
if(PS2_GENERATED)
    file(GLOB PS2_UNITS CONFIGURE_DEPENDS "${PS2_GENERATED}/*.cpp")
    add_library(ps2game STATIC ${PS2_UNITS})
    # a unit that crashed the compiler is built with lower optimization (scripts/build_units.sh); no list, no change
    include("${CMAKE_SOURCE_DIR}/cmake/lowopt.cmake")
    ps2_lowopt_apply(ps2game)
    target_include_directories(ps2game PRIVATE "${PS2_GENERATED}")
    target_link_libraries(ps2game PUBLIC ps2runtime)
    target_compile_options(ps2game PRIVATE -Wno-unused-label -Wno-unused-variable)

    add_executable(ps2run host/main.cpp host/crash.cpp host/switch_file.cpp)  # crash.cpp: the lines a crash writes to the log; switch_file.cpp: switches.txt
    target_link_libraries(ps2run PRIVATE ps2game ps2runtime Threads::Threads)
    if(PS2_NETPLAY)
        target_sources(ps2run PRIVATE host/lobby.cpp host/netplay.cpp)
        ps2_link_librats(ps2run)
    endif()
    if(PS2_GS_PCSX2)
        ps2_link_pcsx2_gs(ps2run)
        target_compile_definitions(ps2run PRIVATE PS2_GS_PCSX2)  # host/main.cpp offers it to the runtime; PS2_GS=pcsx2 takes it
    endif()
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND NOT CMAKE_OSX_ARCHITECTURES MATCHES "arm64")
        # says it in one sentence when this PC lacks the AVX2 the rest was compiled for; itself compiled for any x86-64, whatever
        # $CXXFLAGS and scripts/cxx.sh ask for (these options come behind CMAKE_CXX_FLAGS)
        target_sources(ps2run PRIVATE host/cpu_check.cpp)
        set_source_files_properties(host/cpu_check.cpp PROPERTIES COMPILE_OPTIONS "-march=x86-64;-mno-avx")
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_sources(ps2run PRIVATE host/profile.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_PROFILE)
        target_link_libraries(ps2run PRIVATE rt)  # timer_create lives in librt before glibc 2.34 (#197)
    elseif(WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_sources(ps2run PRIVATE host/profile_win.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_PROFILE)
        target_link_libraries(ps2run PRIVATE winmm)
    endif()
    if(WIN32)
        target_link_libraries(ps2run PRIVATE ws2_32)
        # The main thread of a headless run (and the window thread) get 1 MB on Windows, 8 MB on Linux; the emulation thread's own
        # size is set in host/big_stack_thread.hpp. Untested on Windows (no Windows build on the Linux PC): the llvm-mingw linker
        # (lld) takes --stack,<bytes> as the stack reserve of the executable.
        # PS2_WIN_SMALL_STACK=ON (scripts/wine-bench.sh build --small-stack) builds the old way, with Windows' default 1 MB stacks, to
        # check that the test bench still sees the stack overflow of public issue 42 (docs/wine-bench.md).
        option(PS2_WIN_SMALL_STACK "Windows: no big stacks (the behavior before lane boot-stack), only for the test bench" OFF)
        if(PS2_WIN_SMALL_STACK)
            target_compile_definitions(ps2run PRIVATE PS2_SMALL_STACK)
        else()
            target_link_options(ps2run PRIVATE -Wl,--stack,16777216)
        endif()
        list(APPEND CMAKE_PREFIX_PATH "${CMAKE_SOURCE_DIR}/third_party/sdl2")
        set(SDL2_NO_MWINDOWS ON)
    endif()
    if(NOT PS2_REQUIRE_SDL2)
        find_package(SDL2 QUIET)
    endif()
    if(SDL2_FOUND)
        target_sources(ps2run PRIVATE host/window.cpp host/mic.cpp host/keymap.cpp host/settings_panel.cpp host/stretch.cpp)
        target_compile_definitions(ps2run PRIVATE PS2_WINDOW)
        if(WIN32 AND PS2_WIN_STATIC AND TARGET SDL2::SDL2-static)
            target_link_libraries(ps2run PRIVATE SDL2::SDL2-static)
        else()
            target_link_libraries(ps2run PRIVATE SDL2::SDL2)
            if(WIN32)
                list(APPEND PS2_DLL_COPIES COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:SDL2::SDL2> $<TARGET_FILE_DIR:ps2run>)
            endif()
        endif()
        if(WIN32)
            # Microsoft's shader compiler for Direct3D 12 (scripts/fetch_dxc.sh): used when the two DLLs sit next to ps2run.exe,
            # FXC otherwise. Not shipped with the source: each PC downloads it.
            foreach(dxc_dll dxcompiler.dll dxil.dll)
                if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/dxc/${dxc_dll}")
                    list(APPEND PS2_DLL_COPIES COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/third_party/dxc/${dxc_dll}" $<TARGET_FILE_DIR:ps2run>)
                endif()
            endforeach()
            # The DLLs go next to ps2run.exe from a target of their own, not from a POST_BUILD step of ps2run: CMake joins post-build
            # commands into the link command as a nested cmd.exe /C "..." line, and a folder name with & ( or ) in it breaks that
            # nesting (the unquoted part reaches cmd.exe). A target of its own is one plain command line.
            if(PS2_DLL_COPIES)
                add_custom_target(ps2run_dlls ALL ${PS2_DLL_COPIES} VERBATIM)
                add_dependencies(ps2run ps2run_dlls)
            endif()
            # A window (GUI) program, so a double-click or a shortcut opens no console window (-mwindows; SDL2_NO_MWINDOWS above
            # keeps SDL's own package from adding it). The entry point still reaches main() in host/main.cpp, which gives stdout
            # and stderr back: a pipe or file of the parent as it is, else the console of the parent, else NUL.
            set_target_properties(ps2run PROPERTIES WIN32_EXECUTABLE ON)
            enable_language(RC)
            target_sources(ps2run PRIVATE castaway/icon.rc)
        endif()
        # the window of the first start (castaway/first_start.sh does the work): ninja ps2firststart. On Windows it is the program the
        # player opens; it also starts the game.
        if(NOT APPLE)
            add_executable(ps2firststart EXCLUDE_FROM_ALL host/first_start.cpp host/settings_panel.cpp)
            target_include_directories(ps2firststart PRIVATE runtime/include)
            if(WIN32)
                target_sources(ps2firststart PRIVATE castaway/icon.rc)
            endif()
            if(WIN32 AND PS2_WIN_STATIC AND TARGET SDL2::SDL2-static)
                target_link_libraries(ps2firststart PRIVATE SDL2::SDL2-static)
                target_link_options(ps2firststart PRIVATE -static -mwindows)
                target_compile_definitions(ps2firststart PRIVATE SDL_MAIN_HANDLED)
            else()
                target_link_libraries(ps2firststart PRIVATE SDL2::SDL2)
            endif()
        endif()
    endif()
endif()
