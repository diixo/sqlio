# Compiler settings applied to first-party targets only, so that third-party
# code (GoogleTest) is not forced through our warning level.

function(multisqlite_configure_target target)
  target_compile_features(${target} PUBLIC cxx_std_17)
  set_target_properties(${target} PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF)
  # Turns on the exact-C++17 guard in multisqlite/config.h.
  target_compile_definitions(${target} PRIVATE MULTISQLITE_BUILDING)

  if(MSVC)
    # /Zc:__cplusplus makes __cplusplus report the real standard.
    target_compile_options(${target} PRIVATE
      /W4 /permissive- /Zc:__cplusplus /utf-8)
    if(MULTISQLITE_WARNINGS_AS_ERRORS)
      target_compile_options(${target} PRIVATE /WX)
    endif()
  else()
    target_compile_options(${target} PRIVATE
      -Wall -Wextra -Wpedantic)
    if(MULTISQLITE_WARNINGS_AS_ERRORS)
      target_compile_options(${target} PRIVATE -Werror)
    endif()
  endif()
endfunction()
