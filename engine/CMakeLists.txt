cmake_minimum_required(VERSION 3.16)
project(nexterm-engine C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

set(CMAKE_C_FLAGS_DEBUG "-g -O0 -Wall -Wextra")
set(CMAKE_C_FLAGS_RELEASE "-O2 -Wall")

if(WIN32)
    add_compile_definitions(_POSIX_THREAD_SAFE_FUNCTIONS=200112L __STDC_NO_THREADS__=1)
endif()

set(FLATBUFFERS_SCHEMA "${CMAKE_SOURCE_DIR}/../schema/control_plane.fbs")
set(FLATBUFFERS_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY ${FLATBUFFERS_GENERATED_DIR})

find_program(FLATCC_EXECUTABLE flatcc)

if(FLATCC_EXECUTABLE)
    message(STATUS "Found flatcc: ${FLATCC_EXECUTABLE}")
else()
    include(ExternalProject)
    set(FLATCC_BUILD_DIR ${CMAKE_BINARY_DIR}/flatcc_project-prefix/src/flatcc_project)
    ExternalProject_Add(flatcc_project
        GIT_REPOSITORY https://github.com/dvidelabs/flatcc.git
        GIT_TAG master
        CMAKE_ARGS -DFLATCC_TEST=OFF
                   -DFLATCC_REFLECTION=OFF
                   -DFLATCC_INSTALL=OFF
                   -DCMAKE_POLICY_VERSION_MINIMUM=3.5
        INSTALL_COMMAND ""
        BUILD_BYPRODUCTS ${FLATCC_BUILD_DIR}/bin/flatcc${CMAKE_EXECUTABLE_SUFFIX}
                         ${FLATCC_BUILD_DIR}/lib/libflatccrt.a
    )
    set(FLATCC_EXECUTABLE ${FLATCC_BUILD_DIR}/bin/flatcc${CMAKE_EXECUTABLE_SUFFIX})
    set(FLATCC_INCLUDE_DIR ${FLATCC_BUILD_DIR}/../flatcc_project/include)
    set(FLATCC_LIB_DIR ${FLATCC_BUILD_DIR}/lib)
endif()

add_custom_command(
    OUTPUT ${FLATBUFFERS_GENERATED_DIR}/control_plane_builder.h
           ${FLATBUFFERS_GENERATED_DIR}/control_plane_reader.h
           ${FLATBUFFERS_GENERATED_DIR}/control_plane_verifier.h
    COMMAND ${FLATCC_EXECUTABLE} -a -o ${FLATBUFFERS_GENERATED_DIR} ${FLATBUFFERS_SCHEMA}
    DEPENDS ${FLATBUFFERS_SCHEMA}
    COMMENT "Generating FlatBuffers C headers (control_plane)"
)

set(SFTP_PROTOCOL_SCHEMA "${CMAKE_SOURCE_DIR}/../schema/sftp_protocol.fbs")
add_custom_command(
    OUTPUT ${FLATBUFFERS_GENERATED_DIR}/sftp_protocol_builder.h
           ${FLATBUFFERS_GENERATED_DIR}/sftp_protocol_reader.h
           ${FLATBUFFERS_GENERATED_DIR}/sftp_protocol_verifier.h
    COMMAND ${FLATCC_EXECUTABLE} -a -o ${FLATBUFFERS_GENERATED_DIR} ${SFTP_PROTOCOL_SCHEMA}
    DEPENDS ${SFTP_PROTOCOL_SCHEMA}
    COMMENT "Generating FlatBuffers C headers (sftp_protocol)"
)

set(STREAM_SCHEMA "${CMAKE_SOURCE_DIR}/../schema/stream.fbs")
add_custom_command(
    OUTPUT ${FLATBUFFERS_GENERATED_DIR}/stream_builder.h
           ${FLATBUFFERS_GENERATED_DIR}/stream_reader.h
           ${FLATBUFFERS_GENERATED_DIR}/stream_verifier.h
    COMMAND ${FLATCC_EXECUTABLE} -a -o ${FLATBUFFERS_GENERATED_DIR} ${STREAM_SCHEMA}
    DEPENDS ${STREAM_SCHEMA}
    COMMENT "Generating FlatBuffers C headers (stream)"
)

add_custom_target(flatbuffers_gen
    DEPENDS ${FLATBUFFERS_GENERATED_DIR}/control_plane_builder.h
            ${FLATBUFFERS_GENERATED_DIR}/sftp_protocol_builder.h
            ${FLATBUFFERS_GENERATED_DIR}/stream_builder.h
)

set(ENGINE_SOURCES
    src/main.c
    src/core/config.c
    src/core/io.c
    src/core/log.c
    src/core/session.c
    src/core/trust.c
    src/control/connection.c
    src/control/stream_session.c
    src/protocols/ssh/ssh.c
    src/protocols/ssh/ssh_common.c
    src/protocols/ssh/ssh_auth.c
    src/protocols/sftp/sftp.c
    src/protocols/ftp/ftp.c
    src/protocols/sftp/file_proto.c
    src/control/thumbnail.c
    src/protocols/telnet/telnet.c
    src/control/http_fetch.c
    src/protocols/tunnel/websocket.c
    src/control/control_plane.c
)

if(WIN32)
    list(APPEND ENGINE_SOURCES src/protocols/browser/web_unavailable.c)
else()
    list(APPEND ENGINE_SOURCES src/protocols/browser/web.c)
endif()

if(WIN32)
    add_library(nxplatform STATIC src/core/platform_win32.c)
    target_compile_definitions(nxplatform PUBLIC _WIN32_WINNT=0x0A00 WINVER=0x0A00)
    target_link_libraries(nxplatform PUBLIC ws2_32 winmm crypt32)
else()
    add_library(nxplatform STATIC src/core/platform_posix.c)
    target_link_libraries(nxplatform PUBLIC dl)
endif()
target_link_libraries(nxplatform PUBLIC OpenSSL::SSL OpenSSL::Crypto CURL::libcurl)
target_include_directories(nxplatform PUBLIC ${CMAKE_SOURCE_DIR}/src/core)

find_package(OpenSSL REQUIRED)

add_executable(nexterm-engine ${ENGINE_SOURCES})

find_package(PkgConfig REQUIRED)

find_path(LIBYUV_INCLUDE_DIR libyuv.h)
find_library(LIBYUV_LIBRARY NAMES yuv)
if(NOT LIBYUV_INCLUDE_DIR OR NOT LIBYUV_LIBRARY)
    message(FATAL_ERROR "libyuv not found. Install libyuv-dev (apt) or libyuv-dev (apk)")
endif()

set(OPENH264_INCLUDE_DIR ${CMAKE_SOURCE_DIR}/third_party/openh264)
find_package(BZip2 REQUIRED)
find_package(ZLIB REQUIRED)
find_package(CURL REQUIRED)

set(LIBVNC_DIST_DIR "${CMAKE_SOURCE_DIR}/third_party/libvncserver/build/dist")
if(EXISTS "${LIBVNC_DIST_DIR}/include/rfb/rfbclient.h")
    set(LIBVNCCLIENT_INCLUDE_DIRS "${LIBVNC_DIST_DIR}/include")
    find_library(LIBVNCCLIENT_LIBRARIES NAMES vncclient PATHS "${LIBVNC_DIST_DIR}/lib" NO_DEFAULT_PATH)
    message(STATUS "libvncclient: patched build in ${LIBVNC_DIST_DIR}")
else()
    pkg_check_modules(LIBVNCCLIENT REQUIRED libvncclient)
    message(STATUS "libvncclient: system library ${LIBVNCCLIENT_VERSION} (no certificate pinning, see third_party/libvncserver/patches)")
endif()

if(NOT WIN32)
    pkg_check_modules(LIBVA libva>=1.8 libva-drm)
endif()
pkg_check_modules(OPUS REQUIRED opus)

pkg_check_modules(FREERDP REQUIRED freerdp3 freerdp-client3 winpr3)
find_program(PERL_EXECUTABLE perl REQUIRED)
set(RDP_SOURCE_DIR "${CMAKE_SOURCE_DIR}/src/protocols/rdp")
set(RDP_KEYMAPS_C "${FLATBUFFERS_GENERATED_DIR}/_generated_keymaps.c")
set(RDP_KEYMAPS
    ${RDP_SOURCE_DIR}/keymaps/base.keymap
    ${RDP_SOURCE_DIR}/keymaps/base_altgr.keymap
    ${RDP_SOURCE_DIR}/keymaps/failsafe.keymap
    ${RDP_SOURCE_DIR}/keymaps/cs-cz-qwertz.keymap
    ${RDP_SOURCE_DIR}/keymaps/de_de_qwertz.keymap
    ${RDP_SOURCE_DIR}/keymaps/de_ch_qwertz.keymap
    ${RDP_SOURCE_DIR}/keymaps/en_gb_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/en_us_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/es_es_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/es_latam_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/fr_be_azerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/fr_ca_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/fr_ch_qwertz.keymap
    ${RDP_SOURCE_DIR}/keymaps/fr_fr_azerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/hu_hu_qwertz.keymap
    ${RDP_SOURCE_DIR}/keymaps/it_it_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/ja_jp_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/no_no_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/pl_pl_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/pt_br_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/pt_pt_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/ro_ro_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/sv_se_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/da_dk_qwerty.keymap
    ${RDP_SOURCE_DIR}/keymaps/tr_tr_qwerty.keymap
)
add_custom_command(
    OUTPUT ${RDP_KEYMAPS_C}
    COMMAND ${PERL_EXECUTABLE} ${RDP_SOURCE_DIR}/keymaps/generate.pl ${RDP_KEYMAPS}
    WORKING_DIRECTORY ${FLATBUFFERS_GENERATED_DIR}
    DEPENDS ${RDP_KEYMAPS} ${RDP_SOURCE_DIR}/keymaps/generate.pl
    COMMENT "Generating RDP keymaps"
    VERBATIM
)

set(STREAM_SOURCES
    src/stream/stream.c
    src/stream/viewer.c
    src/stream/proto.c
    src/stream/audio.c
    src/stream/drive.c
    src/stream/recorder.c
    src/stream/copy.c
    src/stream/damage.c
    src/stream/patch.c
    src/stream/convert.c
    src/stream/encoders/encoder.c
    src/stream/encoders/enc_openh264.c
    src/stream/encoders/openh264_binary.c
    src/protocols/demo/demo.c
    src/protocols/vnc/vnc.c
    src/protocols/rdp/rdp.c
    src/protocols/rdp/clipboard.c
    src/protocols/rdp/audio.c
    src/protocols/rdp/drive.c
    src/protocols/rdp/keyboard.c
    src/protocols/rdp/keymap.c
    src/protocols/rdp/decompose.c
    ${RDP_KEYMAPS_C}
)
if(LIBVA_FOUND)
    list(APPEND STREAM_SOURCES src/stream/encoders/enc_vaapi.c)
endif()

list(APPEND STREAM_SOURCES src/protocols/moonlight/moonlight.c src/protocols/rustdesk/rustdesk.c)
pkg_check_modules(VPX REQUIRED vpx)
pkg_check_modules(RUSTDESK REQUIRED libsodium libzstd)
if(NOT WIN32)
    pkg_check_modules(XCAPTURE xcb xcb-shm xcb-damage xcb-xfixes)
endif()
if(XCAPTURE_FOUND)
    list(APPEND STREAM_SOURCES src/protocols/browser/xcapture.c)
endif()

add_library(nxstream STATIC ${STREAM_SOURCES})
add_dependencies(nxstream flatbuffers_gen)
set(STREAM_INCLUDE_DIRS
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/src/stream
    ${CMAKE_SOURCE_DIR}/src/stream/encoders
    ${CMAKE_SOURCE_DIR}/src/protocols/browser
)
target_include_directories(nxstream PUBLIC ${STREAM_INCLUDE_DIRS})
target_include_directories(nxstream SYSTEM PUBLIC ${FLATBUFFERS_GENERATED_DIR})
target_include_directories(nxstream SYSTEM PRIVATE ${OPENH264_INCLUDE_DIR} ${LIBYUV_INCLUDE_DIR} ${LIBVNCCLIENT_INCLUDE_DIRS} ${FREERDP_INCLUDE_DIRS}
    ${OPUS_INCLUDE_DIRS} ${VPX_INCLUDE_DIRS})
target_include_directories(nxstream PRIVATE ${RDP_SOURCE_DIR})
target_link_directories(nxstream PUBLIC ${FREERDP_LIBRARY_DIRS})
if(DEFINED FLATCC_INCLUDE_DIR)
    target_include_directories(nxstream SYSTEM PUBLIC ${FLATCC_INCLUDE_DIR})
endif()
target_link_libraries(nxstream PUBLIC nxplatform ZLIB::ZLIB BZip2::BZip2 CURL::libcurl ${LIBYUV_LIBRARY} ${LIBVNCCLIENT_LIBRARIES} ${FREERDP_LIBRARIES} ${OPUS_LIBRARIES} ${VPX_LIBRARIES} OpenSSL::SSL OpenSSL::Crypto pthread m)
if(LIBVA_FOUND)
    message(STATUS "VAAPI found - hardware H.264 encoding enabled")
    target_compile_definitions(nxstream PRIVATE NX_HAVE_VAAPI=1)
    target_include_directories(nxstream SYSTEM PRIVATE ${LIBVA_INCLUDE_DIRS})
    target_link_directories(nxstream PUBLIC ${LIBVA_LIBRARY_DIRS})
    target_link_libraries(nxstream PUBLIC ${LIBVA_LIBRARIES})
else()
    message(STATUS "VAAPI not found - hardware H.264 encoding disabled")
endif()
if(XCAPTURE_FOUND)
    message(STATUS "xcb found - direct capture of the remote browser's display enabled")
    target_compile_definitions(nxstream PRIVATE NX_HAVE_XCAPTURE=1)
    target_include_directories(nxstream SYSTEM PRIVATE ${XCAPTURE_INCLUDE_DIRS})
    target_link_libraries(nxstream PUBLIC ${XCAPTURE_LIBRARIES})
else()
    message(STATUS "xcb with shm, damage and xfixes not found - the remote browser is captured through VNC")
endif()

include(CheckIncludeFile)
check_include_file(execinfo.h HAVE_EXECINFO_H)
if(UNIX AND NOT APPLE AND HAVE_EXECINFO_H)
    target_link_options(nexterm-engine PRIVATE -rdynamic)
endif()

add_dependencies(nexterm-engine flatbuffers_gen)
if(TARGET flatcc_project)
    add_dependencies(flatbuffers_gen flatcc_project)
endif()

target_include_directories(nexterm-engine PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/src/control
    ${CMAKE_SOURCE_DIR}/src/protocols/ssh
    ${CMAKE_SOURCE_DIR}/src/protocols/telnet
    ${CMAKE_SOURCE_DIR}/src/protocols/sftp
    ${CMAKE_SOURCE_DIR}/src/protocols/ftp
    ${CMAKE_SOURCE_DIR}/src/protocols/tunnel
    ${CMAKE_SOURCE_DIR}/src/protocols/browser
    ${CMAKE_SOURCE_DIR}/third_party/stb
)

target_include_directories(nexterm-engine SYSTEM PRIVATE
    ${FLATBUFFERS_GENERATED_DIR}
)

if(DEFINED FLATCC_INCLUDE_DIR)
    target_include_directories(nexterm-engine SYSTEM PRIVATE ${FLATCC_INCLUDE_DIR})
endif()

find_package(PkgConfig)
if(PkgConfig_FOUND)
    pkg_check_modules(LIBSSH2 libssh2)
endif()

if(NOT LIBSSH2_FOUND)
    find_path(LIBSSH2_INCLUDE_DIRS libssh2.h)
    find_library(LIBSSH2_LIBRARIES ssh2)
    if(LIBSSH2_INCLUDE_DIRS AND LIBSSH2_LIBRARIES)
        set(LIBSSH2_FOUND TRUE)
    endif()
endif()

if(NOT LIBSSH2_FOUND)
    message(FATAL_ERROR "libssh2 not found. Install with: apt install libssh2-1-dev")
endif()

find_package(CURL REQUIRED)
if(NOT CURL_FOUND AND PkgConfig_FOUND)
    pkg_check_modules(CURL REQUIRED libcurl)
endif()

set(WEBP_FOUND FALSE)
if(PkgConfig_FOUND)
    pkg_check_modules(WEBP libwebp)
endif()
if(WEBP_FOUND)
    message(STATUS "libwebp found - WebP thumbnails enabled")
else()
    message(STATUS "libwebp not found - WebP thumbnails disabled")
endif()

target_include_directories(nexterm-engine PRIVATE ${LIBSSH2_INCLUDE_DIRS})
target_link_directories(nexterm-engine PRIVATE ${LIBSSH2_LIBRARY_DIRS})

target_link_libraries(nexterm-engine PRIVATE
    nxstream
    nxplatform
    ${LIBSSH2_LIBRARIES}
    CURL::libcurl
    OpenSSL::SSL
    OpenSSL::Crypto
    pthread
)

if(DEFINED FLATCC_LIB_DIR)
    target_link_directories(nexterm-engine PRIVATE ${FLATCC_LIB_DIR})
    target_link_libraries(nexterm-engine PRIVATE flatccrt)
endif()

if(WEBP_FOUND)
    target_compile_definitions(nexterm-engine PRIVATE HAVE_WEBP=1)
    target_include_directories(nexterm-engine PRIVATE ${WEBP_INCLUDE_DIRS})
    target_link_directories(nexterm-engine PRIVATE ${WEBP_LIBRARY_DIRS})
    target_link_libraries(nexterm-engine PRIVATE ${WEBP_LIBRARIES})
endif()

install(TARGETS nexterm-engine DESTINATION bin)

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND AND NOT WIN32)
    pkg_check_modules(WEBKITGTK QUIET webkitgtk-6.0)
    pkg_check_modules(X11 QUIET x11)
