// Same-host, versioned checkpoint I/O. The caller owns the buffered file.
#pragma once

#include "history.h"

typedef struct {
    PyObject *file;
    bool reading;
} LiveState;

static inline bool
live_state_invalid(void) {
    PyErr_SetString(PyExc_ValueError, "Invalid live upgrade checkpoint");
    return false;
}

static inline bool
live_state_io(LiveState *s, void *data, size_t size) {
    if (!size) return true;
    if (size > PY_SSIZE_T_MAX) {
        PyErr_SetString(PyExc_OverflowError, "Live upgrade checkpoint record is too large");
        return false;
    }
    if (s->reading) {
        RAII_PyObject(bytes, PyObject_CallMethod(s->file, "read", "n", (Py_ssize_t)size));
        if (!bytes) return false;
        if (!PyBytes_Check(bytes) || (size_t)PyBytes_GET_SIZE(bytes) != size) return live_state_invalid();
        memcpy(data, PyBytes_AS_STRING(bytes), size);
    } else {
        RAII_PyObject(bytes, PyBytes_FromStringAndSize(data, (Py_ssize_t)size));
        if (!bytes) return false;
        RAII_PyObject(written, PyObject_CallMethod(s->file, "write", "O", bytes));
        if (!written) return false;
        size_t n = PyLong_AsSize_t(written);
        if (PyErr_Occurred()) return false;
        if (n != size) {
            PyErr_SetString(PyExc_OSError, "Short write to live upgrade checkpoint");
            return false;
        }
    }
    return true;
}

#define LIVE_FIELD(s, field) live_state_io(s, &(field), sizeof(field))

struct Parser;
bool vt_parser_live_state(struct Parser *, LiveState *);

struct ScreenLiveState;
bool live_state_line(LiveState *, struct ScreenLiveState *, Line *);
bool history_live_state(HistoryBuf *, LiveState *, struct ScreenLiveState *);
bool hyperlink_live_state(HYPERLINK_POOL_HANDLE, LiveState *);
