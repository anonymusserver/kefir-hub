project(anonymus_notify
    LANGUAGES C
)

set(ANONYMUS_NOTIFY_PROGRAM_ID 42000000000A0A05)

add_executable(anonymus_notify
    source/main.c
)

set_target_properties(anonymus_notify PROPERTIES
    C_STANDARD 11
    C_EXTENSIONS ON
)

target_compile_options(anonymus_notify PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
)

find_program(NX_ELF2NSO_EXE NAMES elf2nso HINTS "${DEVKITPRO}/tools/bin" REQUIRED)
find_program(NX_NPDMTOOL_EXE NAMES npdmtool HINTS "${DEVKITPRO}/tools/bin" REQUIRED)
find_program(NX_BUILD_PFS0_EXE NAMES build_pfs0 HINTS "${DEVKITPRO}/tools/bin" REQUIRED)

set(ANONYMUS_NOTIFY_NSO "${CMAKE_CURRENT_BINARY_DIR}/anonymus_notify.nso")
set(ANONYMUS_NOTIFY_NPDM "${CMAKE_CURRENT_BINARY_DIR}/anonymus_notify.npdm")
set(ANONYMUS_NOTIFY_EXEFS_DIR "${CMAKE_CURRENT_BINARY_DIR}/exefs")
set(ANONYMUS_NOTIFY_EXEFS_NSP "${CMAKE_CURRENT_BINARY_DIR}/exefs.nsp")
set(ANONYMUS_NOTIFY_CONTENTS_DIR "${CMAKE_BINARY_DIR}/atmosphere/contents/${ANONYMUS_NOTIFY_PROGRAM_ID}")

add_custom_command(
    OUTPUT "${ANONYMUS_NOTIFY_NSO}"
    COMMAND ${NX_ELF2NSO_EXE} "$<TARGET_FILE:anonymus_notify>" "${ANONYMUS_NOTIFY_NSO}"
    DEPENDS anonymus_notify
    COMMENT "Converting anonymus_notify to NSO format"
    VERBATIM
)

add_custom_command(
    OUTPUT "${ANONYMUS_NOTIFY_NPDM}"
    COMMAND ${NX_NPDMTOOL_EXE} "${CMAKE_CURRENT_SOURCE_DIR}/anonymus_notify.json" "${ANONYMUS_NOTIFY_NPDM}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/anonymus_notify.json"
    COMMENT "Generating NPDM for anonymus_notify"
    VERBATIM
)

add_custom_command(
    OUTPUT "${ANONYMUS_NOTIFY_EXEFS_NSP}"
    COMMAND ${CMAKE_COMMAND} -E remove_directory "${ANONYMUS_NOTIFY_EXEFS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ANONYMUS_NOTIFY_EXEFS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy "${ANONYMUS_NOTIFY_NSO}" "${ANONYMUS_NOTIFY_EXEFS_DIR}/main"
    COMMAND ${CMAKE_COMMAND} -E copy "${ANONYMUS_NOTIFY_NPDM}" "${ANONYMUS_NOTIFY_EXEFS_DIR}/main.npdm"
    COMMAND ${NX_BUILD_PFS0_EXE} "${ANONYMUS_NOTIFY_EXEFS_DIR}" "${ANONYMUS_NOTIFY_EXEFS_NSP}"
    DEPENDS "${ANONYMUS_NOTIFY_NSO}" "${ANONYMUS_NOTIFY_NPDM}"
    COMMENT "Packing anonymus_notify ExeFS"
    VERBATIM
)

add_custom_target(anonymus_notify_exefs ALL
    DEPENDS "${ANONYMUS_NOTIFY_EXEFS_NSP}"
)

add_custom_command(
    TARGET anonymus_notify_exefs POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ANONYMUS_NOTIFY_CONTENTS_DIR}/flags"
    COMMAND ${CMAKE_COMMAND} -E copy "${ANONYMUS_NOTIFY_EXEFS_NSP}" "${ANONYMUS_NOTIFY_CONTENTS_DIR}/exefs.nsp"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/toolbox.json" "${ANONYMUS_NOTIFY_CONTENTS_DIR}/toolbox.json"
    COMMAND ${CMAKE_COMMAND} -E touch "${ANONYMUS_NOTIFY_CONTENTS_DIR}/flags/boot2.flag"
)