endif()

include(FetchContent)
set(BUILD_SHARED_LIBS OFF)
FetchContent_Declare(moonlight_common
    GIT_REPOSITORY https://github.com/moonlight-stream/moonlight-common-c.git
    GIT_TAG 94c65fd364d17b223f00a8763c9a5d94a66cb8dd)
FetchContent_MakeAvailable(moonlight_common)
add_executable(nexterm-moonlight helpers/moonlight/nexterm-moonlight.c src/core/io.c src/core/log.c)
target_link_libraries(nexterm-moonlight PRIVATE moonlight-common-c nxplatform pthread)

add_executable(nexterm-rustdesk helpers/rustdesk/nexterm-rustdesk.c src/core/io.c src/core/log.c)
target_include_directories(nexterm-rustdesk PRIVATE src/stream ${RUSTDESK_INCLUDE_DIRS})
target_link_libraries(nexterm-rustdesk PRIVATE ${RUSTDESK_LIBRARIES} nxplatform pthread)
install(TARGETS nexterm-moonlight nexterm-rustdesk DESTINATION bin)

if(WEBKITGTK_FOUND)
    set(WEBVIEW_PAGES_DIR ${CMAKE_CURRENT_SOURCE_DIR}/helpers/webview/pages)
    set(WEBVIEW_PAGES
        ${WEBVIEW_PAGES_DIR}/style.css
        ${WEBVIEW_PAGES_DIR}/blank.html
        ${WEBVIEW_PAGES_DIR}/error.html
    )
    set(WEBVIEW_PAGES_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/webview_pages.h)

    string(REPLACE ";" "|" WEBVIEW_PAGES_ARG "${WEBVIEW_PAGES}")

    add_custom_command(
        OUTPUT ${WEBVIEW_PAGES_HEADER}
        COMMAND ${CMAKE_COMMAND} -DOUTPUT=${WEBVIEW_PAGES_HEADER} "-DSOURCES=${WEBVIEW_PAGES_ARG}"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_pages.cmake
        DEPENDS ${WEBVIEW_PAGES} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_pages.cmake
        COMMENT "Embedding webview page assets"
        VERBATIM
    )

    add_executable(nexterm-webview helpers/webview/nexterm-webview.c ${WEBVIEW_PAGES_HEADER})
    target_include_directories(nexterm-webview PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
    target_include_directories(nexterm-webview SYSTEM PRIVATE ${WEBKITGTK_INCLUDE_DIRS})
    target_compile_options(nexterm-webview PRIVATE ${WEBKITGTK_CFLAGS_OTHER})
    target_link_libraries(nexterm-webview PRIVATE ${WEBKITGTK_LIBRARIES} ${X11_LIBRARIES})
    target_link_directories(nexterm-webview PRIVATE ${WEBKITGTK_LIBRARY_DIRS})
    install(TARGETS nexterm-webview DESTINATION bin)
    message(STATUS "nexterm-webview: enabled (webkitgtk-6.0 ${WEBKITGTK_VERSION})")
else()
    message(STATUS "nexterm-webview: disabled (webkitgtk-6.0 not found)")
endif()
