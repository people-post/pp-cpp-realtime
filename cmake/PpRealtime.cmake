# pp-cpp-realtime: live (the media session calls and broadcast share) and calls, on pp-cpp-core, pp-cpp-media, the mesh
# and Amp.
#
# An app adds this repo's cmake/ to its module path after pp-cpp-core's, includes this file, and calls
# pp_realtime_add_modules(<names>): each named module with the module below it. This repo's own root does the same for
# its CI.
include_guard(GLOBAL)
get_filename_component(PP_REALTIME_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# What each module builds on, pp-cpp-core's capabilities included (core's net builds on its payment, so a module on net
# has payment too); scripts/check/check_module_edges.py holds the includes to it.
set(PP_CAPABILITY_BELOW_live base people payment net)
set(PP_CAPABILITY_BELOW_calls base people payment net live)
# The order their targets need the ones below them defined first. Both use pp-cpp-media (cmake/PpCppMedia.cmake).
set(PP_REALTIME_MODULES live calls)

include(PpRealtimeModule)

# The named modules and those below them, each added once.
function(pp_realtime_add_modules)
  set(_pp_want "")
  foreach(_pp_m IN LISTS ARGN)
    if(NOT _pp_m IN_LIST PP_REALTIME_MODULES)
      message(FATAL_ERROR "pp_realtime_add_modules: no module '${_pp_m}' (modules: ${PP_REALTIME_MODULES})")
    endif()
    list(APPEND _pp_want ${_pp_m} ${PP_CAPABILITY_BELOW_${_pp_m}})
  endforeach()
  if(_pp_want)
    include(PpCppMedia) # the engine and devices, or its types alone in a headless build
  endif()
  get_property(_pp_added GLOBAL PROPERTY PP_REALTIME_ADDED)
  # A library that still builds its own copy of live or calls (from before they moved here) defines these targets too:
  # the two copies cannot share one build.
  foreach(_pp_m IN LISTS PP_REALTIME_MODULES)
    if(_pp_m IN_LIST _pp_want AND NOT _pp_m IN_LIST _pp_added AND (TARGET pp_${_pp_m} OR TARGET pp_${_pp_m}_types))
      message(FATAL_ERROR "pp-cpp-realtime: ${_pp_m} is already built here (by a library that still has its own copy): "
                          "take it from one of them")
    endif()
  endforeach()
  foreach(_pp_m IN LISTS PP_REALTIME_MODULES)
    if(_pp_m IN_LIST _pp_want AND NOT _pp_m IN_LIST _pp_added)
      add_subdirectory("${PP_REALTIME_ROOT}/modules/${_pp_m}" "${CMAKE_CURRENT_BINARY_DIR}/realtime/${_pp_m}")
      set_property(GLOBAL APPEND PROPERTY PP_REALTIME_ADDED ${_pp_m})
      _pp_realtime_check_link_names("${PP_REALTIME_ROOT}/modules/${_pp_m}" ${_pp_m})
    endif()
  endforeach()
endfunction()

# Every pp_* name a target of a module links must be a target when the module is added: a module is added after those
# below it, so a name from a module that is not below it is no target in a build of the module alone
# (scripts/check/check_module_floors.sh configures each so), and fails here instead of reaching a consumer's linker as
# -l<name>.
function(_pp_realtime_check_link_names dir module)
  get_property(_pp_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
  foreach(_pp_t IN LISTS _pp_targets)
    set(_pp_libs "")
    foreach(_pp_prop LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
      get_target_property(_pp_l ${_pp_t} ${_pp_prop})
      if(_pp_l)
        list(APPEND _pp_libs ${_pp_l})
      endif()
    endforeach()
    foreach(_pp_item IN LISTS _pp_libs)
      # A name alone, or inside a generator expression ($<LINK_ONLY:pp_x>, $<$<...>:pp_x,pp_y>).
      string(REGEX MATCHALL "(^|[:,])pp_[A-Za-z0-9_]+" _pp_names "${_pp_item}")
      foreach(_pp_n IN LISTS _pp_names)
        string(REGEX REPLACE "^[:,]" "" _pp_n "${_pp_n}")
        if(NOT TARGET ${_pp_n})
          message(FATAL_ERROR "${module}: ${_pp_t} links ${_pp_n}, which is no target here: a module links only what is "
                              "below it (cmake/PpRealtime.cmake, PP_CAPABILITY_BELOW_${module})")
        endif()
      endforeach()
    endforeach()
  endforeach()
  get_property(_pp_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
  foreach(_pp_d IN LISTS _pp_subdirs)
    _pp_realtime_check_link_names("${_pp_d}" ${module})
  endforeach()
endfunction()
