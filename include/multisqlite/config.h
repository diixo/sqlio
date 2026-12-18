#ifndef MULTISQLITE_CONFIG_H
#define MULTISQLITE_CONFIG_H

// Language version of the current translation unit. MSVC reports it in
// _MSVC_LANG; __cplusplus is only correct there with /Zc:__cplusplus.
#if defined(_MSVC_LANG)
#define MULTISQLITE_CPLUSPLUS _MSVC_LANG
#elif defined(__cplusplus)
#define MULTISQLITE_CPLUSPLUS __cplusplus
#endif

#if defined(MULTISQLITE_BUILDING)
// Strict C++17 guard for first-party code (CON-01). The build defines
// MULTISQLITE_BUILDING for every first-party target, so compiling the engine,
// its bindings or its tests in C++20 or later mode fails here instead of
// silently allowing newer features.
#if !defined(MULTISQLITE_CPLUSPLUS) || MULTISQLITE_CPLUSPLUS != 201703L
#error "multisqlite must be compiled as ISO C++17 exactly (see docs/requirements.md CON-01)"
#endif
#elif defined(MULTISQLITE_CPLUSPLUS) && MULTISQLITE_CPLUSPLUS < 201703L
// Applications may use C++17 or newer to include the public C++ headers.
#error "the multisqlite C++ headers require C++17 or newer"
#endif

#endif  // MULTISQLITE_CONFIG_H
