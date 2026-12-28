# Copy Pecia's built-in Lua resources without deleting unrelated user files
# in the destination script directory. A manifest records exactly the files
# copied by previous builds so renamed/deleted upstream files are removed.
#
# Invoked by the pecia_copy_scripts custom target:
#   cmake -DSOURCE_DIR=... -DDEST_DIR=... -P copy_builtin_scripts.cmake

if(NOT DEFINED SOURCE_DIR OR NOT DEFINED DEST_DIR)
    message(FATAL_ERROR "SOURCE_DIR and DEST_DIR are required")
endif()
if(NOT IS_DIRECTORY "${SOURCE_DIR}")
    message(FATAL_ERROR "Built-in script source directory not found: ${SOURCE_DIR}")
endif()

set(_manifest "${DEST_DIR}/.pecia_builtin_files.txt")
set(_old_files "")
if(EXISTS "${_manifest}")
    file(STRINGS "${_manifest}" _old_files)
endif()

file(GLOB_RECURSE _source_files LIST_DIRECTORIES false "${SOURCE_DIR}/*")
set(_new_files "")
foreach(_src IN LISTS _source_files)
    file(RELATIVE_PATH _rel "${SOURCE_DIR}" "${_src}")
    file(TO_CMAKE_PATH "${_rel}" _rel)
    list(APPEND _new_files "${_rel}")
    get_filename_component(_dst "${DEST_DIR}/${_rel}" DIRECTORY)
    file(MAKE_DIRECTORY "${_dst}")
    if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.21")
        file(COPY_FILE "${_src}" "${DEST_DIR}/${_rel}" ONLY_IF_DIFFERENT
             RESULT _copy_result)
        if(NOT _copy_result EQUAL 0)
            message(FATAL_ERROR "Failed to copy built-in script: ${_rel}: ${_copy_result}")
        endif()
    else()
        execute_process(
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_src}" "${DEST_DIR}/${_rel}"
            RESULT_VARIABLE _copy_result)
        if(NOT _copy_result EQUAL 0)
            message(FATAL_ERROR "Failed to copy built-in script: ${_rel}")
        endif()
    endif()
    if(NOT EXISTS "${DEST_DIR}/${_rel}")
        message(FATAL_ERROR "Failed to copy built-in script: ${_rel}")
    endif()
endforeach()

# Windows paths are case-insensitive. Compare folded keys so renaming
# Foo.lua -> foo.lua does not remove the just-copied destination. Keep the
# original old spelling for the actual delete of genuinely stale entries.
set(_new_keys "")
foreach(_new IN LISTS _new_files)
    string(TOLOWER "${_new}" _new_key)
    list(APPEND _new_keys "${_new_key}")
endforeach()
foreach(_old IN LISTS _old_files)
    if(_old STREQUAL "")
        continue()
    endif()
    string(TOLOWER "${_old}" _old_key)
    list(FIND _new_keys "${_old_key}" _old_index)
    if(_old_index EQUAL -1)
        file(REMOVE "${DEST_DIR}/${_old}")
    endif()
endforeach()

if(_new_files)
    list(SORT _new_files)
    string(REPLACE ";" "\n" _manifest_text "${_new_files}")
    # V-54: write to a temp file then rename so a crash/power loss cannot
    # leave a truncated manifest (which would later orphan upstream-deleted
    # files that are no longer listed in it).
    set(_manifest_tmp "${_manifest}.tmp")
    file(WRITE "${_manifest_tmp}" "${_manifest_text}\n")
    file(RENAME "${_manifest_tmp}" "${_manifest}")
else()
    file(REMOVE "${_manifest}")
endif()
