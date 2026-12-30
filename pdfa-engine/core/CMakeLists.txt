set(PDFA_TP ${CMAKE_CURRENT_SOURCE_DIR}/../third_party)

if(NOT EMSCRIPTEN)
  find_package(qpdf CONFIG REQUIRED)
  find_package(Freetype REQUIRED)
  find_package(OpenJPEG CONFIG REQUIRED PATHS /opt/homebrew/opt/openjpeg/lib/cmake)
  find_package(JPEG REQUIRED)
  find_package(ZLIB REQUIRED)
  find_library(LCMS2_LIBRARY NAMES lcms2 PATHS /opt/homebrew/lib /usr/local/lib)
  find_path(LCMS2_INCLUDE_DIR lcms2.h PATHS /opt/homebrew/include /usr/local/include)
  if(NOT LCMS2_LIBRARY OR NOT LCMS2_INCLUDE_DIR)
    message(FATAL_ERROR "lcms2 not found (brew install little-cms2)")
  endif()
endif()

set(KURA_HB_DIR ${PDFA_TP}/harfbuzz/src CACHE PATH "HarfBuzz source directory (the src/ folder of a HarfBuzz checkout)")
if(NOT EXISTS ${KURA_HB_DIR}/harfbuzz-subset.cc)
  message(FATAL_ERROR "HarfBuzz source not found at ${KURA_HB_DIR}; set KURA_HB_DIR")
endif()
add_library(kura_harfbuzz STATIC ${KURA_HB_DIR}/harfbuzz-subset.cc)
target_include_directories(kura_harfbuzz SYSTEM PUBLIC ${KURA_HB_DIR})
target_compile_definitions(kura_harfbuzz PRIVATE HB_NO_MT HB_NO_PRAGMA_GCC_DIAGNOSTIC_ERROR)
set_target_properties(kura_harfbuzz PROPERTIES CXX_STANDARD 17 POSITION_INDEPENDENT_CODE ON)
if(EMSCRIPTEN)
  target_compile_options(kura_harfbuzz PUBLIC -fwasm-exceptions)
endif()

add_library(pdfa_core STATIC
  src/engine.cpp
  src/analyze.cpp
  src/annot_look.cpp
  src/outline.cpp
  src/profile.cpp
  src/profile_parse.cpp
  src/report_json.cpp
  src/check_registry.cpp
  src/profile_fixups.cpp
  src/profile_fixups_more.cpp
  src/press_fixups.cpp
  src/image_fixups.cpp
  src/xmpedit.cpp
  src/profile_scan.cpp
  src/profile_eval.cpp
  src/profile_eval_obj.cpp
  src/profile_eval_ext.cpp
  src/profile_xmpcheck.cpp
  src/profile_check_ext_struct.cpp
  src/profile_vars.cpp
  src/profile_spatial.cpp
  src/profile_effort.cpp
  src/thin_lines.cpp
  src/crop_marks.cpp
  src/print_marks.cpp
  src/inventory.cpp
  src/objlayer.cpp
  src/htmlshim.cpp
  src/jobs.cpp
  src/vflatten.cpp
  src/semantics.cpp
  src/einvoice.cpp
  src/einvoice_read.cpp
  src/einvoice_check.cpp
  src/fontfolder.cpp
  src/sign.cpp
  src/ocr.cpp
  src/sanitize.cpp
  src/pages.cpp
  src/color.cpp
  src/colorx.cpp
  src/colorconv.cpp
  src/pdffunc.cpp
  src/textextract.cpp
  src/uacheck.cpp
  src/ua_table5.cpp
  src/barcode.cpp
  src/printx.cpp
  src/fonts.cpp
  src/fonts_glyph.cpp
  src/cmap_predef.cpp
  src/fontworld.cpp
  src/xmp.cpp
  src/limits.cpp
  src/tagging.cpp
  src/images.cpp
  src/jpx.cpp
  src/dct.cpp
  src/encodings.cpp
  assets/srgb_icc.cpp
  assets/fonts_data.cpp
  assets/agl_names.cpp
  assets/cmyk_icc.cpp
  assets/cjk_cmaps.cpp
)

