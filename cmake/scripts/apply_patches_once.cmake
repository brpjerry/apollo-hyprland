# Apply patches to a fetched dependency once.
#
# CPM's PATCHES re-run `patch` whenever ExternalProject re-runs the git update step, which it does on every
# reconfigure. A second application of an already applied patch fails or, with fuzz, applies twice. This script looks
# at the tree instead of trusting a record of earlier runs. It finds the largest k for which the tree is "the first k
# patches applied" (reversing patches k..1 succeeds on a scratch copy of the patched files), then applies the rest.
# A partly applied patch or a different patch set matches no k and fails to apply, which stops the configure; an
# interrupted run, a restored checkout or a leftover stamp can't certify the wrong sources.
# In a git checkout the tree is instead made exactly HEAD plus the patches (see below).
# Run from the source directory as:
#   cmake -DPATCH_FILES="a.patch|b.patch" -P apply_patches_once.cmake
# (package-lock.cmake also passes PATCH_SET, the patch digests, only so that the CPM source cache key changes with
# the patch contents.)
if(NOT DEFINED PATCH_FILES)
    message(FATAL_ERROR "PATCH_FILES is not set")
endif()
find_program(PATCH_EXECUTABLE patch REQUIRED)
string(REPLACE "|" ";" _patches "${PATCH_FILES}")
list(LENGTH _patches _count)
set(_refetch "Delete the source and populate directories under _deps (or the CPM cache entry) so it is fetched again.")

# Files the patches touch: both sides of their file headers, so a file a patch deletes ("+++ /dev/null") is included.
set(_files "")
foreach(_patch IN LISTS _patches)
    file(STRINGS "${_patch}" _targets REGEX "^(--- \"?a/|\\+\\+\\+ \"?b/)")
    foreach(_target IN LISTS _targets)
        # A quoted path (git's core.quotePath) or one with a semicolon (a CMake list separator) would be patched in the
        # scratch tree but never copied back.
        if(_target MATCHES "^(--- |\\+\\+\\+ )\"" OR _target MATCHES ";" OR NOT _target MATCHES "^(--- a/|\\+\\+\\+ b/)")
            message(FATAL_ERROR "Unsupported path in ${_patch}: ${_target}. Regenerate the patch with "
                    "git -c core.quotePath=false, and without semicolons in file names.")
        endif()
        string(REGEX REPLACE "^(--- a/|\\+\\+\\+ b/)([^\t]*).*$" "\\2" _target "${_target}")
        list(APPEND _files "${_target}")
    endforeach()
endforeach()
list(REMOVE_DUPLICATES _files)

string(RANDOM LENGTH 12 _suffix)
set(_scratch "${CMAKE_CURRENT_BINARY_DIR}/.apollo-patch-check-${_suffix}")

# In a git checkout (what CPM fetches) the files the patches touch are made exactly HEAD plus these patches. Reversing
# the patches (below) cannot see a hunk that an edited patch dropped, so the expected files are built from HEAD and
# compared. Only files that differ are written, so an unchanged tree keeps its timestamps and nothing is rebuilt; the
# old contents of a file that is written are kept in <source>-apollo-patch-backup/, in case they were local work.
# Tracked changes in any other file are never touched: the configure stops instead, since they may be local work (or a
# file an edited patch no longer touches at all). Untracked files are left alone (the dependency may generate some).
find_program(GIT_EXECUTABLE git)
set(_git_tree FALSE)
if(GIT_EXECUTABLE)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --show-toplevel
            OUTPUT_VARIABLE _top RESULT_VARIABLE _result OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(_result EQUAL 0)
        file(REAL_PATH "${_top}" _top)
        file(REAL_PATH "${CMAKE_CURRENT_SOURCE_DIR}" _here)
        # Not a checkout of its own (e.g. an unpacked copy inside another repository): use the reverse check.
        if(_top STREQUAL _here)
            set(_git_tree TRUE)
        endif()
    endif()
endif()

