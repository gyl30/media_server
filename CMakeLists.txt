cmake_minimum_required(VERSION 3.21)
project(media_server LANGUAGES C CXX)

if(POLICY CMP0167)
    cmake_policy(SET CMP0167 NEW)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MEDIA_SERVER_HARDENING "Enable production compiler and linker hardening" ON)
set(MEDIA_SERVER_SANITIZER "none" CACHE STRING "Sanitizer: none, address, undefined, thread")
set_property(CACHE MEDIA_SERVER_SANITIZER PROPERTY STRINGS none address undefined thread)

set(media_server_sanitizers none address undefined thread)
if(NOT MEDIA_SERVER_SANITIZER IN_LIST media_server_sanitizers)
    message(FATAL_ERROR "MEDIA_SERVER_SANITIZER must be none, address, undefined, or thread")
endif()

find_package(Threads REQUIRED)

include(CheckCXXCompilerFlag)
include(CheckLinkerFlag)
include(cmake/deps.cmake)
include(cmake/ffmpeg.cmake)
include(cmake/spdlog.cmake)
include(cmake/simdjson.cmake)
include(cmake/ireader.cmake)
include(cmake/srtp.cmake)

set(BUILD_SHARED_LIBS OFF)
set(ADA_TESTING OFF CACHE BOOL "" FORCE)
set(ADA_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(ADA_TOOLS OFF CACHE BOOL "" FORCE)
set(ADA_USE_SIMDUTF OFF CACHE BOOL "" FORCE)
set(ADA_INCLUDE_URL_PATTERN OFF CACHE BOOL "" FORCE)
add_subdirectory(third/ada EXCLUDE_FROM_ALL)
unset(BUILD_SHARED_LIBS)
target_include_directories(ada SYSTEM INTERFACE $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/third/ada/include>)

add_library(media_server_build_options INTERFACE)
add_library(media_server_link_options INTERFACE)

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_link_options(media_server_link_options INTERFACE -static-libstdc++ -static-libgcc)
    list(REMOVE_ITEM CMAKE_C_IMPLICIT_LINK_LIBRARIES gcc_s gcc_s_asneeded)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(media_server_build_options INTERFACE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wsign-conversion
        -Wshadow
        -Wformat=2
        -Wimplicit-fallthrough
        -Werror=format-security
        -Werror
    )

    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
       CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 16 AND
       CMAKE_CXX_COMPILER_VERSION VERSION_LESS 17)
        target_compile_options(media_server_build_options INTERFACE
            -Wno-array-bounds
            -Wno-stringop-overflow
            -Wno-mismatched-new-delete
        )
    endif()

    function(media_server_add_compile_option_if_supported option)
        string(MAKE_C_IDENTIFIER "MEDIA_SERVER_CXX_${option}" variable)
        check_cxx_compiler_flag("${option}" ${variable})
        if(${variable})
            target_compile_options(media_server_build_options INTERFACE "${option}")
        endif()
    endfunction()

    function(media_server_add_link_option_if_supported option)
        string(MAKE_C_IDENTIFIER "MEDIA_SERVER_LINK_${option}" variable)
        check_linker_flag(CXX "${option}" ${variable})
        if(${variable})
            target_link_options(media_server_link_options INTERFACE "${option}")
        endif()
    endfunction()

    function(media_server_add_optimized_compile_option_if_supported option)
        string(MAKE_C_IDENTIFIER "MEDIA_SERVER_CXX_OPTIMIZED_${option}" variable)
        check_cxx_compiler_flag("${option}" ${variable})
        if(${variable})
            target_compile_options(media_server_build_options INTERFACE
                "$<${media_server_optimized_config}:${option}>")
        endif()
    endfunction()

    set(media_server_optimized_config
        "$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>,$<CONFIG:MinSizeRel>>")

    if(MEDIA_SERVER_SANITIZER STREQUAL "address" OR
       MEDIA_SERVER_SANITIZER STREQUAL "undefined")
        if(MEDIA_SERVER_SANITIZER STREQUAL "address")
            set(media_server_sanitizer_flags address,undefined)
            target_compile_definitions(media_server_build_options INTERFACE
                BOOST_USE_UCONTEXT
                BOOST_USE_ASAN
            )
            set(media_server_sanitizer_runtime -static-libasan -static-libubsan)
        else()
            set(media_server_sanitizer_flags undefined)
            set(media_server_sanitizer_runtime -static-libubsan)
        endif()
        target_compile_options(media_server_build_options INTERFACE
            -U_FORTIFY_SOURCE
            -O1
            -g
            -fsanitize=${media_server_sanitizer_flags}
            -fno-sanitize-recover=all
            -fno-omit-frame-pointer
            -fno-optimize-sibling-calls
            -fno-common
        )
        target_compile_options(ireader_media PRIVATE
            -U_FORTIFY_SOURCE
            -O1
            -g
            -fsanitize=${media_server_sanitizer_flags}
            -fno-sanitize-recover=all
            -fno-omit-frame-pointer
            -fno-optimize-sibling-calls
            -fno-common
        )
        target_link_options(media_server_link_options INTERFACE
            -fsanitize=${media_server_sanitizer_flags}
        )
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_link_options(media_server_link_options INTERFACE ${media_server_sanitizer_runtime})
        endif()
    elseif(MEDIA_SERVER_SANITIZER STREQUAL "thread")
        target_compile_definitions(media_server_build_options INTERFACE
            BOOST_USE_UCONTEXT
            BOOST_USE_TSAN
        )
        target_compile_options(media_server_build_options INTERFACE
            -U_FORTIFY_SOURCE
            -O2
            -g
            -fsanitize=thread
        )
        target_compile_options(ireader_media PRIVATE
            -U_FORTIFY_SOURCE
            -O2
            -g
            -fsanitize=thread
        )
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(media_server_build_options INTERFACE
                -Wno-tsan
            )
        endif()
        target_link_options(media_server_link_options INTERFACE
            -fsanitize=thread
        )
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_link_options(media_server_link_options INTERFACE -static-libtsan)
        endif()
    elseif(MEDIA_SERVER_HARDENING)
        target_compile_definitions(media_server_build_options INTERFACE
            _GLIBCXX_ASSERTIONS
        )

        target_compile_options(media_server_build_options INTERFACE
            "$<${media_server_optimized_config}:-U_FORTIFY_SOURCE>"
            "$<${media_server_optimized_config}:-D_FORTIFY_SOURCE=3>"
        )

        media_server_add_compile_option_if_supported(-fstack-protector-strong)
        media_server_add_compile_option_if_supported(-fstack-clash-protection)
        media_server_add_optimized_compile_option_if_supported(-fno-delete-null-pointer-checks)
        media_server_add_optimized_compile_option_if_supported(-fno-strict-overflow)
        media_server_add_optimized_compile_option_if_supported(-fno-strict-aliasing)
        media_server_add_optimized_compile_option_if_supported(-ftrivial-auto-var-init=zero)
        media_server_add_compile_option_if_supported(-fPIE)

        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            media_server_add_compile_option_if_supported(-Wtrampolines)
            media_server_add_compile_option_if_supported(-Wbidi-chars=any)
            media_server_add_optimized_compile_option_if_supported(-fzero-init-padding-bits=all)
        endif()

        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
            media_server_add_compile_option_if_supported(-fcf-protection=full)
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
            media_server_add_compile_option_if_supported(-mbranch-protection=standard)
        endif()

        if(UNIX AND NOT APPLE)
            media_server_add_link_option_if_supported(-pie)
            media_server_add_link_option_if_supported(-Wl,-z,noexecstack)
            media_server_add_link_option_if_supported(-Wl,-z,relro)
            media_server_add_link_option_if_supported(-Wl,-z,now)
        endif()
    endif()
