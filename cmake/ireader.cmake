set(IREADER_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third/ireader)

set(IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/libmpeg/source IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/libflv/source IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/libmov/source IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/librtp/source IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/librtp/source/payload IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/libhttp/source IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/avbsf/src IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/librtsp/source IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/librtsp/source/sdp IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/librtsp/source/utils IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/librtsp/source/client IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/librtsp/source/server IREADER_SOURCES)
aux_source_directory(${IREADER_ROOT}/librtmp/source IREADER_SOURCES)

add_library(ireader_media STATIC ${IREADER_SOURCES})
target_include_directories(ireader_media SYSTEM PUBLIC
    ${IREADER_ROOT}/libmpeg/include
    ${IREADER_ROOT}/libflv/include
    ${IREADER_ROOT}/libmov/include
    ${IREADER_ROOT}/libmkv/include
    ${IREADER_ROOT}/librtp/include
    ${IREADER_ROOT}/libhttp/include
    ${IREADER_ROOT}/avbsf/include
    ${IREADER_ROOT}/librtsp/include
    ${IREADER_ROOT}/librtsp/source/server
    ${IREADER_ROOT}/librtsp/source/utils
    ${IREADER_ROOT}/librtmp/include
)
target_compile_definitions(ireader_media PRIVATE
    NDEBUG
    OS_LINUX
    MPEG_H26X_VERIFY
    MPEG_GUESS_STREAM
    MPEG_ZERO_PAYLOAD_LENGTH
    RTP_MPEG4_GENERIC_SKIP_ADTS
)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(ireader_media PRIVATE
        -Wno-unused-but-set-variable
        -Wno-unused-function
        -Wno-format-truncation
        -Wno-unused-variable
        -Wno-enum-conversion
        -Wno-implicit-function-declaration
        -Wno-pragma-messages
        -Wno-switch
        -Wno-misleading-indentation
        -Wno-unused-value
        -Wno-stringop-overflow
        -Wno-incompatible-pointer-types
        -Wno-comment
    )
endif()

set(IREADER_SIP_SOURCES
    ${IREADER_ROOT}/sdk/source/darray.c
    ${IREADER_ROOT}/sdk/source/uri-parse.c
    ${IREADER_ROOT}/sdk/source/uuid.c
)
aux_source_directory(${IREADER_ROOT}/libsip/src IREADER_SIP_SOURCES)
aux_source_directory(${IREADER_ROOT}/libsip/src/header IREADER_SIP_SOURCES)
aux_source_directory(${IREADER_ROOT}/libsip/src/uac IREADER_SIP_SOURCES)
aux_source_directory(${IREADER_ROOT}/libsip/src/uas IREADER_SIP_SOURCES)

add_library(ireader_sip STATIC ${IREADER_SIP_SOURCES})
target_include_directories(ireader_sip SYSTEM PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/signaling_cpp/compat
    ${IREADER_ROOT}/libsip/include
    ${IREADER_ROOT}/sdk/include
    ${IREADER_ROOT}/libhttp/include
)
target_include_directories(ireader_sip PRIVATE ${IREADER_ROOT}/libsip/src)
target_compile_definitions(ireader_sip PUBLIC OS_LINUX)
target_compile_definitions(ireader_sip PRIVATE NDEBUG)
target_link_libraries(ireader_sip PUBLIC ireader_media Threads::Threads)
