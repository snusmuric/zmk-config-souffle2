# Copyright (c) 2026 The ZMK Contributors
# SPDX-License-Identifier: MIT

zephyr_library()
zephyr_library_include_directories(${CMAKE_SOURCE_DIR}/include)

if ((NOT CONFIG_ZMK_SPLIT) OR CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
  if(CONFIG_SOUFFLE_BEHAVIOR_AUTOCOMPLETE)
    set(SOUFFLE_AUTOCOMPLETE_MODEL "${CMAKE_CURRENT_SOURCE_DIR}/src/autocomplete/student.bin")
    set(SOUFFLE_AUTOCOMPLETE_ASSEMBLY "${CMAKE_CURRENT_BINARY_DIR}/autocomplete_model.S")
    configure_file(src/autocomplete/model_data.S.in "${SOUFFLE_AUTOCOMPLETE_ASSEMBLY}" @ONLY)
    set_source_files_properties("${SOUFFLE_AUTOCOMPLETE_ASSEMBLY}" PROPERTIES
      OBJECT_DEPENDS "${SOUFFLE_AUTOCOMPLETE_MODEL}")

    zephyr_library_sources(
      src/behaviors/behavior_autocomplete.c
      src/autocomplete/model.c
      "${SOUFFLE_AUTOCOMPLETE_ASSEMBLY}"
    )
    zephyr_library_link_libraries(m)
  endif()
endif()
