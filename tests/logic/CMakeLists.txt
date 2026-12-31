# The logic tier's programs (tests/README.md, "The host tier"): the libraries' own sources built as CLI
# programs for vamos on the host, never installed (emu68-common's emu68_logic_program()). Each includes the
# source whose static functions it calls.
set(LOGIC_OPTIONS -Wconversion -Wsign-conversion -Wshadow -Wmissing-prototypes -Wstrict-prototypes)
set(LOGIC_DEFINITIONS LIBRARY_VERSION=${PROJECT_VERSION_MAJOR} LIBRARY_REVISION=${PROJECT_VERSION_MINOR})
# For a program that tests emu68_has_dcache_range_ops(): emu68_logic_program() selects exec's cache
# calls, with which that check is always TRUE. Only for sources without a cache operation, as vamos
# does not run Emu68's opcodes.
set(LOGIC_RANGE_OPS -UEMU68_FORCE_LVO_CACHE_OPS)

emu68_logic_program(LogicTable
    SOURCES
        table.c
    INCLUDES ${PROJECT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/videocore/include ${VIDEOCODEC_SHARED_DIR}/include
    LIBRARIES videocodec_headers
    OPTIONS ${LOGIC_OPTIONS})
target_compile_definitions(LogicTable PRIVATE ${LOGIC_DEFINITIONS} LIBRARY_IDSTRING="LogicTable")
target_compile_options(LogicTable PRIVATE ${LOGIC_RANGE_OPS})

emu68_logic_program(LogicNarrow
    SOURCES
        narrow.c
        ${PROJECT_SOURCE_DIR}/videocore/src/narrow_picture.c
        ${PROJECT_SOURCE_DIR}/videocore/src/narrow.S
    INCLUDES ${PROJECT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/videocore/include ${VIDEOCODEC_SHARED_DIR}/include
    LIBRARIES videocodec_headers
    OPTIONS ${LOGIC_OPTIONS})
target_compile_definitions(LogicNarrow PRIVATE ${LOGIC_DEFINITIONS} LIBRARY_IDSTRING="LogicNarrow")

emu68_logic_program(LogicPispJob
    SOURCES
        pispjob.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_build.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_tables.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_tiles.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_records.c
    INCLUDES ${PROJECT_SOURCE_DIR}/pisp/include
    LIBRARIES videocodec_headers
    OPTIONS ${LOGIC_OPTIONS})

emu68_logic_program(LogicPispHw
    SOURCES
        pisphw.c
        ${PROJECT_SOURCE_DIR}/pisp/src/pisp_codecs.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_build.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_tables.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_tiles.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_records.c
    INCLUDES ${PROJECT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/pisp/include ${VIDEOCODEC_SHARED_DIR}/include
    LIBRARIES videocodec_headers
    OPTIONS ${LOGIC_OPTIONS})
target_compile_definitions(LogicPispHw PRIVATE ${LOGIC_DEFINITIONS} LIBRARY_IDSTRING="LogicPispHw")
target_compile_options(LogicPispHw PRIVATE ${LOGIC_RANGE_OPS})

emu68_logic_program(LogicPispSession
    SOURCES
        pispsession.c
        ${PROJECT_SOURCE_DIR}/pisp/src/pisp_session.c
        ${PROJECT_SOURCE_DIR}/pisp/src/pisp_plan.c
        ${PROJECT_SOURCE_DIR}/pisp/src/pisp_engine.c
        ${PROJECT_SOURCE_DIR}/pisp/src/pisp_hw.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_build.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_tables.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_tiles.c
        ${PROJECT_SOURCE_DIR}/pisp/src/job_records.c
        ${VIDEOCODEC_SHARED_DIR}/picture_layout.c
        ${VIDEOCODEC_SHARED_DIR}/picture_place.c
    INCLUDES ${PROJECT_SOURCE_DIR}/pisp/include ${VIDEOCODEC_SHARED_DIR}/include
    LIBRARIES videocodec_headers
    OPTIONS ${LOGIC_OPTIONS})
target_compile_definitions(LogicPispSession PRIVATE ${LOGIC_DEFINITIONS} LIBRARY_IDSTRING="LogicPispSession")

# hvs.codec's sessions against a model of videoplane.resource.
emu68_logic_program(LogicHvsSession
    SOURCES
        hvssession.c
        ${PROJECT_SOURCE_DIR}/hvs/src/hvs_session.c
        ${PROJECT_SOURCE_DIR}/hvs/src/hvs_place.c
        ${PROJECT_SOURCE_DIR}/hvs/src/hvs_codecs.c
        ${VIDEOCODEC_SHARED_DIR}/picture_layout.c
    INCLUDES ${PROJECT_SOURCE_DIR}/hvs/include ${VIDEOCODEC_SHARED_DIR}/include
    LIBRARIES videocodec_headers
    OPTIONS ${LOGIC_OPTIONS})
target_compile_definitions(LogicHvsSession PRIVATE ${LOGIC_DEFINITIONS} LIBRARY_IDSTRING="LogicHvsSession")