elseif(NOT MEDIA_SERVER_SANITIZER STREQUAL "none")
    message(FATAL_ERROR "MEDIA_SERVER_SANITIZER requires GCC or Clang")
endif()

add_library(media_core STATIC
    media/core/log.cpp
    media/core/media_stream.cpp
    media/core/stream_registry.cpp
    media/core/session_registry.cpp
    media/gb28181/gb28181_audio_session.cpp
    media/http/gb28181_audio_http.cpp
    media/ps/mpeg_ps_output.cpp
    media/codec/audio_transcoder.cpp
    media/codec/codec_utils.cpp
    media/net/worker_context.cpp
    media/net/worker_pool.cpp
    media/net/media_port_pool.cpp
    media/net/tcp_transport.cpp
    media/net/udp_transport.cpp
    media/net/tcp_listener.cpp
    media/net/idle_timer.cpp
    media/flv/flv_tag_output.cpp
    media/hls/hls_play_session.cpp
    media/hls/hls_segmenter.cpp
    media/hls/hls.cpp
    media/http/http_flv_session.cpp
    media/http/hls_http_session.cpp
    media/http/gb28181_json.cpp
    media/http/gb28181_http.cpp
    media/http/pull_http.cpp
    media/http/signaling_verify.cpp
    media/http/http_target.cpp
    media/http/whep_http.cpp
    media/http/whip_http.cpp
    media/http/http_session.cpp
    media/gb28181/gb28181_rtp_receiver.cpp
    media/gb28181/gb28181_rtp_sender.cpp
    media/gb28181/gb28181_audio_sender.cpp
    media/gb28181/gb28181_udp_receiver_session.cpp
    media/gb28181/gb28181_udp_sender_session.cpp
    media/gb28181/gb28181_tcp_sender_session.cpp
    media/gb28181/gb28181_tcp_receiver_session.cpp
    media/gb28181/gb28181_playback_session.cpp
    media/webrtc/dtls_certificate.cpp
    media/webrtc/dtls_transport.cpp
    media/webrtc/stun_message.cpp
    media/webrtc/srtp_transport.cpp
    media/webrtc/webrtc_sdp.cpp
    media/webrtc/whip_session.cpp
    media/webrtc/whep_pull_session.cpp
    media/webrtc/whip.cpp
    media/webrtc/whip_media_receiver.cpp
    media/webrtc/whep_session.cpp
    media/webrtc/whep_audio_egress.cpp
    media/webrtc/whep.cpp
    media/webrtc/webrtc_packetizer.cpp
    media/rtmp/rtmp_publish_session.cpp
    media/rtmp/rtmp_pull_session.cpp
    media/rtmp/rtmp_play_session.cpp
    media/rtmp/rtmp_session.cpp
    media/rtsp/rtsp_sdp.cpp
    media/rtsp/rtsp_uri.cpp
    media/rtsp/rtsp_pull_session.cpp
    media/rtsp/rtsp_pull_media.cpp
    media/rtsp/rtsp_publish_session.cpp
    media/rtsp/rtsp_publish_udp_session.cpp
    media/rtsp/rtsp_play_session.cpp
    media/rtsp/rtsp_publish_media.cpp
    media/rtsp/rtsp_server_connection.cpp
)

