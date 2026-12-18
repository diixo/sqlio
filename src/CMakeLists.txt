add_library(multisqlite
  core/version.cpp)
add_library(multisqlite::multisqlite ALIAS multisqlite)

target_include_directories(multisqlite PUBLIC
  "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>")

target_compile_definitions(multisqlite PRIVATE
  MULTISQLITE_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
  MULTISQLITE_VERSION_MINOR=${PROJECT_VERSION_MINOR}
  MULTISQLITE_VERSION_PATCH=${PROJECT_VERSION_PATCH}
  MULTISQLITE_VERSION_STRING="${PROJECT_VERSION}")

multisqlite_configure_target(multisqlite)
