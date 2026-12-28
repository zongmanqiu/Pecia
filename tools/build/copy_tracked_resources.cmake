# Synchronize a built-in resource tree while preserving unrelated user files.
# A manifest records files copied by previous invocations. Only those tracked
# files may be removed when they disappear from SOURCE_DIR.
#
# cmake -DSOURCE_DIR=... -DDEST_DIR=... -DMANIFEST_NAME=.pecia_lang_files.txt \
#       -P copy_tracked_resources.cmake

if(NOT DEFINED SOURCE_DIR OR NOT DEFINED DEST_DIR)
    message(FATAL_ERROR "SOURCE_DIR and DEST_DIR are required")
endif()
if(NOT DEFINED MANIFEST_NAME OR MANIFEST_NAME STREQUAL "")
    message(FATAL_ERROR "MANIFEST_NAME is required")
endif()
if(NOT IS_DIRECTORY "${SOURCE_DIR}")
    message(FATAL_ERROR "Resource source directory not found: ${SOURCE_DIR}")
endif()

set(_manifest "${DEST_DIR}/${MANIFEST_NAME}")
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
    get_filename_component(_dst_dir "${DEST_DIR}/${_rel}" DIRECTORY)
    file(MAKE_DIRECTORY "${_dst_dir}")
    if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.21")
        file(COPY_FILE "${_src}" "${DEST_DIR}/${_rel}" ONLY_IF_DIFFERENT
             RESULT _copy_result)
        if(NOT _copy_result EQUAL 0)
            message(FATAL_ERROR "Failed to copy resource: ${_rel}: ${_copy_result}")
        endif()
    else()
        execute_process(
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_src}" "${DEST_DIR}/${_rel}"
            RESULT_VARIABLE _copy_result)
        if(NOT _copy_result EQUAL 0)
            message(FATAL_ERROR "Failed to copy resource: ${_rel}")
        endif()
    endif()
    if(NOT EXISTS "${DEST_DIR}/${_rel}")
        message(FATAL_ERROR "Failed to copy resource: ${_rel}")
    endif()
endforeach()

# See copy_builtin_scripts.cmake: Windows resource names are case-insensitive.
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
    # V-54: atomic manifest replace (same rationale as copy_builtin_scripts).
    set(_manifest_tmp "${_manifest}.tmp")
    file(WRITE "${_manifest_tmp}" "${_manifest_text}\n")
    file(RENAME "${_manifest_tmp}" "${_manifest}")
else()
    file(REMOVE "${_manifest}")
endif()
