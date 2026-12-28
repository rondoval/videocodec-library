# The logic tier's programs (tests/README.md, "The host tier"): the libraries' own sources built as CLI
# programs for vamos on the host, never installed (emu68-common's emu68_logic_program()). Each includes the
# source whose static functions it calls.
set(LOGIC_OPTIONS -Wconversion -Wsign-conversion -Wshadow -Wmissing-prototypes -Wstrict-prototypes)
set(LOGIC_DEFINITIONS LIBRARY_VERSION=${PROJECT_VERSION_MAJOR} LIBRARY_REVISION=${PROJECT_VERSION_MINOR})

emu68_logic_program(LogicTable
    SOURCES
        table.c
    INCLUDES ${PROJECT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/videocore/include ${VIDEOCODEC_SHARED_DIR}/include
    LIBRARIES videocodec_headers
    OPTIONS ${LOGIC_OPTIONS})
target_compile_definitions(LogicTable PRIVATE ${LOGIC_DEFINITIONS} LIBRARY_IDSTRING="LogicTable")