target_include_directories(media_core PUBLIC
    ${PROJECT_SOURCE_DIR}
)

target_include_directories(media_core SYSTEM PUBLIC
    ${Boost_INCLUDE_DIRS}
)

target_link_libraries(media_core PUBLIC
    media_server_build_options
    ada::ada
    ireader_media
    Threads::Threads
    OpenSSL::SSL
    OpenSSL::Crypto
    FFmpeg::audio
    libSRTP::srtp2
    spdlog::spdlog_header_only
    simdjson::simdjson
    Boost::context
)

add_custom_target(media_server_source_version
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${PROJECT_SOURCE_DIR} -DOUTPUT=${CMAKE_BINARY_DIR}/generated/source_version.h
        -P ${PROJECT_SOURCE_DIR}/cmake/source_version.cmake
    BYPRODUCTS ${CMAKE_BINARY_DIR}/generated/source_version.h
    VERBATIM
)

add_executable(media_server
    main.cpp
    config.cpp
    service.cpp
    build_info.cpp
)
add_dependencies(media_server media_server_source_version)
target_include_directories(media_server PRIVATE ${CMAKE_BINARY_DIR}/generated)
if(NOT MEDIA_SERVER_SANITIZER STREQUAL "none")
    target_compile_definitions(media_server PRIVATE MEDIA_SERVER_SANITIZER_BUILD)
endif()
target_link_libraries(media_server PRIVATE
    media_core
    media_server_link_options
    Boost::program_options
)
if(MEDIA_SERVER_SANITIZER STREQUAL "none")
    target_link_libraries(media_server PRIVATE PkgConfig::JEMALLOC)
endif()

add_library(pugixml STATIC third/pugixml/src/pugixml.cpp)
target_include_directories(pugixml SYSTEM PUBLIC ${PROJECT_SOURCE_DIR}/third/pugixml/src)
target_compile_definitions(pugixml PUBLIC PUGIXML_NO_EXCEPTIONS)

find_library(media_server_sqlite3 NAMES libsqlite3.a PATHS ${media_server_deps_prefix}/lib NO_DEFAULT_PATH REQUIRED)
find_library(media_server_iconv NAMES libiconv.a PATHS ${media_server_deps_prefix}/lib NO_DEFAULT_PATH REQUIRED)

