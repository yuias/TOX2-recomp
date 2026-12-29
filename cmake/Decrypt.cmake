include_guard(GLOBAL)

include("${CMAKE_SOURCE_DIR}/cmake/rpcs3_keys.cmake")

set(TOX2_EBOOT_BIN "" CACHE FILEPATH
  "Disc PS3_GAME/USRDIR/EBOOT.BIN to decrypt into generated/inputs/EBOOT.elf (empty: not decrypted)")
set(TOX2_PUP "" CACHE FILEPATH
  "PS3UPDAT.PUP to extract libsre.prx from (empty: not extracted)")

# Shared by both presets: the decrypted content is identical. A checkout that builds more than one release needs one
# directory for each, because EBOOT.elf has the same name in all of them.
set(TOX2_INPUTS_DIR "${CMAKE_SOURCE_DIR}/generated/inputs" CACHE PATH "Directory of the decrypted inputs")

# tox2_decrypt: the offline decryption tool for EBOOT.BIN and the firmware's libsre.sprx and Japanese font, its synthetic
# unit tests, and the build steps that produce generated/inputs. Call after tox2_runtime_add_core() and
# enable_testing().
function(tox2_decrypt_add)
  set(decrypt_options ${TOX2_ARCH_FLAGS} -Wall -Wextra)

  add_library(tox2_decrypt_lib STATIC
    tools/tox2_decrypt/cli.cpp
    tools/tox2_decrypt/crypto.cpp
    tools/tox2_decrypt/keys.cpp
    tools/tox2_decrypt/sce.cpp
    tools/tox2_decrypt/prx_reloc.cpp
    tools/tox2_decrypt/pup.cpp
    tools/tox2_decrypt/self.cpp)
  target_compile_options(tox2_decrypt_lib PRIVATE ${decrypt_options})
  target_include_directories(tox2_decrypt_lib PUBLIC tools/tox2_decrypt)
  target_link_libraries(tox2_decrypt_lib PUBLIC zlibstatic PRIVATE tox2_crypto)

  add_executable(tox2_decrypt tools/tox2_decrypt/main.cpp)
  target_compile_options(tox2_decrypt PRIVATE ${decrypt_options})
  target_link_libraries(tox2_decrypt PRIVATE tox2_decrypt_lib)

  add_executable(tox2_decrypt_tests
    tools/tox2_decrypt/tests/test_main.cpp
    tools/tox2_decrypt/tests/cli_test.cpp
    tools/tox2_decrypt/tests/crypto_test.cpp
    tools/tox2_decrypt/tests/keys_test.cpp
    tools/tox2_decrypt/tests/sce_test.cpp
    tools/tox2_decrypt/tests/pup_test.cpp
    tools/tox2_decrypt/tests/reloc_test.cpp
    tools/tox2_decrypt/tests/self_test.cpp)
  target_compile_options(tox2_decrypt_tests PRIVATE ${decrypt_options})
  target_link_libraries(tox2_decrypt_tests PRIVATE tox2_decrypt_lib)

  add_test(NAME decrypt_core COMMAND tox2_decrypt_tests)
  set_tests_properties(decrypt_core PROPERTIES
    PASS_REGULAR_EXPRESSION "decrypt core tests: [0-9]+ passed, 0 failed")

  if(TOX2_EBOOT_BIN STREQUAL "" AND TOX2_PUP STREQUAL "")
    message(STATUS "TOX2: input decryption not configured (TOX2_EBOOT_BIN and TOX2_PUP are empty)")
    return()
  endif()

  tox2_resolve_rpcs3_keys()

  # The pins are read by CMake and passed as arguments, so the tool needs no JSON parser.
  set(target_json "${CMAKE_SOURCE_DIR}/config/target.json")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${target_json}")
  file(READ "${target_json}" target_text)
  string(JSON libsre_size GET "${target_text}" libsre_prx size)
  string(JSON libsre_sha256 GET "${target_text}" libsre_prx sha256)
  string(JSON libsre_firmware GET "${target_text}" libsre_prx firmware)
  string(JSON libsre_reloc_base GET "${target_text}" libsre_reloc_elf base)
  string(JSON libsre_reloc_size GET "${target_text}" libsre_reloc_elf size)
  string(JSON libsre_reloc_sha256 GET "${target_text}" libsre_reloc_elf sha256)
  string(JSON jpn_font_path GET "${target_text}" jpn_font path)
  string(JSON jpn_font_size GET "${target_text}" jpn_font size)
  string(JSON jpn_font_sha256 GET "${target_text}" jpn_font sha256)

  set(key_files "${TOX2_RPCS3_KEYS_DIR}/key_vault.h" "${TOX2_RPCS3_KEYS_DIR}/key_vault.cpp")
  set(libsre_path "dev_flash/sys/external/libsre.sprx")
  set(input_outputs)
  set(test_dir "${CMAKE_BINARY_DIR}/decrypt_test")

  if(NOT TOX2_EBOOT_BIN STREQUAL "")
    # The release is the one whose pinned hash the file has.
    if(NOT EXISTS "${TOX2_EBOOT_BIN}")
      message(FATAL_ERROR "TOX2: TOX2_EBOOT_BIN: ${TOX2_EBOOT_BIN} not found")
    endif()
    file(SHA256 "${TOX2_EBOOT_BIN}" eboot_bin_sha256)
    string(JSON target_count LENGTH "${target_text}" targets)
    math(EXPR last_target "${target_count} - 1")
    set(eboot_title_id)
    set(known_title_ids)
    foreach(index RANGE ${last_target})
      string(JSON title_id GET "${target_text}" targets ${index} title_id)
      string(JSON pinned_sha256 GET "${target_text}" targets ${index} eboot_bin sha256)
      list(APPEND known_title_ids ${title_id})
      if(pinned_sha256 STREQUAL eboot_bin_sha256)
        set(eboot_title_id ${title_id})
        string(JSON eboot_elf_size GET "${target_text}" targets ${index} eboot_elf size)
        string(JSON eboot_elf_sha256 GET "${target_text}" targets ${index} eboot_elf sha256)
      endif()
    endforeach()
    if(NOT eboot_title_id)
      list(JOIN known_title_ids ", " known_title_ids)
      message(FATAL_ERROR "TOX2: ${TOX2_EBOOT_BIN} (SHA-256 ${eboot_bin_sha256}) is not the disc executable of a "
        "supported release (${known_title_ids}); it may come from a game update")
    endif()
    message(STATUS "TOX2: EBOOT.BIN is ${eboot_title_id}")

    set(eboot_args self --keys "${TOX2_RPCS3_KEYS_DIR}" --in "${TOX2_EBOOT_BIN}"
      --expect-size ${eboot_elf_size} --expect-sha256 ${eboot_elf_sha256}
      --expect-input-sha256 ${eboot_bin_sha256})
    add_custom_command(OUTPUT "${TOX2_INPUTS_DIR}/EBOOT.elf"
      COMMAND tox2_decrypt ${eboot_args} --out "${TOX2_INPUTS_DIR}/EBOOT.elf"
      DEPENDS tox2_decrypt "${TOX2_EBOOT_BIN}" ${key_files}
      COMMENT "Decrypting EBOOT.BIN to generated/inputs/EBOOT.elf"
      VERBATIM)
    list(APPEND input_outputs "${TOX2_INPUTS_DIR}/EBOOT.elf")

    add_test(NAME decrypt_eboot COMMAND tox2_decrypt ${eboot_args} --out "${test_dir}/EBOOT.elf")
    set_tests_properties(decrypt_eboot PROPERTIES
      PASS_REGULAR_EXPRESSION "sha256 ${eboot_elf_sha256}: matches the pin"
      TIMEOUT 120)
  endif()

  if(NOT TOX2_PUP STREQUAL "")
    set(libsre_args pup --keys "${TOX2_RPCS3_KEYS_DIR}" --in "${TOX2_PUP}" --path ${libsre_path}
      --firmware ${libsre_firmware} --expect-size ${libsre_size} --expect-sha256 ${libsre_sha256})
    add_custom_command(OUTPUT "${TOX2_INPUTS_DIR}/libsre.prx"
      COMMAND tox2_decrypt ${libsre_args} --out "${TOX2_INPUTS_DIR}/libsre.prx"
      DEPENDS tox2_decrypt "${TOX2_PUP}" ${key_files}
      COMMENT "Extracting libsre.prx from the PUP to generated/inputs/libsre.prx"
      VERBATIM)
    list(APPEND input_outputs "${TOX2_INPUTS_DIR}/libsre.prx")

    add_test(NAME decrypt_libsre COMMAND tox2_decrypt ${libsre_args} --out "${test_dir}/libsre.prx")
    set_tests_properties(decrypt_libsre PROPERTIES
      PASS_REGULAR_EXPRESSION "sha256 ${libsre_sha256}: matches the pin"
      TIMEOUT 120)

    set(libsre_reloc_args reloc --in "${TOX2_INPUTS_DIR}/libsre.prx" --base ${libsre_reloc_base}
      --expect-input-sha256 ${libsre_sha256} --expect-size ${libsre_reloc_size}
      --expect-sha256 ${libsre_reloc_sha256})
    add_custom_command(OUTPUT "${TOX2_INPUTS_DIR}/libsre.reloc.elf"
      COMMAND tox2_decrypt ${libsre_reloc_args} --out "${TOX2_INPUTS_DIR}/libsre.reloc.elf"
      DEPENDS tox2_decrypt "${TOX2_INPUTS_DIR}/libsre.prx"
      COMMENT "Relocating libsre.prx to generated/inputs/libsre.reloc.elf"
      VERBATIM)
    list(APPEND input_outputs "${TOX2_INPUTS_DIR}/libsre.reloc.elf")

    add_test(NAME decrypt_libsre_reloc COMMAND tox2_decrypt ${libsre_reloc_args} --out "${test_dir}/libsre.reloc.elf")
    set_tests_properties(decrypt_libsre_reloc PROPERTIES
      PASS_REGULAR_EXPRESSION "sha256 ${libsre_reloc_sha256}: matches the pin"
      TIMEOUT 120)

    # A plain TrueType file in the same packages: no SELF decryption, so --raw.
    set(font_name SCE-PS3-SR-R-JPN.TTF)
    set(font_args pup --keys "${TOX2_RPCS3_KEYS_DIR}" --in "${TOX2_PUP}" --path ${jpn_font_path}
      --firmware ${libsre_firmware} --expect-size ${jpn_font_size} --expect-sha256 ${jpn_font_sha256} --raw)
    add_custom_command(OUTPUT "${TOX2_INPUTS_DIR}/${font_name}"
      COMMAND tox2_decrypt ${font_args} --out "${TOX2_INPUTS_DIR}/${font_name}"
      DEPENDS tox2_decrypt "${TOX2_PUP}" ${key_files}
      COMMENT "Extracting the Japanese system font from the PUP to generated/inputs/${font_name}"
      VERBATIM)
    list(APPEND input_outputs "${TOX2_INPUTS_DIR}/${font_name}")

    add_test(NAME decrypt_font COMMAND tox2_decrypt ${font_args} --out "${test_dir}/${font_name}")
    set_tests_properties(decrypt_font PROPERTIES
      PASS_REGULAR_EXPRESSION "sha256 ${jpn_font_sha256}: matches the pin"
      TIMEOUT 120)
  endif()

  add_custom_target(tox2_inputs ALL DEPENDS ${input_outputs})
endfunction()
