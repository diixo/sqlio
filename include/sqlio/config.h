#ifndef SQLIO_CONFIG_H
#define SQLIO_CONFIG_H

// Language version of the current translation unit. MSVC reports it in
// _MSVC_LANG; __cplusplus is only correct there with /Zc:__cplusplus.
#if defined(_MSVC_LANG)
#define SQLIO_CPLUSPLUS _MSVC_LANG
#elif defined(__cplusplus)
#define SQLIO_CPLUSPLUS __cplusplus
#endif

#if defined(SQLIO_BUILDING)
// Strict C++17 guard for first-party code (CON-01). The build defines
// SQLIO_BUILDING for every first-party target, so compiling the engine,
// its bindings or its tests in C++20 or later mode fails here instead of
// silently allowing newer features.
#if !defined(SQLIO_CPLUSPLUS) || SQLIO_CPLUSPLUS != 201703L
#error "sqlio must be compiled as ISO C++17 exactly (see docs/requirements.md CON-01)"
#endif
#elif defined(SQLIO_CPLUSPLUS) && SQLIO_CPLUSPLUS < 201703L
// Applications may use C++17 or newer to include the public C++ headers.
#error "the sqlio C++ headers require C++17 or newer"
#endif

#endif  // SQLIO_CONFIG_H
