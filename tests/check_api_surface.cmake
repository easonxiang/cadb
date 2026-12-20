# Verify the public API surface: CADB_API declarations in the public
# headers, the checked-in symbol manifests, and (for shared builds on
# Linux/macOS) the exported dynamic symbols must all agree.
# Inputs: SOURCE_DIR, LIBRARY_FILE (may be empty), PAIRING_LIBRARY_FILE,
#         BUILD_SHARED (ON/OFF), SYSTEM_NAME.

function(cadb_read_manifest path out_var)
    file(STRINGS "${path}" lines)
    set(symbols "")
    foreach(line IN LISTS lines)
        string(STRIP "${line}" line)
        if(line AND NOT line MATCHES "^#")
            list(APPEND symbols "${line}")
        endif()
    endforeach()
    list(SORT symbols)
    set(${out_var} "${symbols}" PARENT_SCOPE)
endfunction()

function(cadb_header_symbols header out_var)
    file(READ "${header}" content)
    string(REGEX MATCHALL "CADB_API[^\n;]*cadb_[a-z0-9_]+[ ]*\\(" decls "${content}")
    set(symbols "")
    foreach(decl IN LISTS decls)
        string(REGEX MATCH "(cadb_[a-z0-9_]+)[ ]*\\($" _ "${decl}")
        list(APPEND symbols "${CMAKE_MATCH_1}")
    endforeach()
    list(SORT symbols)
    list(REMOVE_DUPLICATES symbols)
    set(${out_var} "${symbols}" PARENT_SCOPE)
endfunction()

function(cadb_compare label actual expected)
    if(NOT "${actual}" STREQUAL "${expected}")
        message(FATAL_ERROR
            "${label} API surface drift.\n  actual:   ${actual}\n  expected: ${expected}\n"
            "Update docs/api-symbols*.txt in the same change if this is intentional; "
            "see docs/api-stability.md.")
    endif()
endfunction()

file(GLOB headers "${SOURCE_DIR}/include/cadb/*.h")
set(core_symbols "")
foreach(header IN LISTS headers)
    cadb_header_symbols("${header}" symbols)
    if(header MATCHES "pairing\\.h$")
        set(pairing_symbols "${symbols}")
    else()
        list(APPEND core_symbols ${symbols})
    endif()
endforeach()
list(SORT core_symbols)
list(REMOVE_DUPLICATES core_symbols)

cadb_read_manifest("${SOURCE_DIR}/docs/api-symbols.txt" core_manifest)
cadb_read_manifest("${SOURCE_DIR}/docs/api-symbols-pairing.txt" pairing_manifest)
cadb_compare("core headers vs manifest" "${core_symbols}" "${core_manifest}")
cadb_compare("pairing headers vs manifest" "${pairing_symbols}" "${pairing_manifest}")

# Exported-symbol check for shared libraries where nm is reliable.
if(BUILD_SHARED AND (SYSTEM_NAME STREQUAL "Linux" OR SYSTEM_NAME STREQUAL "Darwin"))
    find_program(CADB_NM nm)
    if(CADB_NM)
        function(cadb_check_exported label library)
            set(manifest ${ARGN})
            if(library AND EXISTS "${library}")
                if(SYSTEM_NAME STREQUAL "Darwin")
                    execute_process(COMMAND "${CADB_NM}" -gU "${library}"
                        OUTPUT_VARIABLE nm_out RESULT_VARIABLE nm_rc)
                else()
                    execute_process(COMMAND "${CADB_NM}" -D --defined-only "${library}"
                        OUTPUT_VARIABLE nm_out RESULT_VARIABLE nm_rc)
                endif()
                if(NOT nm_rc EQUAL 0)
                    message(FATAL_ERROR "nm failed on ${library}")
                endif()
                string(REGEX MATCHALL "[ _](cadb_[a-z0-9_]+)\n" matches "${nm_out}\n")
                set(exported "")
                foreach(match IN LISTS matches)
                    string(REGEX MATCH "(cadb_[a-z0-9_]+)" _ "${match}")
                    list(APPEND exported "${CMAKE_MATCH_1}")
                endforeach()
                list(SORT exported)
                list(REMOVE_DUPLICATES exported)
                cadb_compare("${label} exported symbols vs manifest"
                             "${exported}" "${manifest}")
            endif()
        endfunction()
        cadb_check_exported(core "${LIBRARY_FILE}" ${core_manifest})
        cadb_check_exported(pairing "${PAIRING_LIBRARY_FILE}" ${pairing_manifest})
    endif()
endif()

message(STATUS "cadb API surface OK (core ${core_manifest})")
