# hvs.codec: the display of a Raspberry Pi as a videocodec backend (freestanding,
# ROM-able): a presenter, which shows the decoders' frames on planes of the display
# through VideoCore.card's videoplane.resource.  Its function table is the backend ABI
# of videocodec/sfd/videocodec_backend.sfd; it exports no header of its own.
project(hvs.codec VERSION ${CMAKE_PROJECT_VERSION})

set(HVS_VERSTRING "$VER: ${PROJECT_NAME} ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR} ${CURRENT_DATE}")

add_executable(hvs_codec
    src/hvs_lib.c
    src/hvs_backend.c
    src/hvs_codecs.c
    src/hvs_place.c
    src/hvs_session.c
    ${VIDEOCODEC_SHARED_DIR}/picture_layout.c
    ${VIDEOCODEC_SHARED_DIR}/backend_info.c
)
target_compile_definitions(hvs_codec PRIVATE
    LIBRARY_IDSTRING="${HVS_VERSTRING}"
    LIBRARY_VERSION=${PROJECT_VERSION_MAJOR}
    LIBRARY_REVISION=${PROJECT_VERSION_MINOR}
    LIBRARY_NAME="${PROJECT_NAME}"
)
target_compile_options(hvs_codec PRIVATE ${VIDEOCODEC_MODULE_COMPILE_OPTIONS})
target_link_options(hvs_codec PRIVATE ${VIDEOCODEC_MODULE_LINK_OPTIONS})
target_include_directories(hvs_codec PRIVATE
    include
    ${VIDEOCODEC_SHARED_DIR}/include
)
target_link_libraries(hvs_codec PRIVATE videocodec_headers Emu68Common::common)

# videoplane.resource's public header and call stubs, and Picasso96's, come from the toolchain image.

emu68_module_layout(hvs_codec)
emu68_enable_lto(hvs_codec)

set_target_properties(hvs_codec PROPERTIES
    OUTPUT_NAME hvs
    SUFFIX ".codec"
)

# A backend lives in LIBS:videocodec/, where videocodec.library looks for it.
install(TARGETS hvs_codec RUNTIME DESTINATION LIBS/videocodec)
