# SPDX-License-Identifier: GPL-3.0-or-later
# Family rule (AGENTS.md rule 4): C11 only.
# Fails if any C++ source lives under src/ or tests/.
# Script mode: cmake -DRVN_ROOT=<repo> -P no_cxx.cmake
file(GLOB_RECURSE _cxx
  ${RVN_ROOT}/src/*.cpp ${RVN_ROOT}/src/*.cc ${RVN_ROOT}/src/*.cxx
  ${RVN_ROOT}/src/*.hpp ${RVN_ROOT}/src/*.hh ${RVN_ROOT}/src/*.hxx
  ${RVN_ROOT}/tests/*.cpp ${RVN_ROOT}/tests/*.cc ${RVN_ROOT}/tests/*.cxx
  ${RVN_ROOT}/tests/*.hpp ${RVN_ROOT}/tests/*.hh ${RVN_ROOT}/tests/*.hxx)
if(_cxx)
  string(REPLACE ";" "\n  " _cxx_list "${_cxx}")
  message(FATAL_ERROR "C++ sources found (C11 only, AGENTS.md rule 4):\n  ${_cxx_list}")
endif()
