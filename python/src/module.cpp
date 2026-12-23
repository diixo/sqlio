// The native module sqlio._sqlio (roadmap M5-1; ADR-0004): CPython's limited
// API (3.11) over the engine's public C ABI only. M5-1 gives the engine's
// version; connections and statements come with M5-2.

// Python.h first, as CPython asks (it may set feature macros).
#include <Python.h>

#include "sqlio/sqlio.h"

namespace {

PyObject* libversion(PyObject* /*module*/, PyObject* /*unused*/) {
  return PyUnicode_FromString(sqlio_libversion());
}

PyObject* sourceid(PyObject* /*module*/, PyObject* /*unused*/) {
  return PyUnicode_FromString(sqlio_sourceid());
}

PyMethodDef kMethods[] = {
    {"libversion", libversion, METH_NOARGS, "The engine's version, as sqlio_libversion()."},
    {"sourceid", sourceid, METH_NOARGS, "The engine's source id, as sqlio_sourceid()."},
    {nullptr, nullptr, 0, nullptr},
};

PyModuleDef kModule = {
    PyModuleDef_HEAD_INIT,
    "_sqlio",
    "The native part of sqlio: the engine's C ABI for the Python layer.",
    0,
    kMethods,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

}  // namespace

PyMODINIT_FUNC PyInit__sqlio(void) { return PyModuleDef_Init(&kModule); }