target_include_directories(pdfa_core
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(pdfa_core PUBLIC kura_harfbuzz)

if(WIN32)
  get_filename_component(PDFA_WIN_LIBDIR "${LCMS2_LIBRARY}" DIRECTORY)
  target_link_directories(pdfa_core PUBLIC "${PDFA_WIN_LIBDIR}")
endif()

if(EMSCRIPTEN)
  add_library(qpdf_wasm STATIC IMPORTED)
  set_target_properties(qpdf_wasm PROPERTIES
    IMPORTED_LOCATION ${PDFA_TP}/build-qpdf-wasm/libqpdf/libqpdf.a)
  add_library(openjp2_wasm STATIC IMPORTED)
  set_target_properties(openjp2_wasm PROPERTIES
    IMPORTED_LOCATION ${PDFA_TP}/build-openjpeg-wasm/bin/libopenjp2.a)
  add_library(lcms2_wasm STATIC IMPORTED)
  set_target_properties(lcms2_wasm PROPERTIES
    IMPORTED_LOCATION ${PDFA_TP}/build-lcms2-wasm/src/liblcms2.a)

  target_include_directories(pdfa_core SYSTEM PRIVATE
    ${PDFA_TP}/qpdf-12.3.2/include
    ${PDFA_TP}/build-qpdf-wasm/include
    ${PDFA_TP}/openjpeg-2.5.4/src/lib/openjp2
    ${PDFA_TP}/build-openjpeg-wasm/src/lib/openjp2
    ${PDFA_TP}/lcms2/include
  )
  target_compile_options(pdfa_core PUBLIC -fwasm-exceptions)
  target_compile_options(pdfa_core PRIVATE "SHELL:-s USE_FREETYPE=1" "SHELL:-s USE_LIBJPEG=1" "SHELL:-s USE_ZLIB=1")
  target_link_libraries(pdfa_core PUBLIC qpdf_wasm openjp2_wasm lcms2_wasm)
  target_link_options(pdfa_core INTERFACE
    -fwasm-exceptions "SHELL:-s USE_FREETYPE=1" "SHELL:-s USE_LIBJPEG=1" "SHELL:-s USE_ZLIB=1")
else()
  target_include_directories(pdfa_core SYSTEM PUBLIC ${LCMS2_INCLUDE_DIR})
  if(PDFA_STATIC_DEPS)
    foreach(dep qpdf freetype openjp2 jpeg lcms2 png crypto)
      find_library(PDFA_A_${dep} NAMES lib${dep}.a
        HINTS /opt/homebrew/lib /opt/homebrew/opt/qpdf/lib
              /opt/homebrew/opt/freetype/lib /opt/homebrew/opt/openjpeg/lib
              /opt/homebrew/opt/jpeg-turbo/lib /opt/homebrew/opt/little-cms2/lib
              /opt/homebrew/opt/libpng/lib /opt/homebrew/opt/openssl@3/lib
              ${CMAKE_PREFIX_PATH} $ENV{CMAKE_PREFIX_PATH})
      if(NOT PDFA_A_${dep})
        message(FATAL_ERROR
          "PDFA_STATIC_DEPS is ON but lib${dep}.a was not found. Install the "
          "static library, or configure without -DPDFA_STATIC_DEPS=ON.")
      endif()
    endforeach()
    foreach(tgt qpdf::libqpdf JPEG::JPEG openjp2)
      if(TARGET ${tgt})
        get_target_property(_inc ${tgt} INTERFACE_INCLUDE_DIRECTORIES)
        if(_inc)
          target_include_directories(pdfa_core SYSTEM PUBLIC ${_inc})
        endif()
      endif()
    endforeach()
    set(PDFA_ZLIB_LINK ZLIB::ZLIB)
    set(PDFA_BZ2_LINK bz2)
    if(PDFA_STATIC_DEPS)
      find_library(PDFA_A_z NAMES libz.a
        HINTS /opt/homebrew/opt/zlib/lib ${CMAKE_PREFIX_PATH} $ENV{CMAKE_PREFIX_PATH})
      find_library(PDFA_A_bz2 NAMES libbz2.a
        HINTS /opt/homebrew/opt/bzip2/lib ${CMAKE_PREFIX_PATH} $ENV{CMAKE_PREFIX_PATH})
      if(PDFA_A_z)
        set(PDFA_ZLIB_LINK ${PDFA_A_z})
      endif()
      if(PDFA_A_bz2)
        set(PDFA_BZ2_LINK ${PDFA_A_bz2})
      endif()
    endif()
    target_include_directories(pdfa_core SYSTEM PRIVATE ${FREETYPE_INCLUDE_DIRS})
    target_link_libraries(pdfa_core
      PUBLIC ${PDFA_A_qpdf}
      PRIVATE ${PDFA_A_freetype} ${PDFA_A_png} ${PDFA_A_openjp2}
              ${PDFA_A_jpeg} ${PDFA_A_lcms2} ${PDFA_A_crypto} ${PDFA_ZLIB_LINK} ${PDFA_BZ2_LINK})
  else()
    target_link_libraries(pdfa_core
      PUBLIC qpdf::libqpdf
      PRIVATE Freetype::Freetype openjp2 JPEG::JPEG ZLIB::ZLIB ${LCMS2_LIBRARY})
  endif()
endif()

option(KURA_WITH_ZXING "Use zxing-cpp for barcode creation and reading" ON)
if(KURA_WITH_ZXING AND NOT EMSCRIPTEN)
  find_package(Threads QUIET)
  find_package(ZXing CONFIG QUIET)
  if(ZXing_FOUND)
    target_link_libraries(pdfa_core PUBLIC ZXing::ZXing)
    target_compile_definitions(pdfa_core PRIVATE KURA_WITH_ZXING)
  endif()
endif()

option(KURA_WITH_QUICKJS "Use QuickJS for profile variable scripts and process plans" ON)
if(KURA_WITH_QUICKJS AND NOT EMSCRIPTEN)
  find_path(KURA_QUICKJS_INCLUDE quickjs/quickjs.h HINTS /opt/homebrew/opt/quickjs/include /usr/local/include)
  find_library(KURA_QUICKJS_LIB NAMES quickjs HINTS /opt/homebrew/opt/quickjs/lib/quickjs /opt/homebrew/opt/quickjs/lib /usr/local/lib/quickjs)
  if(KURA_QUICKJS_INCLUDE AND KURA_QUICKJS_LIB)
    target_include_directories(pdfa_core SYSTEM PRIVATE ${KURA_QUICKJS_INCLUDE})
    target_link_libraries(pdfa_core PUBLIC ${KURA_QUICKJS_LIB})
    target_compile_definitions(pdfa_core PRIVATE KURA_WITH_QUICKJS)
  endif()
endif()
