cmake_minimum_required(VERSION 3.5)

# Set extension name here
set(TARGET_NAME pdf)

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})

add_executable(pdf_office_conversion_test test/office_conversion_test.cpp)
target_include_directories(pdf_office_conversion_test PRIVATE src/include)
add_executable(pdf_barcode_content_test test/barcode_content_test.cpp
                                        src/barcode_content.cpp)
target_include_directories(pdf_barcode_content_test PRIVATE src/include)
add_executable(pdf_chat_reply_test test/chat_reply_test.cpp src/chat_reply.cpp)
target_include_directories(pdf_chat_reply_test PRIVATE src/include)

set(CMAKE_CXX_STANDARD
    "17"
    CACHE STRING "C++ standard to enforce")
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Dependencies: poppler-cpp (text + rendering), tesseract + leptonica (OCR). In
# CI / on POSIX these resolve via pkg-config (brew install poppler tesseract
# leptonica, or vcpkg-provided .pc files). On Windows + vcpkg we use the CONFIG
# packages and find_path/find_library instead, since pkgconf static resolution
# is unreliable there.
include_directories(src/include)

# the other sources — DuckDB + poppler-cpp (no tesseract/leptonica/qpdf
# headers). ocr_ops.cpp       — tesseract + leptonica only (no
# duckdb/poppler/qpdf). qpdf_ops.cpp      — qpdf only, forced C++17 (see below).
# base14_font_data.cpp — generated: embedded base-14 substitutes for poppler.
# tessdata_embed.cpp  — generated: the tessdata_fast models for English, Russian
# and for telling scripts apart, for zero-host OCR.
#
# Community-extensions ship a single .duckdb_extension binary (no companion data
# files). Fonts are compiled in and registered via GlobalParams::addFontFile so
# pdf_redact rasterization works without system fontconfig. OCR models are
# compiled in and extracted on first use so scanned PDFs work without brew/apt
# tessdata.
set(BASE14_FONT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fonts)
set(BASE14_FONT_SCRIPT
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_base14_fonts.py)
set(BASE14_FONT_GEN ${CMAKE_CURRENT_BINARY_DIR}/base14_font_data.cpp)
# Poppler setupBaseFonts (no-fontconfig builds) expects these legacy URW names.
set(BASE14_FONT_FILES
    ${BASE14_FONT_DIR}/n019003l.pfb
    ${BASE14_FONT_DIR}/n019004l.pfb
    ${BASE14_FONT_DIR}/n019023l.pfb
    ${BASE14_FONT_DIR}/n019024l.pfb
    ${BASE14_FONT_DIR}/n021003l.pfb
    ${BASE14_FONT_DIR}/n021004l.pfb
    ${BASE14_FONT_DIR}/n021023l.pfb
    ${BASE14_FONT_DIR}/n021024l.pfb
    ${BASE14_FONT_DIR}/n022003l.pfb
    ${BASE14_FONT_DIR}/n022004l.pfb
    ${BASE14_FONT_DIR}/n022023l.pfb
    ${BASE14_FONT_DIR}/n022024l.pfb
    ${BASE14_FONT_DIR}/s050000l.pfb
    ${BASE14_FONT_DIR}/d050000l.pfb)
set(TESSDATA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/tessdata)
set(TESSDATA_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_tessdata.py)
set(TESSDATA_GEN ${CMAKE_CURRENT_BINARY_DIR}/tessdata_embed.cpp)
set(TESSDATA_FILES
    ${TESSDATA_DIR}/eng.traineddata.gz ${TESSDATA_DIR}/rus.traineddata.gz
    ${TESSDATA_DIR}/osd.traineddata.gz)
# cmaps_embed.cpp — generated: Adobe's Chinese, Japanese and Korean encodings,
# which a PDF names without defining them. Read by cjk_cmaps.cpp.
set(CMAPS_DATA ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cmaps/cmaps.bin)
set(CMAPS_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_cmaps.py)
set(CMAPS_GEN ${CMAKE_CURRENT_BINARY_DIR}/cmaps_embed.cpp)
find_package(
  Python3
  COMPONENTS Interpreter
  REQUIRED)
add_custom_command(
  OUTPUT ${BASE14_FONT_GEN}
  COMMAND ${Python3_EXECUTABLE} ${BASE14_FONT_SCRIPT} ${BASE14_FONT_DIR}
          ${BASE14_FONT_GEN}
  DEPENDS ${BASE14_FONT_SCRIPT} ${BASE14_FONT_FILES}
          ${BASE14_FONT_DIR}/adobe_metrics.csv
  COMMENT "Embedding base-14 substitute fonts into base14_font_data.cpp"
  VERBATIM)
add_custom_command(
  OUTPUT ${TESSDATA_GEN}
  COMMAND ${Python3_EXECUTABLE} ${TESSDATA_SCRIPT} ${TESSDATA_DIR}
          ${TESSDATA_GEN}
  DEPENDS ${TESSDATA_SCRIPT} ${TESSDATA_FILES}
  COMMENT "Embedding the Tesseract models into tessdata_embed.cpp"
  VERBATIM)