if(_git_tree)
    set(_exclusions "")
    foreach(_file IN LISTS _files)
        list(APPEND _exclusions ":(exclude,literal)${_file}")
    endforeach()
    execute_process(COMMAND "${GIT_EXECUTABLE}" diff --name-only --ignore-submodules=all HEAD -- . ${_exclusions}
            OUTPUT_VARIABLE _outside RESULT_VARIABLE _result)
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "git diff failed in ${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    string(STRIP "${_outside}" _outside)
    if(NOT _outside STREQUAL "")
        string(REPLACE "\n" ", " _outside "${_outside}")
        message(FATAL_ERROR "${CMAKE_CURRENT_SOURCE_DIR} has changes outside the files its patches touch (${_outside}): "
                "local work, or a file an earlier version of a patch changed. They were left as they are. Stash or "
                "revert them there (git stash) and configure again. Or: ${_refetch}")
    endif()
    set(_candidates ${_files})

    file(REMOVE_RECURSE "${_scratch}")
    file(MAKE_DIRECTORY "${_scratch}")
    foreach(_file IN LISTS _candidates)
        execute_process(COMMAND "${GIT_EXECUTABLE}" cat-file -e "HEAD:${_file}" RESULT_VARIABLE _result ERROR_QUIET)
        if(_result EQUAL 0)
            get_filename_component(_dir "${_scratch}/${_file}" DIRECTORY)
            file(MAKE_DIRECTORY "${_dir}")
            execute_process(COMMAND "${GIT_EXECUTABLE}" show "HEAD:${_file}"
                    OUTPUT_FILE "${_scratch}/${_file}" RESULT_VARIABLE _result)
            if(NOT _result EQUAL 0)
                message(FATAL_ERROR "git show HEAD:${_file} failed in ${CMAKE_CURRENT_SOURCE_DIR}")
            endif()
        endif()
    endforeach()
    foreach(_patch IN LISTS _patches)
        execute_process(COMMAND "${PATCH_EXECUTABLE}" -p1 --forward --no-backup-if-mismatch --silent -i "${_patch}"
                WORKING_DIRECTORY "${_scratch}" RESULT_VARIABLE _result)
        if(NOT _result EQUAL 0)
            file(REMOVE_RECURSE "${_scratch}")
            message(FATAL_ERROR "${_patch} does not apply to the checked out commit; regenerate it.")
        endif()
    endforeach()

    # A directory of its own for each run, never one that exists: the time alone can repeat (within a second, or a
    # fixed SOURCE_DATE_EPOCH), and an earlier run's backup may be the only copy of some local work.
    string(TIMESTAMP _stamp "%Y%m%d-%H%M%S")
    set(_backup "${CMAKE_CURRENT_SOURCE_DIR}-apollo-patch-backup/${_stamp}-${_suffix}")
    while(EXISTS "${_backup}")
        string(RANDOM LENGTH 12 _again)
        set(_backup "${CMAKE_CURRENT_SOURCE_DIR}-apollo-patch-backup/${_stamp}-${_again}")
    endwhile()
    set(_backed_up 0)
    # Keep a copy of a file about to be replaced, unless it is HEAD's (a fresh checkout).
    function(back_up file)
        # The raw bytes (no clean filter or line-ending conversion), the same bytes the copy below replaces.
        execute_process(COMMAND "${GIT_EXECUTABLE}" hash-object --no-filters -- "${file}" OUTPUT_VARIABLE _have
                OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse -q --verify "HEAD:${file}" OUTPUT_VARIABLE _head
                OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(NOT _have STREQUAL _head)
            if(EXISTS "${_backup}/${file}")
                message(FATAL_ERROR "${_backup}/${file} exists already; not overwriting a backup.")
            endif()
            get_filename_component(_dir "${_backup}/${file}" DIRECTORY)
            file(MAKE_DIRECTORY "${_dir}")
            file(COPY_FILE "${CMAKE_CURRENT_SOURCE_DIR}/${file}" "${_backup}/${file}")
            math(EXPR _count_up "${_backed_up} + 1")
            set(_backed_up ${_count_up} PARENT_SCOPE)
        endif()
    endfunction()
    set(_written 0)
    foreach(_file IN LISTS _candidates)
        set(_expected "${_scratch}/${_file}")
        set(_actual "${CMAKE_CURRENT_SOURCE_DIR}/${_file}")
        if(EXISTS "${_expected}")
            set(_same FALSE)
            if(EXISTS "${_actual}")
                file(SHA256 "${_expected}" _expected_hash)
                file(SHA256 "${_actual}" _actual_hash)
                if(_expected_hash STREQUAL _actual_hash)
                    set(_same TRUE)
                endif()
            endif()
            if(NOT _same)
                if(EXISTS "${_actual}")
                    back_up("${_file}")
                endif()
                file(COPY_FILE "${_expected}" "${_actual}")
                math(EXPR _written "${_written} + 1")
            endif()
        elseif(EXISTS "${_actual}")
            # A patch deletes it.
            back_up("${_file}")
            file(REMOVE "${_actual}")
            math(EXPR _written "${_written} + 1")
        endif()
    endforeach()
    file(REMOVE_RECURSE "${_scratch}")
    file(REMOVE ".apollo-patches-applied")
    if(_written EQUAL 0)
        message(STATUS "Patches already applied")
    else()
        message(STATUS "Patched ${_written} file(s) to HEAD plus ${_count} patch(es)")
        if(_backed_up GREATER 0)
            message(STATUS "Kept the replaced contents of ${_backed_up} file(s) in ${_backup}")
        endif()
    endif()
    return()
endif()

# Whether reversing patches k..1, in that order, succeeds on a copy of the touched files.
function(first_patches_applied k result)
    file(REMOVE_RECURSE "${_scratch}")
    file(MAKE_DIRECTORY "${_scratch}")
    foreach(_file IN LISTS _files)
        if(EXISTS "${_file}")
            get_filename_component(_dir "${_file}" DIRECTORY)
            file(COPY "${_file}" DESTINATION "${_scratch}/${_dir}")
        endif()
    endforeach()
    set(_ok TRUE)
    set(_index ${k})
    while(_ok AND _index GREATER 0)
        math(EXPR _list_index "${_index} - 1")
        list(GET _patches ${_list_index} _patch)
        execute_process(COMMAND "${PATCH_EXECUTABLE}" -p1 -R --forward --no-backup-if-mismatch --silent -i "${_patch}"
                WORKING_DIRECTORY "${_scratch}" RESULT_VARIABLE _result OUTPUT_QUIET ERROR_QUIET)
        if(NOT _result EQUAL 0)
            set(_ok FALSE)
        endif()
        math(EXPR _index "${_index} - 1")
    endwhile()
    file(REMOVE_RECURSE "${_scratch}")
    set(${result} ${_ok} PARENT_SCOPE)
endfunction()

set(_applied 0)
set(_k ${_count})
while(_k GREATER 0)
    first_patches_applied(${_k} _ok)
    if(_ok)
        set(_applied ${_k})
        break()
    endif()
    math(EXPR _k "${_k} - 1")
endwhile()

set(_index ${_applied})
while(_index LESS _count)
    list(GET _patches ${_index} _patch)
    # --forward makes patch refuse, rather than reverse-apply, a patch that looks applied already.
    execute_process(COMMAND "${PATCH_EXECUTABLE}" -p1 --forward --dry-run --silent -i "${_patch}"
            RESULT_VARIABLE _result OUTPUT_QUIET ERROR_QUIET)
    if(_result EQUAL 0)
        execute_process(COMMAND "${PATCH_EXECUTABLE}" -p1 --forward --no-backup-if-mismatch --silent -i "${_patch}"
                RESULT_VARIABLE _result)
    endif()
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "${_patch} is neither applied nor applicable: the source tree is partly patched or was "
                "patched differently. ${_refetch}")
    endif()
    math(EXPR _index "${_index} + 1")
endwhile()

# Earlier versions of this script kept a stamp file; the tree itself is the record now.
file(REMOVE ".apollo-patches-applied")
math(EXPR _new "${_count} - ${_applied}")
if(_new EQUAL 0)
    message(STATUS "Patches already applied")
else()
    message(STATUS "Applied ${_new} patch(es)")
endif()
