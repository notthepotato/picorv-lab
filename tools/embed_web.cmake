# embed_web.cmake - gzip web/index.html and turn it into a C header.
#
# Runs as a build step on Windows, Linux and macOS alike (pure CMake, no
# Python/shell needed). Invoked by CMakeLists.txt as:
#   cmake -DIN=<index.html> -DOUT=<web_index_gz.h> -DTMP=<dir> -P embed_web.cmake

if(NOT IN OR NOT OUT OR NOT TMP)
    message(FATAL_ERROR "embed_web.cmake needs IN, OUT and TMP")
endif()

file(MAKE_DIRECTORY "${TMP}")
get_filename_component(_name "${IN}" NAME)
configure_file("${IN}" "${TMP}/${_name}" COPYONLY)

# FORMAT raw + GZip = a plain .gz of the single file (CMake >= 3.18)
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.19)
    file(ARCHIVE_CREATE OUTPUT "${TMP}/${_name}.gz" PATHS "${TMP}/${_name}"
         FORMAT raw COMPRESSION GZip COMPRESSION_LEVEL 9)
else()
    file(ARCHIVE_CREATE OUTPUT "${TMP}/${_name}.gz" PATHS "${TMP}/${_name}"
         FORMAT raw COMPRESSION GZip)
endif()

file(READ "${TMP}/${_name}.gz" _hex HEX)
string(LENGTH "${_hex}" _hexlen)
math(EXPR _len "${_hexlen} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _bytes "${_hex}")
# break into lines of 24 bytes so the file stays readable
string(REGEX REPLACE "((0x..,){24})" "\\1\n    " _bytes "${_bytes}")

file(WRITE "${OUT}.tmp"
"/* Generated from web/index.html by tools/embed_web.cmake - do not edit. */
#pragma once
#include <stdint.h>
/* ${_len} bytes, gzip */
static const uint8_t web_index_gz[${_len}] = {
    ${_bytes}
};
")
# configure_file only rewrites the header if the content changed
configure_file("${OUT}.tmp" "${OUT}" COPYONLY)
file(REMOVE "${OUT}.tmp")
