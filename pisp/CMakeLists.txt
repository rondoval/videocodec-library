# pisp.codec: the Raspberry Pi 5's PiSP Back End as a videocodec backend
# (freestanding, ROM-able): a converter from the decoders' frames to RGB.
# Its function table is the backend ABI of videocodec/sfd/videocodec_backend.sfd;
# it exports no header of its own.  The job builder (src/job_*.c) is a port
# of libpisp's and keeps its BSD-2-Clause notice (NOTICE; docs/architecture.md,
# "Licensing").
project(pisp.codec VERSION ${CMAKE_PROJECT_VERSION})

set(PISP_VERSTRING "$VER: ${PROJECT_NAME} ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR} ${CURRENT_DATE}")

add_executable(pisp_codec
    src/pisp_lib.c
    src/pisp_hw.c
    src/pisp_engine.c
    src/pisp_plan.c
    src/pisp_session.c
    src/pisp_backend.c
    src/pisp_codecs.c
    src/job_build.c
    src/job_tables.c
    src/job_tiles.c
    src/job_records.c
    ${VIDEOCODEC_SHARED_DIR}/picture_layout.c
    ${VIDEOCODEC_SHARED_DIR}/backend_info.c
    ${VIDEOCODEC_SHARED_DIR}/picture_place.c
)
target_compile_definitions(pisp_codec PRIVATE
    LIBRARY_IDSTRING="${PISP_VERSTRING}"
    LIBRARY_VERSION=${PROJECT_VERSION_MAJOR}
    LIBRARY_REVISION=${PROJECT_VERSION_MINOR}
    LIBRARY_NAME="${PROJECT_NAME}"
)
target_compile_options(pisp_codec PRIVATE ${VIDEOCODEC_MODULE_COMPILE_OPTIONS})
target_link_options(pisp_codec PRIVATE ${VIDEOCODEC_MODULE_LINK_OPTIONS})
# mailbox.resource's and interrupt.library's public headers come from the toolchain image.
target_include_directories(pisp_codec PRIVATE
    include
    ${VIDEOCODEC_SHARED_DIR}/include
)
target_link_libraries(pisp_codec PRIVATE videocodec_headers Emu68Common::common)

emu68_module_layout(pisp_codec)
emu68_enable_lto(pisp_codec)
emu68_isr_z_check(pisp_codec SERVERS pisp_interrupt)

set_target_properties(pisp_codec PROPERTIES
    OUTPUT_NAME pisp
    SUFFIX ".codec"
)

# A backend lives in LIBS:videocodec/, where videocodec.library looks for it.
install(TARGETS pisp_codec RUNTIME DESTINATION LIBS/videocodec)