add_custom_command(
  OUTPUT ${CMAPS_GEN}
  COMMAND ${Python3_EXECUTABLE} ${CMAPS_SCRIPT} ${CMAPS_DATA} ${CMAPS_GEN}
  DEPENDS ${CMAPS_SCRIPT} ${CMAPS_DATA}
  COMMENT "Embedding the CJK encodings into cmaps_embed.cpp"
  VERBATIM)
# licenses_embed.cpp — generated: what pdf_licenses() returns. The licenses of
# these fonts and data ask for their text to go with a binary.
set(LICENSES_GEN ${CMAKE_CURRENT_BINARY_DIR}/licenses_embed.cpp)
set(LICENSES_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_licenses.py)
set(LICENSES_FONTS ${BASE14_FONT_DIR}/LICENSE)
set(LICENSES_TESSDATA ${TESSDATA_DIR}/LICENSE.tessdata_fast)
set(LICENSES_CMAPS ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cmaps/LICENSE.md)
add_custom_command(
  OUTPUT ${LICENSES_GEN}
  COMMAND
    ${Python3_EXECUTABLE} ${LICENSES_SCRIPT} ${LICENSES_GEN}
    "Fonts=${LICENSES_FONTS}"
    "Tesseract models (tessdata_fast)=${LICENSES_TESSDATA}"
    "Chinese, Japanese and Korean character maps (cmap-resources)=${LICENSES_CMAPS}"
  DEPENDS ${LICENSES_SCRIPT} ${LICENSES_FONTS} ${LICENSES_TESSDATA}
          ${LICENSES_CMAPS}
  COMMENT "Embedding the licenses of fonts and data into licenses_embed.cpp"
  VERBATIM)
set(EXTENSION_SOURCES
    src/pdf_extension.cpp
    src/registry.cpp
    src/native_reader.cpp
    src/pdf_common.cpp
    src/pdf_input.cpp
    src/pdf_output.cpp
    src/staged_file.cpp
    src/pdf_interrupt.cpp
    src/pdf_memory.cpp
    src/png_writer.cpp
    src/page_tasks.cpp
    src/page_image.cpp
    src/pdf_info.cpp
    src/pdf_options.cpp
    src/pdf_layout.cpp
    src/pdf_ruled_tables.cpp
    src/pdf_table_grid.cpp
    src/pdf_page_ocr.cpp
    src/read_pages.cpp
    src/read_by_name.cpp
    src/read_words.cpp
    src/read_lines.cpp
    src/pdf_elements.cpp
    src/read_elements.cpp
    src/read_chunks.cpp
    src/read_tables.cpp
    src/inspect_document.cpp
    src/inspect_objects.cpp
    src/inspect_revisions.cpp
    src/signatures.cpp
    src/export_text.cpp
    src/export_markdown.cpp
    src/render_pages.cpp
    src/ocr_image.cpp
    src/to_pdf.cpp
    src/text_font.cpp
    src/write_pdf.cpp
    src/write_pdf_document.cpp
    src/write_pdf_table.cpp
    src/copy_pdf.cpp
    src/document_ops.cpp
    src/split_pdf.cpp
    src/searchable_ocr.cpp
    src/redact.cpp
    src/scalar_families.cpp
    src/barcode_content.cpp
    src/ocr_endpoint.cpp
    src/chat_reply.cpp
    src/picture_pdf.cpp
    src/ocr_ops.cpp
    src/page_ink.cpp
    src/ocr_renderer.cpp
    src/qpdf_assemble.cpp
    src/qpdf_assemble_forms.cpp
    src/qpdf_assemble_tags.cpp
    src/qpdf_ops.cpp
    src/qpdf_form_draw.cpp
    src/qpdf_guard.cpp
    src/qpdf_forms.cpp
    src/qpdf_images.cpp
    src/qpdf_incremental.cpp
    src/qpdf_inspect.cpp
    src/qpdf_page_writer.cpp
    src/qpdf_signatures.cpp
    src/qpdf_changes.cpp
    src/signature_details.cpp
    src/qpdf_stamp.cpp
    src/qpdf_text.cpp
    src/poppler_private_ops.cpp
    src/glyph_names.cpp
    src/logical_order.cpp
    src/content_redactor.cpp
    src/page_drawing.cpp
    src/page_reader.cpp
    src/qpdf_redact.cpp
    src/qpdf_redact_rest.cpp
    src/check_pdf.cpp
    src/cjk_cmaps.cpp
    src/embedded_font.cpp
    src/pdfa_check.cpp
    src/pdfa_color.cpp
    src/pdfa_document.cpp
    src/pdfa_file_structure.cpp
    src/pdfa_font.cpp
    src/pdfa_fonts.cpp
    src/pdfa_glyph_list.cpp
    src/pdfa_lexer.cpp
    src/pdfa_limits.cpp
    src/pdfa_metadata.cpp
    src/pdfa_objects.cpp
    src/pdfa_pages.cpp
    src/pdfa_xmp.cpp
    src/pdfa_xmp_schemas.cpp
    src/redact_text.cpp
    src/page_scan.cpp
    ${BASE14_FONT_GEN}
    ${TESSDATA_GEN}
    ${CMAPS_GEN}
    ${LICENSES_GEN})

