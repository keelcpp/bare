# Generates a C++ header embedding two binary ELF payloads as keel::u8 arrays.
# Expected -D variables:
#   KMOD_BIN, KMOD_SYM, KAPP_BIN, KAPP_SYM, OUT_HEADER

if(NOT EXISTS "${KMOD_BIN}")
    message(FATAL_ERROR "BinToHeader: missing KMOD_BIN: ${KMOD_BIN}")
endif()
if(NOT EXISTS "${KAPP_BIN}")
    message(FATAL_ERROR "BinToHeader: missing KAPP_BIN: ${KAPP_BIN}")
endif()

function(_emit_hex_array BIN_PATH SYM_NAME OUT_VAR)
    file(READ "${BIN_PATH}" _HEX HEX)
    string(LENGTH "${_HEX}" _HLEN)
    math(EXPR _BLEN "${_HLEN} / 2")
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1u, " _BYTES "${_HEX}")
    set(${OUT_VAR} "inline constexpr keel::u8 ${SYM_NAME}[${_BLEN}] = {\n    ${_BYTES}\n};\n" PARENT_SCOPE)
endfunction()

_emit_hex_array("${KMOD_BIN}" "${KMOD_SYM}" _KMOD_DEF)
_emit_hex_array("${KAPP_BIN}" "${KAPP_SYM}" _KAPP_DEF)

set(_CONTENT
"#pragma once
#include \"keel/core.h\"

namespace keel::bare::tests::payloads {

${_KMOD_DEF}
${_KAPP_DEF}
} // namespace keel::bare::tests::payloads
"
)
file(WRITE "${OUT_HEADER}" "${_CONTENT}")
