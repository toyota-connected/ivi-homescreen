#
# Copyright 2027 Toyota Connected North America
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

# Run with cmake -P by ivi_wayland_codegen_record(): SCANNER, ORIGIN, XMLS,
# HEADERS and RECORD come from there.
#
# The xml and header lines carry file names and no paths, so the records of two
# builds can be compared with diff.

file(SHA256 "${SCANNER}" _sum)
set(_text "scanner ${_sum} ${ORIGIN} ${SCANNER}\n")

foreach (_kind IN ITEMS xml header)
    if (_kind STREQUAL "xml")
        set(_files ${XMLS})
    else ()
        set(_files ${HEADERS})
    endif ()
    set(_lines "")
    foreach (_file IN LISTS _files)
        file(SHA256 "${_file}" _sum)
        get_filename_component(_name "${_file}" NAME)
        list(APPEND _lines "${_kind} ${_name} ${_sum}")
    endforeach ()
    list(SORT _lines)
    string(REPLACE ";" "\n" _lines "${_lines}")
    string(APPEND _text "${_lines}\n")
endforeach ()

file(WRITE "${RECORD}" "${_text}")
