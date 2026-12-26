# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Fails when LIST, the functions that the entries of ctest run, differs from the test functions of PROGRAM.

execute_process(COMMAND "${PROGRAM}" -functions OUTPUT_VARIABLE output RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "${PROGRAM} -functions ended with ${result}")
endif()
string(REGEX MATCHALL "[A-Za-z0-9_]+\\(\\)" functions "${output}")
list(TRANSFORM functions REPLACE "\\(\\)" "")
file(STRINGS "${LIST}" listed)
list(SORT functions)
list(SORT listed)
if(NOT functions OR NOT "${functions}" STREQUAL "${listed}")
    set(missing ${functions})
    list(REMOVE_ITEM missing ${listed})
    message(FATAL_ERROR "The entries of ctest do not run each function once. Missing: ${missing}")
endif()