# vision_ocr.mm — Apple Vision only (Objective-C++, ARC). Other platforms get a
# stub that reports the backend as unavailable.
if(APPLE)
  enable_language(OBJCXX)
  list(APPEND EXTENSION_SOURCES src/vision_ocr.mm src/vision_helper.mm)
  set_source_files_properties(src/vision_ocr.mm src/vision_helper.mm
                              PROPERTIES COMPILE_OPTIONS "-fobjc-arc")

  # vision_tool.swift — a program of its own that vision_helper.mm starts,
  # embedded as bytes. Reading a document needs the macOS 26 SDK. Where the
  # selected Xcode is older, as on GitHub's macos-15 machines, another one that
  # is installed builds it; it links to nothing of the extension, so the two
  # need not agree.
  file(GLOB VISION_XCODES /Applications/Xcode*.app/Contents/Developer)
  list(
    SORT VISION_XCODES
    COMPARE NATURAL
    ORDER DESCENDING)
  set(VISION_XCODE "")
  set(VISION_SDK 0)
  foreach(DEVELOPER_DIR "" ${VISION_XCODES})
    if(VISION_SDK VERSION_GREATER_EQUAL 26)
      break()
    endif()
    set(VISION_ENV -E env --unset=SDKROOT --unset=MACOSX_DEPLOYMENT_TARGET)
    if(DEVELOPER_DIR)
      list(APPEND VISION_ENV DEVELOPER_DIR=${DEVELOPER_DIR})
    endif()
    execute_process(
      COMMAND ${CMAKE_COMMAND} ${VISION_ENV} xcrun --sdk macosx swiftc --version
      RESULT_VARIABLE NO_SWIFT
      OUTPUT_QUIET ERROR_QUIET)
    execute_process(
      COMMAND ${CMAKE_COMMAND} ${VISION_ENV} xcrun --sdk macosx
              --show-sdk-version
      OUTPUT_VARIABLE SDK
      OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(NO_SWIFT EQUAL 0 AND SDK VERSION_GREATER VISION_SDK)
      set(VISION_SDK ${SDK})
      set(VISION_XCODE ${VISION_ENV})
    endif()
  endforeach()
  message(STATUS "vision_tool.swift: macOS SDK ${VISION_SDK}")
  set(VISION_TOOL_GEN ${CMAKE_CURRENT_BINARY_DIR}/vision_tool_embed.cpp)
  set(VISION_TOOL_SCRIPT
      ${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_vision_tool.py)
  set(VISION_TOOL_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/src/vision_tool.swift)
  if(VISION_XCODE)
    set(VISION_TOOL ${CMAKE_CURRENT_BINARY_DIR}/duckdb_pdf_vision)
    if(CMAKE_OSX_ARCHITECTURES)
      list(GET CMAKE_OSX_ARCHITECTURES 0 VISION_ARCH)
    else()
      set(VISION_ARCH ${CMAKE_SYSTEM_PROCESSOR})
    endif()
    add_custom_command(
      OUTPUT ${VISION_TOOL}
      COMMAND
        ${CMAKE_COMMAND} ${VISION_XCODE} xcrun --sdk macosx swiftc -O
        -swift-version 5 -parse-as-library -target
        ${VISION_ARCH}-apple-macos13.0 ${VISION_TOOL_SOURCE} -o ${VISION_TOOL}
      DEPENDS ${VISION_TOOL_SOURCE}
      COMMENT "Building the program that calls Apple Vision from Swift"
      VERBATIM)
    set(VISION_TOOL_BUILT ${VISION_TOOL})
  else()
    set(VISION_TOOL -)
  endif()
  add_custom_command(
    OUTPUT ${VISION_TOOL_GEN}
    COMMAND ${Python3_EXECUTABLE} ${VISION_TOOL_SCRIPT} ${VISION_TOOL}
            ${VISION_TOOL_GEN}
    DEPENDS ${VISION_TOOL_SCRIPT} ${VISION_TOOL_BUILT}
    COMMENT "Embedding that program into vision_tool_embed.cpp"
    VERBATIM)
  set_source_files_properties(${VISION_TOOL_GEN} PROPERTIES GENERATED TRUE)
  list(APPEND EXTENSION_SOURCES ${VISION_TOOL_GEN})
else()
  list(APPEND EXTENSION_SOURCES src/vision_ocr_stub.cpp)
endif()

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

# A process that renders a page keeps its environment: the extension linked
# statically, the way the CLI and unittest link it.
add_executable(pdf_process_env_test test/process_env_test.cpp)
target_link_libraries(pdf_process_env_test duckdb_static)
link_extension_libraries(pdf_process_env_test "")

# Written files get the permissions the umask allows.
add_executable(pdf_output_permissions_test test/output_permissions_test.cpp)
target_link_libraries(pdf_output_permissions_test duckdb_static)
link_extension_libraries(pdf_output_permissions_test "")

# Reads the streams of a redacted file, which no SQL function shows.
add_executable(pdf_redact_contents_test test/redact_contents_test.cpp)
target_link_libraries(pdf_redact_contents_test duckdb_static)
link_extension_libraries(pdf_redact_contents_test "")
find_package(ZLIB REQUIRED)
target_link_libraries(pdf_redact_contents_test ZLIB::ZLIB)

if(APPLE)
  find_library(PDF_CORESERVICES CoreServices REQUIRED)
  find_library(PDF_FOUNDATION Foundation REQUIRED)
  find_library(PDF_COREGRAPHICS CoreGraphics REQUIRED)
  find_library(PDF_IMAGEIO ImageIO REQUIRED)
  find_library(PDF_VISION Vision REQUIRED)
  set(PDF_APPLE_FRAMEWORKS ${PDF_CORESERVICES} ${PDF_FOUNDATION}
                           ${PDF_COREGRAPHICS} ${PDF_IMAGEIO} ${PDF_VISION})
  target_link_libraries(${EXTENSION_NAME} ${PDF_APPLE_FRAMEWORKS})
  target_link_libraries(${LOADABLE_EXTENSION_NAME} ${PDF_APPLE_FRAMEWORKS})

  # Vision goes on reading when macOS deletes the models it compiled.
  add_executable(pdf_vision_helper_test test/vision_helper_test.mm)
  set_source_files_properties(test/vision_helper_test.mm
                              PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  target_include_directories(pdf_vision_helper_test PRIVATE src)
  target_link_libraries(pdf_vision_helper_test duckdb_static)
  link_extension_libraries(pdf_vision_helper_test "")
endif()

set_source_files_properties(${BASE14_FONT_GEN} PROPERTIES GENERATED TRUE)
set_source_files_properties(${TESSDATA_GEN} PROPERTIES GENERATED TRUE)
set_source_files_properties(${CMAPS_GEN} PROPERTIES GENERATED TRUE)
set_source_files_properties(${LICENSES_GEN} PROPERTIES GENERATED TRUE)

# C++ isolation (NOT on the DuckDB-facing sources — ODR with C++11
# libduckdb_static): qpdf_*.cpp + content_redactor.cpp — qpdf headers need C++17
# (string_view). ocr_renderer.cpp — Tesseract's renderer.h needs C++14 (deduced
# return type). poppler_private_ops.cpp + page_reader.cpp + page_drawing.cpp +
# base14_font_data.cpp — GlobalParams.h / Error.h from poppler private-api now
# need C++20 (std::span, string::starts_with / ends_with). C++17 is not enough
# on current vcpkg poppler. C++11 still cannot parse them; private-api feature
# installs the headers. Per-source COMPILE_OPTIONS (not target CXX_STANDARD).
set(_PDF_CXX17 "$<IF:$<CXX_COMPILER_ID:MSVC>,/std:c++17,-std=c++17>")
set(_PDF_CXX14 "$<IF:$<CXX_COMPILER_ID:MSVC>,/std:c++14,-std=c++14>")
set(_PDF_CXX20 "$<IF:$<CXX_COMPILER_ID:MSVC>,/std:c++20,-std=c++20>")
set_source_files_properties(
  src/qpdf_assemble.cpp
  src/qpdf_assemble_forms.cpp
  src/qpdf_assemble_tags.cpp
  src/qpdf_ops.cpp
  src/qpdf_form_draw.cpp
  src/qpdf_guard.cpp
  src/qpdf_forms.cpp
  src/qpdf_images.cpp
  src/qpdf_incremental.cpp
  src/qpdf_inspect.cpp
  src/qpdf_page_writer.cpp
  src/qpdf_redact.cpp
  src/qpdf_redact_rest.cpp
  src/qpdf_signatures.cpp
  src/qpdf_changes.cpp
  src/signature_details.cpp
  src/qpdf_stamp.cpp
  src/qpdf_text.cpp
  src/content_redactor.cpp
  src/pdfa_check.cpp
  src/pdfa_color.cpp
  src/pdfa_document.cpp
  src/pdfa_file_structure.cpp
  src/pdfa_font.cpp
  src/pdfa_fonts.cpp
  src/pdfa_lexer.cpp
  src/pdfa_limits.cpp
  src/pdfa_metadata.cpp
  src/pdfa_objects.cpp
  src/pdfa_pages.cpp
  src/pdfa_xmp.cpp
  src/pdfa_xmp_schemas.cpp
  PROPERTIES COMPILE_OPTIONS "${_PDF_CXX17}")
set_source_files_properties(src/ocr_renderer.cpp PROPERTIES COMPILE_OPTIONS
                                                            "${_PDF_CXX14}")
set_source_files_properties(
  src/poppler_private_ops.cpp src/page_reader.cpp src/page_drawing.cpp
  src/pdfa_glyph_list.cpp PROPERTIES COMPILE_OPTIONS "${_PDF_CXX20}")
set_source_files_properties(${BASE14_FONT_GEN} PROPERTIES COMPILE_OPTIONS
                                                          "${_PDF_CXX20}")

if(NOT WIN32)
  # ---- POSIX path: pkg-config ----
  find_package(PkgConfig REQUIRED)

  if(VCPKG_TOOLCHAIN)
    # ---- vcpkg (static) path: the community-extensions CI ----
    # vcpkg ships poppler/tesseract/leptonica as STATIC archives. We use
    # pkg-config only to locate headers + the install lib dir; we do NOT trust
    # its link line. vcpkg builds tesseract with CMake, and the generated
    # tesseract.pc does not declare the full transitive static closure:
    # libtesseract.a references libcurl + libarchive (traineddata download /
    # archive reading), which in turn pull in ssl/crypto/zstd/lzma/bz2/..., and
    # libpoppler.a references freetype/harfbuzz/jpeg/png/openjpeg/zlib.
    # `pkg-config --static` silently omits any of these not reachable via
    # Requires.private, so the final link fails with undefined
    # curl_easy_*/archive_* symbols.
    #
    # Rather than hand-maintain a fragile dependency list, link EVERY archive
    # vcpkg installed: over-linking is harmless for a static link (the linker
    # pulls in only objects that resolve a referenced symbol). This mirrors the
    # Windows branch below. Crucially the archives are attached to the *static*
    # extension target so the closure also propagates into DuckDB's own
    # executables (duckdb / unittest / plan_serializer), which link the
    # extension by target name and -- unlike a shared library -- do not tolerate
    # unresolved symbols.
    pkg_check_modules(POPPLER_CPP REQUIRED poppler-cpp)
    # Core libpoppler headers (Error.h, GlobalParams.h) — NOT re-exported by
    # poppler-cpp. Required for setErrorCallback (fail-loudly) and
    # GlobalParams::addFontFile (bundled base-14). System path already links
    # PkgConfig::POPPLER; Windows derives parent of poppler/cpp. vcpkg was
    # missing this and community linux_arm64 failed with "GlobalParams.h /
    # Error.h: No such file or directory".
    pkg_check_modules(POPPLER poppler)
    set(_PDF_POPPLER_INCS ${POPPLER_CPP_INCLUDE_DIRS})
    if(POPPLER_FOUND)
      list(APPEND _PDF_POPPLER_INCS ${POPPLER_INCLUDE_DIRS})
    endif()
    foreach(_inc IN LISTS POPPLER_CPP_INCLUDE_DIRS)
      get_filename_component(_leaf "${_inc}" NAME)
      if(_leaf STREQUAL "cpp")
        get_filename_component(_parent "${_inc}" DIRECTORY)
        list(APPEND _PDF_POPPLER_INCS "${_parent}")
      endif()
      if(EXISTS "${_inc}/poppler/Error.h")
        list(APPEND _PDF_POPPLER_INCS "${_inc}/poppler")
      endif()
    endforeach()
    list(REMOVE_DUPLICATES _PDF_POPPLER_INCS)
    pkg_check_modules(TESSERACT REQUIRED tesseract)
    pkg_check_modules(LEPTONICA REQUIRED lept)
    # qpdf (pdf_merge/pdf_split/pdf_rotate): pkg-config only for headers —
    # libqpdf.a joins the link via the GLOB over-link below like every other
    # vcpkg archive. Built with default-features OFF, so qpdf uses its built-in
    # native crypto (no openssl/gnutls in the closure).
    pkg_check_modules(LIBQPDF REQUIRED libqpdf)
    # OpenSSL for pdf_signatures CMS/PKCS#7 verification (tier 2). We need only
    # the headers here — vcpkg installs libssl.a / libcrypto.a into the same lib
    # dir, so they join the link via the GLOB over-link below like every other
    # vcpkg archive. (This is OUR dependency, not qpdf's; qpdf still uses its
    # built-in native crypto with default-features OFF.)
    pkg_check_modules(OPENSSL REQUIRED openssl)
    include_directories(
      ${_PDF_POPPLER_INCS} ${TESSERACT_INCLUDE_DIRS} ${LEPTONICA_INCLUDE_DIRS}
      ${LIBQPDF_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIRS})
    # Targets are created before this block; pin includes on them so the
    # generated base14_font_data.cpp (and every other TU) sees core poppler.
    target_include_directories(
      ${EXTENSION_NAME}
      PRIVATE ${_PDF_POPPLER_INCS} ${TESSERACT_INCLUDE_DIRS}
              ${LEPTONICA_INCLUDE_DIRS} ${LIBQPDF_INCLUDE_DIRS}
              ${OPENSSL_INCLUDE_DIRS})
    target_include_directories(
      ${LOADABLE_EXTENSION_NAME}
      PRIVATE ${_PDF_POPPLER_INCS} ${TESSERACT_INCLUDE_DIRS}
              ${LEPTONICA_INCLUDE_DIRS} ${LIBQPDF_INCLUDE_DIRS}
              ${OPENSSL_INCLUDE_DIRS})

    if(DEFINED TESSERACT_LIBDIR AND EXISTS "${TESSERACT_LIBDIR}")
      set(VCPKG_STATIC_LIBDIR "${TESSERACT_LIBDIR}")
    else()
      list(GET TESSERACT_LIBRARY_DIRS 0 VCPKG_STATIC_LIBDIR)
    endif()
    file(GLOB VCPKG_STATIC_ARCHIVES "${VCPKG_STATIC_LIBDIR}/*.a")
    if(NOT VCPKG_STATIC_ARCHIVES)
      message(
        FATAL_ERROR
          "pdf: no static archives found under '${VCPKG_STATIC_LIBDIR}'")
    endif()

    # DROP vcpkg's mbedTLS archives (libmbedcrypto/libmbedtls/libmbedx509) from
    # the over-link set: DuckDB statically bundles its OWN mbedTLS inside
    # libduckdb_static.a (third_party/mbedtls -> cipher_wrap.cpp.o etc.). curl —
    # pulled in transitively by tesseract — references mbedTLS symbols, and the
    # pdf_to_svg PNG-writer code path now reaches that closure, so ld would
    # otherwise pull cipher_wrap.c.o from BOTH vcpkg's libmbedcrypto.a AND
    # DuckDB's bundled copy, yielding `duplicate symbol
    # _mbedtls_cipher_definitions / _mbedtls_cipher_base_lookup_table`. macOS
    # ld64 errors hard on that (Linux's --start-group merely picks the first,
    # which is why only MacOS failed). Letting DuckDB's bundled mbedTLS satisfy
    # those references resolves the collision; the vcpkg curl/poppler objects
    # link against the bundled symbols instead.
    set(VCPKG_STATIC_ARCHIVES_FILTERED "")
    foreach(_lib ${VCPKG_STATIC_ARCHIVES})
      get_filename_component(_libname "${_lib}" NAME)
      if(_libname MATCHES "^libmbed")
        message(
          STATUS
            "pdf: excluding vcpkg mbedTLS archive from over-link (DuckDB bundles its own): ${_libname}"
        )
      else()
        list(APPEND VCPKG_STATIC_ARCHIVES_FILTERED "${_lib}")
      endif()
    endforeach()
    set(VCPKG_STATIC_ARCHIVES ${VCPKG_STATIC_ARCHIVES_FILTERED})

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      # GNU ld is single-pass; wrap the whole archive set in a group so the
      # cyclic deps among
      # poppler/tesseract/leptonica/curl/archive/crypto/freetype resolve
      # regardless of order. (mach-o ld is multi-pass and neither needs nor
      # supports this, so it is Linux-only.)
      set(PDF_POSIX_LINK -Wl,--start-group ${VCPKG_STATIC_ARCHIVES}
                         -Wl,--end-group)
    else()
      # macOS: ld64 resolves archives order-independently, so no group is
      # needed. The static closure pulls in macOS *system* dependencies that are
      # not vcpkg archives and must be linked explicitly: * libiconv      —
      # poppler-cpp's ustring::to_utf8 / from_utf8 call iconv. * CoreFoundation
      # + SystemConfiguration — libcurl (pulled in by tesseract) references
      # _CFRelease and _SCDynamicStoreCopyProxies to read the macOS system proxy
      # configuration. * Security — libcurl apple TLS verify
      # (_SecTrustEvaluateWithError, …). (On Linux iconv lives in glibc and curl
      # needs no frameworks.)
      find_library(PDF_COREFOUNDATION CoreFoundation REQUIRED)
      find_library(PDF_SYSTEMCONFIGURATION SystemConfiguration REQUIRED)
      find_library(PDF_SECURITY Security REQUIRED)
      set(PDF_POSIX_LINK ${VCPKG_STATIC_ARCHIVES} -liconv ${PDF_COREFOUNDATION}
                         ${PDF_SYSTEMCONFIGURATION} ${PDF_SECURITY})
    endif()

    target_link_libraries(${EXTENSION_NAME} ${PDF_POSIX_LINK})
    target_link_libraries(${LOADABLE_EXTENSION_NAME} ${PDF_POSIX_LINK})
  else()
    # ---- system (shared) path: local dev via Homebrew / apt ----
    # System installs are dynamic (.dylib/.so), so the IMPORTED_TARGET shared
    # link line resolves the full dependency closure at load time. (The static
    # closure is avoided here because keg-only system libs such as gettext's
    # -lintl are not on the default linker search path.)
    pkg_check_modules(POPPLER_CPP REQUIRED IMPORTED_TARGET poppler-cpp)
    # Core libpoppler (not re-exported by poppler-cpp): pdf_redact registers
    # setErrorCallback from <Error.h> to fail loudly when display fonts are
    # missing. Direct link is required so the symbol resolves at link time.
    pkg_check_modules(POPPLER REQUIRED IMPORTED_TARGET poppler)
    pkg_check_modules(TESSERACT REQUIRED IMPORTED_TARGET tesseract)
    pkg_check_modules(LEPTONICA REQUIRED IMPORTED_TARGET lept)
    # qpdf (pdf_merge/pdf_split/pdf_rotate): brew/apt qpdf ships libqpdf.pc.
    pkg_check_modules(LIBQPDF REQUIRED IMPORTED_TARGET libqpdf)
    # OpenSSL for pdf_signatures CMS/PKCS#7 verification (tier 2). Dynamic on
    # the shared path, so link the IMPORTED_TARGET explicitly.
    pkg_check_modules(OPENSSL REQUIRED IMPORTED_TARGET openssl)
    # DuckDB 2.0 adds generated C sources to extension targets. Some system .pc
    # files export a C++ standard flag; restrict it to C++ compilation.
    foreach(_dep POPPLER_CPP POPPLER TESSERACT LEPTONICA LIBQPDF OPENSSL)
      get_target_property(_options PkgConfig::${_dep} INTERFACE_COMPILE_OPTIONS)
      if(_options)
        set(_language_options "")
        foreach(_option IN LISTS _options)
          if(_option MATCHES "^-std=c\\+\\+")
            list(APPEND _language_options
                 "$<$<COMPILE_LANGUAGE:CXX>:${_option}>")
          else()
            list(APPEND _language_options "${_option}")
          endif()
        endforeach()
        set_property(TARGET PkgConfig::${_dep}
                     PROPERTY INTERFACE_COMPILE_OPTIONS "${_language_options}")
      endif()
    endforeach()
    include_directories(
      ${POPPLER_CPP_INCLUDE_DIRS} ${POPPLER_INCLUDE_DIRS}
      ${TESSERACT_INCLUDE_DIRS} ${LEPTONICA_INCLUDE_DIRS}
      ${LIBQPDF_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIRS})

    # zlib: cjk_cmaps.cpp unpacks its tables with it. libqpdf links zlib for
    # itself but does not re-export it, so we must link it ourselves. It is a
    # system dylib on macOS/apt.
    find_package(ZLIB REQUIRED)

    # ${CMAKE_DL_LIBS} is libdl on Linux (needed for the external OCR plugin
    # dlopen path in ocr_ops.cpp) and empty on macOS where dlopen is in
    # libSystem.
    target_link_libraries(
      ${EXTENSION_NAME}
      PkgConfig::POPPLER_CPP
      PkgConfig::POPPLER
      PkgConfig::TESSERACT
      PkgConfig::LEPTONICA
      PkgConfig::LIBQPDF
      PkgConfig::OPENSSL
      ZLIB::ZLIB
      ${CMAKE_DL_LIBS})
    target_link_libraries(
      ${LOADABLE_EXTENSION_NAME}
      PkgConfig::POPPLER_CPP
      PkgConfig::POPPLER
      PkgConfig::TESSERACT
      PkgConfig::LEPTONICA
      PkgConfig::LIBQPDF
      PkgConfig::OPENSSL
      ZLIB::ZLIB
      ${CMAKE_DL_LIBS})
  endif()
else()
  # ---- Windows path: vcpkg CONFIG packages + find_path/find_library ----
  find_package(Tesseract CONFIG REQUIRED)
  find_package(Leptonica CONFIG REQUIRED)

  # poppler-cpp has no CMake config export; locate it manually. vcpkg installs
  # headers under <prefix>/include/poppler/cpp and the import lib as
  # poppler-cpp.lib.
  find_path(
    POPPLER_CPP_INCLUDE_DIR
    NAMES poppler-document.h
    PATH_SUFFIXES poppler/cpp)
  find_library(POPPLER_CPP_LIBRARY NAMES poppler-cpp)
  find_library(POPPLER_LIBRARY NAMES poppler)

  if(NOT POPPLER_CPP_INCLUDE_DIR OR NOT POPPLER_CPP_LIBRARY)
    message(
      FATAL_ERROR
        "poppler-cpp not found (include=${POPPLER_CPP_INCLUDE_DIR} lib=${POPPLER_CPP_LIBRARY})"
    )
  endif()

  # Include both the cpp subdir (for poppler-document.h etc.) and its parent,
  # plus the top-level vcpkg include dir (for tesseract/baseapi.h,
  # leptonica/allheaders.h). POPPLER_INCLUDE_PARENT is <prefix>/include/poppler;
  # its parent is <prefix>/include.
  get_filename_component(POPPLER_INCLUDE_PARENT "${POPPLER_CPP_INCLUDE_DIR}"
                         DIRECTORY)
  get_filename_component(VCPKG_INCLUDE_DIR "${POPPLER_INCLUDE_PARENT}"
                         DIRECTORY)
  include_directories(${POPPLER_CPP_INCLUDE_DIR} ${POPPLER_INCLUDE_PARENT}
                      ${VCPKG_INCLUDE_DIR})

  # qpdf (pdf_merge/pdf_split/pdf_rotate): headers live under the same vcpkg
  # include dir added above (<prefix>/include/qpdf/...), and qpdf.lib joins the
  # link via the whole-directory GLOB below. Probe for it here only so a missing
  # vcpkg qpdf install fails at configure time with a clear message instead of
  # at link time.
  find_library(QPDF_LIBRARY NAMES qpdf libqpdf)
  if(NOT QPDF_LIBRARY)
    message(
      FATAL_ERROR
        "pdf: qpdf not found in the vcpkg installed tree (is \"qpdf\" in vcpkg.json?)"
    )
  endif()

  # poppler-cpp/poppler/tesseract/leptonica are static libs; on Windows the
  # transitive dependency closure (freetype, libpng, jpeg, iconv/charset, zlib,
  # lzma, openjpeg, brotli, bz2, gif, tiff, webp, AND tesseract's libcurl +
  # libarchive + openssl for model download/traineddata reading) is NOT resolved
  # automatically the way pkg-config does on POSIX. Link the whole vcpkg static
  # lib directory: over-linking is harmless for a static link (the linker only
  # pulls in referenced objects) and guarantees every transitive symbol
  # resolves.
  get_filename_component(VCPKG_LIB_DIR "${POPPLER_CPP_LIBRARY}" DIRECTORY)
  file(GLOB VCPKG_ALL_LIBS "${VCPKG_LIB_DIR}/*.lib")

  # Order the primaries first so their references drive symbol resolution.
  set(WIN_PDF_LIBS ${POPPLER_CPP_LIBRARY})
  if(POPPLER_LIBRARY)
    list(APPEND WIN_PDF_LIBS ${POPPLER_LIBRARY})
  endif()
  list(APPEND WIN_PDF_LIBS ${VCPKG_ALL_LIBS})

  # legacy_stdio_definitions resolves __stdio_common_* / __imp_* stdio symbols
  # that the older-CRT-compiled vcpkg deps reference. The remaining libs are
  # Windows SDK import libraries needed by libcurl/openssl/libarchive (which
  # tesseract pulls in): crypt32/secur32/bcrypt (TLS/crypto), ws2_32/iphlpapi
  # (sockets), xmllite (libarchive XAR), wldap32/normaliz (curl), plus the
  # common advapi32/user32/crypt helpers.
  list(
    APPEND
    WIN_PDF_LIBS
    legacy_stdio_definitions.lib
    crypt32.lib
    secur32.lib
    bcrypt.lib
    ws2_32.lib
    iphlpapi.lib
    xmllite.lib
    wldap32.lib
    normaliz.lib
    advapi32.lib
    user32.lib
    gdi32.lib)

  # CRITICAL: the extension objects' C runtime MUST match the vcpkg deps and
  # duckdb_static, or the link fails — either LNK2038 (RuntimeLibrary MD vs MT
  # mismatch) or LNK2005 duplicate-CRT-symbol errors (e.g. std::codecvt defined
  # in both msvcprt.lib/MSVCP140.dll and the static libs). The CRT is determined
  # by the vcpkg triplet: x64-windows-static-release  -> static CRT (/MT)
  # [community-extensions CI] x64-windows-static-md       -> dynamic CRT (/MD)
  # Pick to match. Requires policy CMP0091=NEW (MSVC_RUNTIME_LIBRARY), which
  # DuckDB's build already sets.
  if(VCPKG_TARGET_TRIPLET MATCHES "-md")
    set(PDF_MSVC_RUNTIME "MultiThreadedDLL")
  else()
    set(PDF_MSVC_RUNTIME "MultiThreaded")
  endif()
  set_property(TARGET ${EXTENSION_NAME} PROPERTY MSVC_RUNTIME_LIBRARY
                                                 "${PDF_MSVC_RUNTIME}")
  set_property(TARGET ${LOADABLE_EXTENSION_NAME} PROPERTY MSVC_RUNTIME_LIBRARY
                                                          "${PDF_MSVC_RUNTIME}")

  target_link_libraries(${EXTENSION_NAME} ${WIN_PDF_LIBS})
  target_link_libraries(${LOADABLE_EXTENSION_NAME} ${WIN_PDF_LIBS})
endif()

# FreeType and libxml2 for pdf_check, libpng for pdf_render. The static builds
# have them already, below poppler and tesseract, and link them with every other
# archive.
find_path(PDF_LIBXML2_INCLUDE_DIR libxml/parser.h PATH_SUFFIXES libxml2
                                                                REQUIRED)
find_path(PDF_FREETYPE_INCLUDE_DIR ft2build.h PATH_SUFFIXES freetype2 REQUIRED)
find_path(PDF_PNG_INCLUDE_DIR png.h PATH_SUFFIXES libpng16 REQUIRED)
include_directories(${PDF_LIBXML2_INCLUDE_DIR} ${PDF_FREETYPE_INCLUDE_DIR}
                    ${PDF_PNG_INCLUDE_DIR})
if(VCPKG_TOOLCHAIN OR WIN32)
  add_compile_definitions(LIBXML_STATIC)
else()
  find_library(PDF_LIBXML2_LIBRARY xml2 REQUIRED)
  find_library(PDF_FREETYPE_LIBRARY freetype REQUIRED)
  find_library(PDF_PNG_LIBRARY png REQUIRED)
  target_link_libraries(${EXTENSION_NAME} ${PDF_LIBXML2_LIBRARY}
                        ${PDF_FREETYPE_LIBRARY} ${PDF_PNG_LIBRARY})
  target_link_libraries(${LOADABLE_EXTENSION_NAME} ${PDF_LIBXML2_LIBRARY}
                        ${PDF_FREETYPE_LIBRARY} ${PDF_PNG_LIBRARY})
endif()

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
