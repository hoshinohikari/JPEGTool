cmake_minimum_required(VERSION 3.21)

if(POLICY CMP0207)
  cmake_policy(SET CMP0207 NEW)
endif()

foreach(_required JPEGTOOL_EXE VCPKG_BIN VCPKG_SHARE VCPKG_STATUS
                  MSVC_REDIST_X64 PACKAGE_STAGE PACKAGING_README
                  MSVC_REDIST_VERSION RELEASE_VERSION DUMPBIN_PATH)
  if(NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
    message(FATAL_ERROR "Missing required packaging argument: ${_required}")
  endif()
endforeach()

foreach(_path JPEGTOOL_EXE VCPKG_BIN VCPKG_SHARE VCPKG_STATUS
              MSVC_REDIST_X64 PACKAGING_README DUMPBIN_PATH)
  if(NOT EXISTS "${${_path}}")
    message(FATAL_ERROR "Packaging input does not exist: ${_path}=${${_path}}")
  endif()
endforeach()

if(NOT EXISTS "${JPEGTOOL_EXE}" OR IS_DIRECTORY "${JPEGTOOL_EXE}")
  message(FATAL_ERROR "JPEGTool executable is missing: ${JPEGTOOL_EXE}")
endif()

set(CMAKE_GET_RUNTIME_DEPENDENCIES_PLATFORM windows+pe)
set(CMAKE_GET_RUNTIME_DEPENDENCIES_TOOL dumpbin)
set(CMAKE_GET_RUNTIME_DEPENDENCIES_COMMAND "${DUMPBIN_PATH}")

# Include MSVC DLLs even when the build host can resolve them from System32;
# the packaging loop below replaces those host copies with matching x64
# redistributable files. Windows API-set imports are OS contracts, not files
# that belong in the portable archive.
file(GET_RUNTIME_DEPENDENCIES
  EXECUTABLES "${JPEGTOOL_EXE}"
  DIRECTORIES
    "${VCPKG_BIN}"
    "${MSVC_REDIST_X64}"
  RESOLVED_DEPENDENCIES_VAR _resolved_dependencies
  UNRESOLVED_DEPENDENCIES_VAR _unresolved_dependencies
  CONFLICTING_DEPENDENCIES_PREFIX _conflicting_dependencies
  PRE_EXCLUDE_REGEXES
    "^api-ms-win-.*\\.dll$"
    "^ext-ms-win-.*\\.dll$"
  POST_INCLUDE_REGEXES
    ".*[Mm][Ss][Vv][Cc][Pp].*\\.dll$"
    ".*[Vv][Cc][Rr][Uu][Nn][Tt][Ii][Mm][Ee].*\\.dll$"
    ".*[Vv][Cc][Oo][Mm][Pp].*\\.dll$"
  POST_EXCLUDE_REGEXES
    ".*[\\\\/][Ww][Ii][Nn][Dd][Oo][Ww][Ss][\\\\/].*"
    ".*[\\\\/][Ww][Ii][Nn][Ss][Xx][Ss][\\\\/].*"
)

if(_unresolved_dependencies)
  list(JOIN _unresolved_dependencies ";\n  " _unresolved_text)
  message(FATAL_ERROR "Unresolved runtime dependencies:\n  ${_unresolved_text}")
endif()

if(_conflicting_dependencies_FILENAMES)
  list(JOIN _conflicting_dependencies_FILENAMES ", " _conflicting_text)
  message(FATAL_ERROR "Conflicting runtime dependency names: ${_conflicting_text}")
endif()

file(MAKE_DIRECTORY "${PACKAGE_STAGE}" "${PACKAGE_STAGE}/licenses/vcpkg")
file(COPY_FILE "${JPEGTOOL_EXE}" "${PACKAGE_STAGE}/jpegtool.exe")
file(COPY_FILE "${PACKAGING_README}" "${PACKAGE_STAGE}/README.txt")

file(REAL_PATH "${JPEGTOOL_EXE}" _exe_real_path)
get_filename_component(_exe_directory "${_exe_real_path}" DIRECTORY)
file(REAL_PATH "${VCPKG_BIN}" _vcpkg_bin_real_path)
file(REAL_PATH "${MSVC_REDIST_X64}" _msvc_redist_real_path)
file(TO_CMAKE_PATH "${_exe_directory}" _exe_directory)
file(TO_CMAKE_PATH "${_vcpkg_bin_real_path}" _vcpkg_bin_real_path)
file(TO_CMAKE_PATH "${_msvc_redist_real_path}" _msvc_redist_real_path)
string(TOLOWER "${_exe_directory}/" _exe_prefix)
string(TOLOWER "${_vcpkg_bin_real_path}/" _vcpkg_prefix)
string(TOLOWER "${_msvc_redist_real_path}/" _msvc_redist_prefix)

set(_packaged_vcpkg_dlls)
set(_packaged_msvc_dlls)
set(_resolved_non_system)
set(_redist_dlls)
file(GLOB_RECURSE _redist_dll_candidates LIST_DIRECTORIES FALSE
  "${MSVC_REDIST_X64}/*.dll")

foreach(_dependency IN LISTS _resolved_dependencies)
  file(REAL_PATH "${_dependency}" _dependency_real_path)
  file(TO_CMAKE_PATH "${_dependency_real_path}" _dependency_normalized)
  string(TOLOWER "${_dependency_normalized}" _dependency_lower)
  get_filename_component(_dependency_name "${_dependency_real_path}" NAME)
  string(TOLOWER "${_dependency_name}" _dependency_name_lower)

  string(FIND "${_dependency_lower}/" "${_msvc_redist_prefix}" _in_msvc_redist)
  if(_in_msvc_redist EQUAL 0)
    if(NOT _dependency_name_lower MATCHES "^(msvcp|vcruntime|vcomp).+\\.dll$")
      message(FATAL_ERROR
        "Unexpected dependency resolved from the MSVC redistributable tree: "
        "${_dependency_real_path}")
    endif()
    file(COPY_FILE "${_dependency_real_path}"
      "${PACKAGE_STAGE}/${_dependency_name}")
    list(APPEND _packaged_msvc_dlls "${_dependency_name}")
    continue()
  endif()

  if(_dependency_lower MATCHES "/windows/" OR
     _dependency_lower MATCHES "/winsxs/")
    if(_dependency_name_lower MATCHES "^(msvcp|vcruntime|vcomp).+\\.dll$")
      set(_redist_match "")
      foreach(_candidate IN LISTS _redist_dll_candidates)
        get_filename_component(_candidate_name "${_candidate}" NAME)
        string(TOLOWER "${_candidate_name}" _candidate_name_lower)
        if(_candidate_name_lower STREQUAL _dependency_name_lower)
          if(_redist_match)
            message(FATAL_ERROR
              "More than one x64 MSVC redist matches ${_dependency_name}: "
              "${_redist_match}; ${_candidate}")
          endif()
          set(_redist_match "${_candidate}")
        endif()
      endforeach()
      if(NOT _redist_match)
        message(FATAL_ERROR
          "The executable imports ${_dependency_name}, but no matching x64 "
          "MSVC/OpenMP redistributable exists under ${MSVC_REDIST_X64}")
      endif()
      get_filename_component(_redist_name "${_redist_match}" NAME)
      file(COPY_FILE "${_redist_match}" "${PACKAGE_STAGE}/${_redist_name}")
      list(APPEND _packaged_msvc_dlls "${_redist_name}")
      list(APPEND _redist_dlls "${_redist_name}")
    endif()
    continue()
  endif()

  string(FIND "${_dependency_lower}/" "${_exe_prefix}" _in_exe_directory)
  string(FIND "${_dependency_lower}/" "${_vcpkg_prefix}" _in_vcpkg_bin)
  if(_in_exe_directory EQUAL 0 OR _in_vcpkg_bin EQUAL 0)
    file(COPY_FILE "${_dependency_real_path}"
      "${PACKAGE_STAGE}/${_dependency_name}")
    list(APPEND _packaged_vcpkg_dlls "${_dependency_name}")
    list(APPEND _resolved_non_system "${_dependency_real_path}")
  else()
    message(FATAL_ERROR
      "Resolved non-system dependency is outside the build output, vcpkg bin, "
      "and MSVC redist directories: ${_dependency_real_path}")
  endif()
endforeach()

list(REMOVE_DUPLICATES _packaged_vcpkg_dlls)
list(REMOVE_DUPLICATES _packaged_msvc_dlls)
list(SORT _packaged_vcpkg_dlls)
list(SORT _packaged_msvc_dlls)

# Include the copyright notice shipped for every port in the runtime-only
# manifest install. This also covers header-only and static-linked code.
file(GLOB _copyright_files LIST_DIRECTORIES FALSE
  "${VCPKG_SHARE}/*/copyright")
if(NOT _copyright_files)
  message(FATAL_ERROR "No vcpkg copyright notices found in ${VCPKG_SHARE}")
endif()

file(READ "${VCPKG_STATUS}" _vcpkg_status)
string(REPLACE "\r\n" "\n" _vcpkg_status "${_vcpkg_status}")
string(REPLACE "\r" "\n" _vcpkg_status "${_vcpkg_status}")
string(REPLACE "\n\n" "\n|PACKAGE_BREAK|\n" _vcpkg_status "${_vcpkg_status}")
string(REPLACE "\n" ";" _vcpkg_status_lines "${_vcpkg_status}")
set(_installed_packages)
set(_current_package "")
set(_current_version "")
set(_current_architecture "")
set(_current_status "")
foreach(_line IN LISTS _vcpkg_status_lines)
  if(_line STREQUAL "|PACKAGE_BREAK|")
    if(_current_package AND _current_status STREQUAL "install ok installed")
      list(APPEND _installed_packages "${_current_package}|${_current_version}|${_current_architecture}")
    endif()
    set(_current_package "")
    set(_current_version "")
    set(_current_architecture "")
    set(_current_status "")
  elseif(_line MATCHES "^Package: (.+)$")
    set(_current_package "${CMAKE_MATCH_1}")
  elseif(_line MATCHES "^Version: (.+)$")
    set(_current_version "${CMAKE_MATCH_1}")
  elseif(_line MATCHES "^Architecture: (.+)$")
    set(_current_architecture "${CMAKE_MATCH_1}")
  elseif(_line MATCHES "^Status: (.+)$")
    set(_current_status "${CMAKE_MATCH_1}")
  endif()
endforeach()
if(_current_package AND _current_status STREQUAL "install ok installed")
  list(APPEND _installed_packages "${_current_package}|${_current_version}|${_current_architecture}")
endif()

set(_license_packages)
foreach(_copyright IN LISTS _copyright_files)
  get_filename_component(_package_directory "${_copyright}" DIRECTORY)
  get_filename_component(_package_name "${_package_directory}" NAME)
  set(_version "unknown")
  foreach(_package_record IN LISTS _installed_packages)
    if(_package_record MATCHES "^${_package_name}\\|([^|]*)\\|")
      set(_version "${CMAKE_MATCH_1}")
      break()
    endif()
  endforeach()
  file(MAKE_DIRECTORY "${PACKAGE_STAGE}/licenses/vcpkg/${_package_name}")
  file(COPY_FILE "${_copyright}"
    "${PACKAGE_STAGE}/licenses/vcpkg/${_package_name}/copyright")
  list(APPEND _license_packages "${_package_name} ${_version}")
endforeach()
list(SORT _license_packages)

file(WRITE "${PACKAGE_STAGE}/licenses/Microsoft-Visual-C++-Runtime.txt"
  "JPEGTool includes only the MSVC CRT and OpenMP x64 DLLs discovered in the linked executable's runtime dependency graph. The DLLs were copied from Visual Studio MSVC redistributable version ${MSVC_REDIST_VERSION}. Their distribution is limited to licensed Visual Studio users and subject to Microsoft Visual Studio license terms. See https://learn.microsoft.com/en-us/visualstudio/releases/2026/redistribution for the official redistributable file list and terms.\n")

file(WRITE "${PACKAGE_STAGE}/DEPENDENCIES.md"
  "# Runtime dependency audit\n\n"
  "- Application: JPEGTool ${RELEASE_VERSION}, Windows x64 Release\n"
  "- CPU requirement: AVX2\n"
  "- Core linkage: static; vcpkg triplet: x64-windows (dynamic)\n"
  "- MSVC/OpenMP x64 redist version: ${MSVC_REDIST_VERSION}\n"
  "- Dependency scan: CMake `file(GET_RUNTIME_DEPENDENCIES)` over the linked executable, including transitive PE imports\n"
  "- Windows System32/WinSxS and API-set dependencies are provided by Windows and are not bundled.\n\n"
  "## Bundled third-party DLLs\n\n")
if(_packaged_vcpkg_dlls)
  foreach(_dll IN LISTS _packaged_vcpkg_dlls)
    file(APPEND "${PACKAGE_STAGE}/DEPENDENCIES.md" "- `${_dll}`\n")
  endforeach()
else()
  file(APPEND "${PACKAGE_STAGE}/DEPENDENCIES.md" "- None (all third-party dependencies were statically linked or header-only).\n")
endif()
file(APPEND "${PACKAGE_STAGE}/DEPENDENCIES.md"
  "\n## Bundled Microsoft runtime DLLs\n\n"
  "Distribution of these Microsoft binaries is limited to licensed Visual Studio users and subject to the Microsoft Visual Studio license terms. See [Visual Studio Redistribution](https://learn.microsoft.com/en-us/visualstudio/releases/2026/redistribution).\n\n")
if(_packaged_msvc_dlls)
  foreach(_dll IN LISTS _packaged_msvc_dlls)
    file(APPEND "${PACKAGE_STAGE}/DEPENDENCIES.md" "- `${_dll}`\n")
  endforeach()
else()
  file(APPEND "${PACKAGE_STAGE}/DEPENDENCIES.md" "- None detected.\n")
endif()
file(APPEND "${PACKAGE_STAGE}/DEPENDENCIES.md"
  "\n## Included vcpkg copyright notices\n\n"
  "All ports installed by the runtime-only x64-windows manifest build are listed; this includes header-only and static-linked dependencies.\n\n")
foreach(_package IN LISTS _license_packages)
  file(APPEND "${PACKAGE_STAGE}/DEPENDENCIES.md" "- `${_package}`\n")
endforeach()
file(APPEND "${PACKAGE_STAGE}/DEPENDENCIES.md"
  "\nTest-only GoogleTest, cjpeg/jpegtran tools, Python and test fixtures are not included.\n")

message(STATUS "Bundled third-party DLLs: ${_packaged_vcpkg_dlls}")
message(STATUS "Bundled MSVC/OpenMP DLLs: ${_packaged_msvc_dlls}")
message(STATUS "Included vcpkg license notices for ${_license_packages}")