add_library(signaling_core STATIC
    signaling_cpp/config.cpp
    signaling_cpp/core/async_event.cpp
    signaling_cpp/core/json.cpp
    signaling_cpp/core/text.cpp
    signaling_cpp/gb/digest_auth.cpp
    signaling_cpp/gb/manscdp.cpp
    signaling_cpp/gb/registry.cpp
    signaling_cpp/gb/sdp.cpp
    signaling_cpp/http/http_server.cpp
    signaling_cpp/media_client.cpp
    signaling_cpp/service.cpp
    signaling_cpp/service_http.cpp
    signaling_cpp/service_live.cpp
    signaling_cpp/service_media.cpp
    signaling_cpp/service_sip.cpp
    signaling_cpp/store/database.cpp
    signaling_cpp/sip/sip_stack.cpp
    signaling_cpp/sip/sip_timer.cpp
    signaling_cpp/sip/sip_udp_endpoint.cpp
)
target_include_directories(signaling_core PUBLIC ${PROJECT_SOURCE_DIR})
target_include_directories(signaling_core SYSTEM PUBLIC ${Boost_INCLUDE_DIRS})
target_include_directories(signaling_core SYSTEM PRIVATE ${media_server_deps_prefix}/include)
target_link_libraries(signaling_core PUBLIC media_server_build_options ireader_sip pugixml ada::ada simdjson::simdjson spdlog::spdlog_header_only OpenSSL::Crypto Boost::context ${media_server_sqlite3} ${media_server_iconv} Threads::Threads ${CMAKE_DL_LIBS})

file(GLOB signaling_web_files CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/signaling/web/*)
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/signaling_web_assets.cpp
    COMMAND ${CMAKE_COMMAND} -DWEB_DIR=${PROJECT_SOURCE_DIR}/signaling/web -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/signaling_web_assets.cpp -P ${PROJECT_SOURCE_DIR}/cmake/embed_web.cmake
    DEPENDS ${signaling_web_files} ${PROJECT_SOURCE_DIR}/cmake/embed_web.cmake
    VERBATIM)
add_executable(signaling signaling_cpp/main.cpp ${CMAKE_CURRENT_BINARY_DIR}/signaling_web_assets.cpp)
target_link_libraries(signaling PRIVATE signaling_core media_server_link_options)

add_executable(sip_loopback_check EXCLUDE_FROM_ALL signaling_cpp/checks/sip_loopback_check.cpp)
target_link_libraries(sip_loopback_check PRIVATE signaling_core media_server_link_options)

option(MEDIA_SERVER_BUILD_BENCHMARKS "Build standalone performance clients" OFF)
if(MEDIA_SERVER_BUILD_BENCHMARKS)
    add_executable(gb_ps_fanout bench/gb_ps_fanout.cpp)
    target_link_libraries(gb_ps_fanout PRIVATE media_core media_server_link_options)

    add_executable(rtmp_fanout
        bench/rtmp_fanout.cpp
        bench/clients/rtmp_client.cpp
    )
    target_link_libraries(rtmp_fanout PRIVATE media_core media_server_link_options)

    add_executable(rtsp_fanout
        bench/rtsp_fanout.cpp
        bench/clients/rtsp_client.cpp
    )
    target_link_libraries(rtsp_fanout PRIVATE media_core media_server_link_options)

    add_executable(http_flv_fanout bench/http_flv_fanout.cpp bench/clients/http_flv_client.cpp)
    target_link_libraries(http_flv_fanout PRIVATE media_core media_server_link_options)

    add_executable(gb_fanout bench/gb_fanout.cpp bench/clients/gb_client.cpp)
    target_link_libraries(gb_fanout PRIVATE media_core media_server_link_options)

    add_executable(gb_ps_demux bench/gb_ps_demux.cpp)
    target_link_libraries(gb_ps_demux PRIVATE media_core media_server_link_options)

    add_executable(rtsp_publisher bench/rtsp_publisher.cpp)
    target_link_libraries(rtsp_publisher PRIVATE media_core media_server_link_options)

    add_executable(whep_fanout
        bench/whep_fanout.cpp
        bench/clients/webrtc_client.cpp
    )
    target_link_libraries(whep_fanout PRIVATE media_core media_server_link_options)

    add_executable(whip_publisher
        bench/whip_publisher.cpp
        bench/clients/webrtc_client.cpp
    )
    target_link_libraries(whip_publisher PRIVATE media_core media_server_link_options FFmpeg::format)

endif()
