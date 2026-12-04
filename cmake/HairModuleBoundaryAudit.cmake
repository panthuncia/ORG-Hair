# Fails if the hair module reaches into a host. Run as: cmake -DHAIR_ROOT=<Plugins/Hair> -DHAIR_LINKS=<a|b|...> -P <this file>.
#
# The module side (include/, src/, shaders/, tests/, tools/, samples/) may include OpenRenderGraph, ORGModuleServices,
# BasicRHI and its own headers. It may not include a host's headers (BasicRenderer/..., the BasicRenderer integration's
# HairIntegration/...), name a BasicRenderer resource (a Builtin:: token outside a comment), or link a host library.
if(NOT HAIR_ROOT)
    message(FATAL_ERROR "HAIR_ROOT is not set")
endif()

set(_violations "")
set(_globs)
foreach(_dir include src shaders tests tools samples)
    list(APPEND _globs "${HAIR_ROOT}/${_dir}/*.h" "${HAIR_ROOT}/${_dir}/*.hpp" "${HAIR_ROOT}/${_dir}/*.cpp"
        "${HAIR_ROOT}/${_dir}/*.hlsl" "${HAIR_ROOT}/${_dir}/*.hlsli")
endforeach()
file(GLOB_RECURSE _files ${_globs})

foreach(_file IN LISTS _files)
    # Read lines without CMake's list syntax getting in the way: ';' and brackets would split or join them.
    file(READ "${_file}" _content)
    string(REPLACE ";" "," _content "${_content}")
    string(REPLACE "[" "(" _content "${_content}")
    string(REPLACE "]" ")" _content "${_content}")
    string(REPLACE "\\" "/" _content "${_content}")
    string(REPLACE "\n" ";" _lines "${_content}")
    set(_lineNumber 0)
    foreach(_line IN LISTS _lines)
        math(EXPR _lineNumber "${_lineNumber} + 1")
        # Only code counts: drop a line comment, and skip lines inside or opening a block comment's prose.
        string(REGEX REPLACE "//.*$" "" _code "${_line}")
        string(REGEX MATCH "^[ \t]*\\*" _blockProse "${_code}")
        if(_blockProse)
            continue()
        endif()
        if(_code MATCHES "#[ \t]*include[ \t]*[<\"](BasicRenderer/|basicrenderer/|HairIntegration/)")
            file(RELATIVE_PATH _rel "${HAIR_ROOT}" "${_file}")
            string(APPEND _violations "  ${_rel}:${_lineNumber}: includes a host header: ${_line}\n")
        endif()
        if(_code MATCHES "Builtin::")
            file(RELATIVE_PATH _rel "${HAIR_ROOT}" "${_file}")
            string(APPEND _violations "  ${_rel}:${_lineNumber}: names a host resource: ${_line}\n")
        endif()
    endforeach()
endforeach()

string(REPLACE "|" ";" _links "${HAIR_LINKS}")
foreach(_link IN LISTS _links)
    if(_link MATCHES "^BasicRenderer(::|$)" OR _link MATCHES "BrHairIntegration")
        string(APPEND _violations "  HairModule/HairCore link a host library: ${_link}\n")
    endif()
endforeach()

list(LENGTH _files _count)
if(_violations)
    message(FATAL_ERROR "The hair module reaches into a host:\n${_violations}")
endif()
message(STATUS "Hair module boundary: ${_count} files checked, no host includes, resources or links")
