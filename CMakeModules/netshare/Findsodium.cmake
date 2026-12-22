# Override for GameNetworkingSockets' cmake/Findsodium.cmake (put this dir first in CMAKE_MODULE_PATH).
# GNS's version detects the target arch with a chain of #error lines; clang-cl reports *all* #errors, so its regex
# picks "unknown" and configure fails. Here: plain lookup of a static libsodium built with /MD.
# Inputs: sodium_INCLUDE_DIR, sodium_LIBRARY_RELEASE (or sodium_DIR with include/ and lib/).
find_path(sodium_INCLUDE_DIR sodium.h HINTS ${sodium_DIR} PATH_SUFFIXES include)
find_library(sodium_LIBRARY_RELEASE NAMES libsodium sodium HINTS ${sodium_DIR} PATH_SUFFIXES lib)
if(sodium_INCLUDE_DIR AND EXISTS "${sodium_INCLUDE_DIR}/sodium/version.h")
  file(STRINGS "${sodium_INCLUDE_DIR}/sodium/version.h" _sv REGEX "define SODIUM_VERSION_STRING")
  string(REGEX REPLACE ".*\"([^\"]+)\".*" "\\1" sodium_VERSION_STRING "${_sv}")
endif()
include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(sodium REQUIRED_VARS sodium_LIBRARY_RELEASE sodium_INCLUDE_DIR
  VERSION_VAR sodium_VERSION_STRING)
if(sodium_FOUND AND NOT TARGET sodium)
  add_library(sodium STATIC IMPORTED)
  set_target_properties(sodium PROPERTIES
    IMPORTED_LOCATION "${sodium_LIBRARY_RELEASE}"
    INTERFACE_INCLUDE_DIRECTORIES "${sodium_INCLUDE_DIR}"
    INTERFACE_COMPILE_DEFINITIONS SODIUM_STATIC
    IMPORTED_LINK_INTERFACE_LANGUAGES C)
endif()
