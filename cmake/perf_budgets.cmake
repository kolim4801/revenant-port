# SPDX-License-Identifier: GPL-3.0-or-later
# perf-check anchor (L0-1): the VIM1S budget table (MASTER-PLAN §7) must stay
# documented. Real budget measurements/tests attach to the "perf" ctest label
# from L2 on (budgets are regression gates, AGENTS.md rule 5).
# Script mode: cmake -DRVN_ROOT=<repo> -P perf_budgets.cmake
file(READ ${RVN_ROOT}/docs/plan/MASTER-PLAN.md _plan)
foreach(_needle IN ITEMS "VIM1S budgets" "RSS, steady" "Sim + AI + scripts + guard")
  string(FIND "${_plan}" "${_needle}" _idx)
  if(_idx LESS 0)
    message(FATAL_ERROR "MASTER-PLAN.md lost the budget anchor: '${_needle}' (section 7)")
  endif()
endforeach()
