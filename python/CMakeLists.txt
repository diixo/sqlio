# The native module of the Python package sqlio (roadmap M5-1; ADR-0004):
# C++17 against the CPython limited API (Py_LIMITED_API 3.11, one abi3
# module for Python 3.11+), calling only the engine's public C ABI, with the
# engine linked in statically. Built by scikit-build-core (pyproject.toml).
if(CMAKE_VERSION VERSION_LESS 3.26)
  message(FATAL_ERROR "SQLIO_BUILD_PYTHON needs CMake 3.26 or newer (FindPython's SABIModule); "
                      "pip install fetches one through scikit-build-core")
endif()
find_package(Python 3.11 REQUIRED COMPONENTS Interpreter Development.SABIModule)

Python_add_library(_sqlio MODULE USE_SABI 3.11 WITH_SOABI src/module.cpp)
target_link_libraries(_sqlio PRIVATE sqlio::sqlio)
target_include_directories(_sqlio PRIVATE "${PROJECT_SOURCE_DIR}/include")
if(SQLIO_TEST_POINTS)
  # Test builds only (roadmap M5-7): _test_fail_syncs registers a handler at
  # an engine test point, the one call outside the C ABI. Wheels have none.
  target_include_directories(_sqlio PRIVATE "${PROJECT_SOURCE_DIR}/src")
endif()
sqlio_configure_target(_sqlio)  # the project's warnings (errors only with SQLIO_WARNINGS_AS_ERRORS)

install(TARGETS _sqlio LIBRARY DESTINATION sqlio RUNTIME DESTINATION sqlio)
