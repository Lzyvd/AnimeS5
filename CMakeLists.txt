cmake_minimum_required(VERSION 3.16)

set(BOREALIS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/borealis)
set(BOREALIS_LIBRARY ${BOREALIS_DIR}/library)

# Platform options, including PLATFORM_PS5.
include(${BOREALIS_LIBRARY}/cmake/commonOption.cmake)

# A native title cannot load the dynamic libvulkan.so, and a static RADV
# archive is not part of the pinned dependencies, so the OpenGL backend - the
# static ps5-opengl SDK the title build links - is the default.
option(USE_VULKAN "Use the Vulkan backend on PS5" OFF)
if (USE_VULKAN)
    list(APPEND APP_PLATFORM_OPTION -DBOREALIS_USE_VULKAN)
endif ()

# A PS5 native title is a folder the console registers on the home screen;
# a payload is an ELF a browser launcher starts. The title is the default
# because it is what PS5upload recognises as an application folder.
cmake_dependent_option(PS5_NATIVE_TITLE "Build the PS5 target as a native title folder" ON "PLATFORM_PS5" OFF)

# toolchain
include(${BOREALIS_LIBRARY}/cmake/toolchain.cmake)

project(AnimeS5)

set(VERSION_MAJOR "1")
set(VERSION_MINOR "0")
set(VERSION_REVISION "0")
set(APP_VERSION "${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_REVISION}")
set(PROJECT_AUTHOR "AnimeS5")
set(PACKAGE_NAME com.animes5.app)
set(PROJECT_RESOURCES ${CMAKE_CURRENT_SOURCE_DIR}/assets)

list(APPEND APP_PLATFORM_OPTION
        -DBUILD_PACKAGE_NAME=${PACKAGE_NAME}
        -DBUILD_VERSION_MAJOR=${VERSION_MAJOR}
        -DBUILD_VERSION_MINOR=${VERSION_MINOR}
        -DBUILD_VERSION_REVISION=${VERSION_REVISION}
        -DAPP_VERSION="${APP_VERSION}"
        )

# nanovg's glyph hash size; the default is too small for a CJK font.
add_definitions(-DFONS_HASH_LUT_SIZE=4096)

find_package(Threads REQUIRED)
list(APPEND APP_PLATFORM_LIB ${CMAKE_THREAD_LIBS_INIT})

# ---------------------------------------------------------------- libraries
# libmpv, libcurl, libxml2 and OpenSSL all come from the payload SDK's
# sysroot, so pkg-config resolves them for the target.
find_package(PkgConfig REQUIRED)
set(ENV{PKG_CONFIG_PATH} "$ENV{PS5_PAYLOAD_SDK}/target/user/homebrew/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")

pkg_search_module(MPV REQUIRED mpv)
message(STATUS "Found libmpv: ${MPV_VERSION}")
list(APPEND APP_PLATFORM_INCLUDE ${MPV_INCLUDE_DIRS})
# The console links a static libmpv (everything bundled into the title); a host
# build links the system's shared libmpv, whose private codec libs are not
# installed as development packages.
if (PLATFORM_PS5)
    list(APPEND APP_PLATFORM_LIB ${MPV_STATIC_LIBRARIES})
else ()
    list(APPEND APP_PLATFORM_LIB ${MPV_LIBRARIES})
endif ()
link_directories(${MPV_LIBRARY_DIRS})

pkg_search_module(LIBXML2 REQUIRED libxml-2.0)
message(STATUS "Found libxml2: ${LIBXML2_VERSION}")
list(APPEND APP_PLATFORM_INCLUDE ${LIBXML2_INCLUDE_DIRS})
list(APPEND APP_PLATFORM_LIB ${LIBXML2_LIBRARIES})
link_directories(${LIBXML2_LIBRARY_DIRS})

pkg_search_module(LIBCURL REQUIRED libcurl)
message(STATUS "Found libcurl: ${LIBCURL_VERSION}")
list(APPEND APP_PLATFORM_INCLUDE ${LIBCURL_INCLUDE_DIRS})
list(APPEND APP_PLATFORM_LIB ${LIBCURL_LIBRARIES})
link_directories(${LIBCURL_LIBRARY_DIRS})

pkg_search_module(OPENSSL REQUIRED openssl)
message(STATUS "Found OpenSSL: ${OPENSSL_VERSION}")
list(APPEND APP_PLATFORM_INCLUDE ${OPENSSL_INCLUDE_DIRS})
list(APPEND APP_PLATFORM_LIB ${OPENSSL_LIBRARIES})
link_directories(${OPENSSL_LIBRARY_DIRS})

# ------------------------------------------------------------------- PS5
# The title reads its assets from /app0, the mount point of the folder it was
# installed from; a payload reads them from its homebrew directory.
if (PLATFORM_PS5)
    if (PS5_NATIVE_TITLE)
        set(BRLS_PLATFORM_RESOURCES_PATH "\"/app0/resources/\"")
    else ()
        set(BRLS_PLATFORM_RESOURCES_PATH "\"/data/homebrew/AnimeS5/resources/\"")
    endif ()
    # The console's hardware video decoder is a system module whose imports the
    # loader fills in; the intermediate link may leave them undefined.
    list(APPEND APP_PLATFORM_LINK_OPTION "-Wl,--unresolved-symbols=ignore-all")
    list(APPEND APP_PLATFORM_LIB SceSysmodule)
    if (USE_VULKAN)
        list(APPEND APP_PLATFORM_LIB vulkan SceAgc SceAgcDriver)
    endif ()
endif ()

set(BRLS_RESOURCES_DIR ".")

# ------------------------------------------------------------------ sources
file(GLOB_RECURSE MAIN_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)

# Only the library is needed; the borealis demo would pull in the PS5 OpenGL
# symbols that only the native title link resolves.
add_subdirectory(third_party/borealis/library)

program_target(${PROJECT_NAME} "${MAIN_SRC}")
set_target_properties(${PROJECT_NAME} PROPERTIES
        CXX_STANDARD 17
        UNITY_BUILD OFF
        )

target_include_directories(${PROJECT_NAME} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party
        ${APP_PLATFORM_INCLUDE}
        )

# The rule engine walks libxml2 trees; the parser must be initialised once.
target_link_libraries(${PROJECT_NAME} borealis ${APP_PLATFORM_LIB})

# The link options borealis's toolchain collected for this platform, which is
# where the console's system-module imports are declared as resolvable.
target_link_options(${PROJECT_NAME} PRIVATE ${APP_PLATFORM_LINK_OPTION})

if (PLATFORM_PS5 AND PS5_NATIVE_TITLE)
    # The native title: the folder the console registers on the home screen.
    # The payload executable is still linked, as a check that the objects are
    # complete; the title itself is linked from the same objects against the
    # static OpenGL SDK by scripts/ps5/title/build_title.sh.
    add_custom_target(${PROJECT_NAME}.title
            COMMAND "${CMAKE_COMMAND}" -E env "PS5_TITLE_BUILD_DIR=${CMAKE_BINARY_DIR}"
                    bash ${CMAKE_SOURCE_DIR}/scripts/ps5/title/build_title.sh
            DEPENDS ${PROJECT_NAME}
            COMMENT "Assembling the PS5 native title folder"
            VERBATIM
    )
endif ()
