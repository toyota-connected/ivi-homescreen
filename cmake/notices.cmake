#
# Copyright 2026 Toyota Connected North America
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

#
# THIRD_PARTY_NOTICES
#
# MIT, BSD-3-Clause and HPND all require their notice to travel with a binary
# redistribution, so the packages carry one file holding the license text of
# everything compiled into this build. It is generated rather than committed
# so it follows the build options: a component that is not built is not listed,
# and a submodule bump picks up its new license text without anyone editing a
# copy.
#
# Include this after every target is defined. It keys on targets, and on the
# Wayland protocol XMLs that _ivi_wl_generate() records.
#

include(GNUInstallDirs)

set(_tp "${PROJECT_SOURCE_DIR}/third_party")
set(_notices "")

macro(_ivi_notice name url file)
    if (NOT EXISTS "${file}")
        message(FATAL_ERROR "notices: ${name} has no license file at ${file}")
    endif ()
    file(READ "${file}" _text)
    string(STRIP "${_text}" _text)
    string(APPEND _notices
            "================================================================================\n"
            "${name}\n${url}\n"
            "--------------------------------------------------------------------------------\n"
            "${_text}\n\n")
endmacro()

# Components linked into every build.
_ivi_notice("asio" "https://github.com/chriskohlhoff/asio" "${_tp}/asio/LICENSE_1_0.txt")
_ivi_notice("cxxopts" "https://github.com/jarro2783/cxxopts" "${_tp}/cxxopts/LICENSE")
_ivi_notice("{fmt}" "https://github.com/fmtlib/fmt" "${_tp}/fmt/LICENSE")
_ivi_notice("RapidJSON" "https://github.com/Tencent/rapidjson" "${_tp}/rapidjson/license.txt")
_ivi_notice("toml++" "https://github.com/marzer/tomlplusplus" "${_tp}/tomlplusplus/LICENSE")
_ivi_notice("Flutter (fml, common and the desktop embedding sources)"
        "https://github.com/flutter/flutter" "${_tp}/flutter/LICENSE")
_ivi_notice("Vulkan-Headers" "https://github.com/KhronosGroup/Vulkan-Headers"
        "${_tp}/Vulkan-Headers/LICENSE.md")

if (TARGET dart_api_dl)
    _ivi_notice("Dart SDK embedding headers" "https://github.com/dart-lang/sdk"
            "${_tp}/flutter/third_party/dart/LICENSE")
endif ()

if (TARGET imgui)
    _ivi_notice("Dear ImGui" "https://github.com/ocornut/imgui" "${_tp}/imgui/LICENSE.txt")
endif ()

if (TARGET drm-cxx OR TARGET drm_cxx_cursor_load)
    _ivi_notice("drm-cxx" "https://github.com/jwinarske/drm-cxx" "${_tp}/drm-cxx/LICENSE")
    _ivi_notice("xcursor-mini (from libXcursor)" "https://gitlab.freedesktop.org/xorg/lib/libxcursor"
            "${_tp}/drm-cxx/third_party/xcursor-mini/LICENSE")
endif ()

if (TARGET wayland-cxx)
    _ivi_notice("wayland-cxx-scanner" "https://github.com/jwinarske/wayland-cxx-scanner"
            "${_tp}/wayland-cxx-scanner/LICENSE")
endif ()

# The scanner compiles each protocol XML into code that ships, and the XML's
# <copyright> block is the only place its notice exists.
get_property(_protocols GLOBAL PROPERTY IVI_WAYLAND_PROTOCOL_FILES)
if (_protocols)
    list(REMOVE_DUPLICATES _protocols)
    list(SORT _protocols)
    foreach (_xml IN LISTS _protocols)
        file(READ "${_xml}" _text)
        string(REGEX MATCH "<copyright>(.*)</copyright>" _match "${_text}")
        if (NOT _match)
            continue ()
        endif ()
        set(_text "${CMAKE_MATCH_1}")
        string(REPLACE "&lt;" "<" _text "${_text}")
        string(REPLACE "&gt;" ">" _text "${_text}")
        string(REPLACE "&quot;" "\"" _text "${_text}")
        string(REPLACE "&amp;" "&" _text "${_text}")
        string(REGEX REPLACE "\n[ \t]+" "\n" _text "${_text}")
        string(STRIP "${_text}" _text)
        get_filename_component(_name "${_xml}" NAME)
        string(APPEND _notices
                "================================================================================\n"
                "Wayland protocol ${_name}\n"
                "--------------------------------------------------------------------------------\n"
                "${_text}\n\n")
    endforeach ()
endif ()

string(CONCAT _header
        "${PROJECT_NAME} ${PROJECT_VERSION} includes the third-party software listed\n"
        "below. Each component is under the license reproduced with it. The\n"
        "${PROJECT_NAME} sources themselves are under the Apache License 2.0; see\n"
        "LICENSE.\n\n")

# Write through a temporary so an unchanged file keeps its timestamp.
file(WRITE "${PROJECT_BINARY_DIR}/THIRD_PARTY_NOTICES.tmp" "${_header}${_notices}")
configure_file("${PROJECT_BINARY_DIR}/THIRD_PARTY_NOTICES.tmp"
        "${PROJECT_BINARY_DIR}/THIRD_PARTY_NOTICES" COPYONLY)

install(FILES
        "${PROJECT_SOURCE_DIR}/LICENSE"
        "${PROJECT_BINARY_DIR}/THIRD_PARTY_NOTICES"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/${EXE_OUTPUT_NAME}")
