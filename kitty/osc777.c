/*
 * osc777.c
 * Copyright (C) 2026 Adam DePrince
 *
 * Distributed under terms of the GPL3 license.
 */

#include "screen.h"
#include "control-codes.h"
#include "extension-fields.h"
#include "fonts.h"
#include "base64.h"
#include <inttypes.h>

// Every OSC 777 selector this terminal speaks, with the version of its
// protocol, see docs/capabilities-protocol.rst. A selector handled in
// dispatch_osc() must also be listed here.
static const struct { const char *selector; unsigned version; } extensions[] = {
    {"depth", 1}, {"flow", 1},
    {"ssh-agent", 1},
#ifdef __APPLE__
    {"keyboard-participants", 1},
#endif
    {"a11y", 1}, {"actions", 1}, {"caps", 1}, {"display", 1}, {"font", 1}, {"frame", 1}, {"gesture", 1}, {"haptic", 1}, {"ink", 1}, {"latency", 1}, {"scroll", 1}, {"selection", 1}, {"speech", 1}, {"tablet-pointer", 1},
};

void
screen_keyboard_participants(Screen *self, const char *data, size_t sz) {
    EXTENSION_FIELDS(f);
    const char *op;
    long long id = -1, mode = -1, mouse = -1;
    if (!extension_fields_parse(&f, data, sz) || !extension_frame_header(&f, 1, &op) ||
        !extension_field_int(&f, "mouse", 0, 1, &mouse) || !extension_field_int(&f, "mode", 0, 1, &mode) || !extension_field_int(&f, "id", 0, INT32_MAX, &id)) return;
#ifdef __APPLE__
    const int supported = 1;
    const bool was_enabled = self->keyboard_participant_events;
#else
    const int supported = 0;
#endif
    // The protocol caps the request ID at INT32_MAX and the flags at one digit.
    char reply[sizeof("777;keyboard-participants;v=1:op=cap:id=2147483647:caps=1:mode=1:mouse=1")];
    if (!strcmp(op, "query") && id >= 0) {
        snprintf(reply, sizeof(reply), "777;keyboard-participants;v=1:op=cap:id=%" PRId32 ":caps=%d:mode=%d:mouse=%d", (int32_t)id, supported, !!self->keyboard_participant_events, supported);
    } else if (!strcmp(op, "mode")) {
        if (mode >= 0) self->keyboard_participant_events = supported && mode ? (mouse == 1 ? 3 : 1) : 0;
        snprintf(reply, sizeof(reply), "777;keyboard-participants;v=1:op=mode:mode=%d%s", !!self->keyboard_participant_events, self->keyboard_participant_events & 2 ? ":mouse=1" : "");
    } else return;
    write_escape_code_to_child(self, ESC_OSC, reply);
#ifdef __APPLE__
    if (!was_enabled && self->keyboard_participant_events) {
        write_escape_code_to_child(self, ESC_OSC, "777;keyboard-participants;v=1:op=reset");
        if (self->window_id && glfwCocoaReportKeyboardParticipants) glfwCocoaReportKeyboardParticipants(self->window_id);
    }
#endif
}

// The index is stored in the cell's three-bit reading_direction field.
static const char *const reading_hints[] = {"auto", "right", "left", "down", "up", "end", "absolute", "relative"};

static int
reading_hint_index(const char *value) {
    if (value) for (unsigned i = 0; i < arraysz(reading_hints); i++) if (!strcmp(value, reading_hints[i])) return i;
    return -1;
}

static bool
parse_reading_target(const ExtensionFields *f, ReadingTarget *target) {
    int hint = reading_hint_index(extension_field(f, "next"));
    long long x = 0, y = 0, br = 0;
    if (hint < 0 || !extension_field_int(f, "break", 0, 1, &br)) return false;
    if (hint >= 6) {
        const long long min = hint == 7 ? -(long long)UINT32_MAX : 0;
        if (!extension_int(extension_field(f, "next_x"), min, UINT32_MAX, &x) ||
            !extension_int(extension_field(f, "next_y"), min, UINT32_MAX, &y)) return false;
        // A unit displacement and its direction name share the same wide-glyph stepping rule.
        if (hint == 7) {
            if (!y && (x == 1 || x == -1)) hint = x == 1 ? 1 : 2;
            if (!x && (y == 1 || y == -1)) hint = y == 1 ? 3 : 4;
        }
    } else if (extension_field(f, "next_x") || extension_field(f, "next_y")) return false;
    if (br && (hint == 0 || hint == 5)) return false;
    *target = (ReadingTarget){.kind = hint, .line_break = br, .x = hint >= 6 ? x : 0, .y = hint >= 6 ? y : 0};
    return true;
}

void
screen_flow_protocol(Screen *self, const char *data, size_t size) {
    EXTENSION_FIELDS(f);
    const char *op;
    long long id = -1;
    if (memchr(data, 0, size) || !extension_fields_parse(&f, data, size) ||
        !extension_frame_header(&f, 1, &op) || !extension_field_int(&f, "id", 0, INT32_MAX, &id)) return;
    if (!strcmp(op, "set")) {
        const int a = reading_hint_index(extension_field(&f, "inline")) - 1, b = reading_hint_index(extension_field(&f, "line")) - 1;
        if (a < 0 || a >= 4 || b < 0 || b >= 4 || a / 2 == b / 2) return;
        if (!screen_set_flow(self, (a >= 2 ? FLOW_VERTICAL : 0) | (a & 1) | ((b & 1) << 1))) { PyErr_Print(); return; }
    } else if (!strcmp(op, "reading") || !strcmp(op, "link")) {
        ReadingTarget target;
        if (!parse_reading_target(&f, &target)) return;
        if (!strcmp(op, "reading")) self->reading_target = target;
        else {
            long long x, y;
            if (!extension_int(extension_field(&f, "x"), 0, self->columns - 1, &x) ||
                !extension_int(extension_field(&f, "y"), 0, self->lines - 1, &y)) return;
            CPUCell *c = linebuf_cpu_cells_for_line(self->linebuf, y) + x;
            if (!cell_has_text(c) || (c->is_multicell && (c->x || c->y))) return;
            cell_set_reading_target(c, target);
        }
    } else if (strcmp(op, "query")) return;
    if (id >= 0) {
        const unsigned a = ((self->flow & FLOW_VERTICAL) ? 2 : 0) + (self->flow & 1);
        const unsigned b = ((self->flow & FLOW_VERTICAL) ? 0 : 2) + ((self->flow >> 1) & 1);
        RAII_PyObject(reply, PyUnicode_FromFormat("777;flow;v=1:op=state:id=%lld:inline=%s:line=%s:next=%s",
            id, reading_hints[a + 1], reading_hints[b + 1], reading_hints[self->reading_target.kind]));
        if (reply && self->reading_target.kind >= 6)
            PyUnicode_AppendAndDel(&reply, PyUnicode_FromFormat(":next_x=%lld:next_y=%lld", self->reading_target.x, self->reading_target.y));
        if (reply && self->reading_target.line_break) PyUnicode_AppendAndDel(&reply, PyUnicode_FromString(":break=1"));
        if (reply) write_escape_code_to_child(self, ESC_OSC, PyUnicode_AsUTF8(reply));
        else PyErr_Print();
    }
}

void
screen_depth_protocol(Screen *self, const char *data, size_t sz) {
    EXTENSION_FIELDS(f);
    const char *op;
    long long depth = 0;
    float pixels = 0, phase = 0;
    if (!extension_fields_parse(&f, data, sz) || !extension_frame_header(&f, 1, &op)) return;
    if (!extension_field_int(&f, "d", INT32_MIN, INT32_MAX, &depth)) return;
    if (extension_field(&f, "p") && extension_field(&f, "d")) return;
    const char *keys[] = {"p", "y"};
    float *values[] = {&pixels, &phase};
    for (unsigned i = 0; i < arraysz(keys); i++) {
        const char *value = extension_field(&f, keys[i]);
        if (!value) continue;
        if (!*value || strspn(value, "-0123456789.eE+") != strlen(value)) return;
        char *end;
        const double number = strtod(value, &end);
        if (*end || !isfinite(number) || !isfinite((float)number) || (number != 0. && (float)number == 0.f)) return;
        *values[i] = (float)number;
    }
    if (!strcmp(op, "reset")) {
        self->cursor->sgr.depth = 0;
        self->cursor->sgr.depth_pixels = self->cursor->sgr.phase = 0.f;
    }
    else if (!strcmp(op, "set")) {
        if (extension_field(&f, "d") || extension_field(&f, "p")) {
            self->cursor->sgr.depth = (int32_t)depth;
            self->cursor->sgr.depth_pixels = pixels;
        }
        if (extension_field(&f, "y")) self->cursor->sgr.phase = phase;
    }
}

void
screen_font_protocol(Screen *self, const char *data, size_t sz) {
    if (sz > PY_SSIZE_T_MAX) {
        log_error("Font request exceeds the Python input-size representation");
        return;
    }
    PyObject *module = text_style_module();
    if (!module) { PyErr_Print(); return; }
    RAII_PyObject(result, PyObject_CallMethod(module, "parse", "Iy#i", self->cursor->sgr.text_style, data, (Py_ssize_t)sz, self->cursor->sgr.italic));
    if (!result) { PyErr_Print(); return; }
    unsigned style;
    int italic;
    const char *reply;
    if (!PyArg_ParseTuple(result, "Iis", &style, &italic, &reply)) { PyErr_Print(); return; }
    self->cursor->sgr.text_style = style;
    if (italic >= 0) self->cursor->sgr.italic = italic != 0;
    if (*reply) write_escape_code_to_child(self, ESC_OSC, reply);
}
static int
hex_value(unsigned char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    ch |= 32;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

static PyObject *
annotation_text(const char *encoded, bool multiline) {
    if (!encoded || !*encoded) return PyUnicode_FromString("");
    const size_t size = strlen(encoded);
    if (size > PY_SSIZE_T_MAX) return NULL;
    RAII_ALLOC(char, decoded, malloc(size));
    if (!decoded) return PyErr_NoMemory();
    size_t used = 0;
    for (size_t i = 0; i < size; i++) {
        unsigned char ch = encoded[i];
        if (ch == '%') {
            if (size - i < 3) return NULL;
            const int hi = hex_value(encoded[i + 1]), lo = hex_value(encoded[i + 2]);
            if (hi < 0 || lo < 0) return NULL;
            ch = (unsigned char)((hi << 4) | lo);
            i += 2;
        } else if (ch < ' ' || ch > '~') return NULL;
        decoded[used++] = ch;
    }
    RAII_PyObject(ans, PyUnicode_DecodeUTF8(decoded, (Py_ssize_t)used, "strict"));
    if (!ans) return NULL;
    const int kind = PyUnicode_KIND(ans);
    const void *str = PyUnicode_DATA(ans);
    for (Py_ssize_t i = 0, n = PyUnicode_GET_LENGTH(ans); i < n; i++) {
        const Py_UCS4 ch = PyUnicode_READ(kind, str, i);
        if (ch < ' ' && !(multiline && (ch == '\n' || ch == '\t'))) return NULL;
        if (ch >= 0x7f && ch <= 0x9f) return NULL;
    }
    return Py_NewRef(ans);
}

static void
accessibility_reply(Screen *self, long long id, const char *status) {
    if (id < 0) return;
    RAII_PyObject(response, PyUnicode_FromFormat("777;a11y;v=1:op=ack:id=%lld:status=%s", id, status));
    if (response) {
        const char *reply = PyUnicode_AsUTF8(response);
        if (reply) write_escape_code_to_child(self, ESC_OSC, reply);
    }
    if (PyErr_Occurred()) PyErr_Clear();
}

static void
accessible_text_request(Screen *self, const ExtensionFields *f, const char *op, long long id) {
    RAII_PyObject(response, NULL);
    if (!strcmp(op, "announce")) {
        const char *priority = extension_field(f, "priority");
        if (priority && strcmp(priority, "polite") && strcmp(priority, "assertive")) return;
        RAII_PyObject(text, annotation_text(extension_field(f, "text"), false));
        if (text && PyUnicode_GET_LENGTH(text) && self->callbacks) {
            response = PyObject_CallMethod(self->callbacks, "accessibility_announce", "OO", text,
                priority && !strcmp(priority, "assertive") ? Py_True : Py_False);
        }
    } else {
        long long key, row, column, end_row, end_column;
        if (!extension_int(extension_field(f, "range"), 1, UINT32_MAX, &key)) return;
        if (!strcmp(op, "clear-text")) {
            if (self->callbacks) response = PyObject_CallMethod(self->callbacks, "accessibility_clear_text", "K", (unsigned long long)key);
        } else if (!strcmp(op, "set-text")) {
            const char *role = extension_field(f, "role");
            if (!role || (strcmp(role, "prompt") && strcmp(role, "status") && strcmp(role, "completion") && strcmp(role, "decorative"))) return;
            if (!extension_int(extension_field(f, "row"), 1, INT32_MAX, &row) ||
                !extension_int(extension_field(f, "column"), 1, INT32_MAX, &column) ||
                !extension_int(extension_field(f, "end_row"), 1, INT32_MAX, &end_row) ||
                !extension_int(extension_field(f, "end_column"), 1, INT32_MAX, &end_column)) return;
            RAII_PyObject(label, annotation_text(extension_field(f, "label"), false));
            if (label && self->callbacks) {
                response = PyObject_CallMethod(self->callbacks, "accessibility_set_text", "K(LL)(LL)sO",
                    (unsigned long long)key, row - 1, column - 1, end_row - 1, end_column - 1, role, label);
            }
        }
    }
    if (response && PyUnicode_Check(response)) {
        const char *status = PyUnicode_AsUTF8(response);
        if (status) accessibility_reply(self, id, status);
    }
    if (PyErr_ExceptionMatches(PyExc_MemoryError)) accessibility_reply(self, id, "ENOMEM");
    if (PyErr_Occurred()) PyErr_Clear();
}

void
screen_accessibility_protocol(Screen *self, const char *data, size_t size) {
    EXTENSION_FIELDS(f);
    const char *op;
    long long image, placement, id = -1;
    if (memchr(data, 0, size) || !extension_fields_parse(&f, data, size) || !extension_field_int(&f, "id", 0, INT32_MAX, &id)) return;
    if (!extension_frame_header(&f, 1, &op)) return;
    if (!strcmp(op, "view") || !strcmp(op, "clear-view")) {
        long long view;
        if (!extension_int(extension_field(&f, "view"), 1, UINT32_MAX, &view)) return;
        RAII_PyObject(payload, !strcmp(op, "view") ? annotation_text(extension_field(&f, "data"), false) : Py_NewRef(Py_None));
        RAII_PyObject(ans, payload && self->callbacks ?
            PyObject_CallMethod(self->callbacks, "accessibility_update_view", "LO", view, payload) : NULL);
        const char *status = ans && PyUnicode_Check(ans) ? PyUnicode_AsUTF8(ans) : NULL;
        accessibility_reply(self, id, status ? status : PyErr_ExceptionMatches(PyExc_MemoryError) ? "ENOMEM" : "EINVAL");
        PyErr_Clear();
        return;
    }
    if (!strcmp(op, "set-glyphs")) {
        if (!extension_int(extension_field(&f, "i"), 1, UINT32_MAX, &image) ||
            !extension_int(extension_field(&f, "p"), 1, UINT32_MAX, &placement)) return;
        RAII_PyObject(payload, annotation_text(extension_field(&f, "glyphs"), false));
        const char *status = payload ? grman_set_glyphs(self->grman, image, placement, payload) : "EINVAL";
        if (PyErr_Occurred()) {
            status = PyErr_ExceptionMatches(PyExc_MemoryError) ? "ENOMEM" : "EINVAL";
            PyErr_Clear();
        }
        accessibility_reply(self, id, status);
        return;
    }
    if (strcmp(op, "set-image") && strcmp(op, "clear-image")) {
        accessible_text_request(self, &f, op, id);
        return;
    }
    if (!extension_int(extension_field(&f, "i"), 1, UINT32_MAX, &image) ||
        !extension_int(extension_field(&f, "p"), 1, UINT32_MAX, &placement)) return;

    RAII_PyObject(annotation, NULL);
    if (!strcmp(op, "set-image")) {
        const char *purpose = extension_field(&f, "purpose");
        if (purpose && strcmp(purpose, "essential") && strcmp(purpose, "informative") && strcmp(purpose, "decorative")) return;
        RAII_PyObject(name, annotation_text(extension_field(&f, "name"), false));
        RAII_PyObject(description, name ? annotation_text(extension_field(&f, "description"), true) : NULL);
        RAII_PyObject(details, description ? annotation_text(extension_field(&f, "details"), true) : NULL);
        if (details) annotation = Py_BuildValue("(sOOO)", purpose ? purpose : "", name, description, details);
        if (!annotation) {
            const bool no_memory = PyErr_ExceptionMatches(PyExc_MemoryError);
            PyErr_Clear();
            if (no_memory) accessibility_reply(self, id, "ENOMEM");
            return;
        }
    }

    const bool found = grman_set_image_annotation(self->grman, (uint32_t)image, (uint32_t)placement, annotation);
    accessibility_reply(self, id, found ? "OK" : "ENOENT");
}

void
screen_speech_protocol(Screen *self, const char *data, size_t size) {
    EXTENSION_FIELDS(f);
    const char *op;
    long long id = -1;
    if (memchr(data, 0, size) || !extension_fields_parse(&f, data, size) ||
        !extension_frame_header(&f, 1, &op) || !extension_field_int(&f, "id", 0, INT32_MAX, &id) || !self->callbacks) return;
    // Only the fields defined by the speech protocol are forwarded to the backend.
    static const char *keys[] = {"text", "style", "voice", "language", "rate", "pitch", "pitch_range",
                                 "volume", "punctuation", "split_caps", "name", "duration", "queued", "interrupt"};
    RAII_PyObject(fields, PyDict_New());
    if (!fields) { PyErr_Clear(); return; }
    for (size_t i = 0; i < arraysz(keys); i++) {
        const char *value = extension_field(&f, keys[i]);
        if (!value) continue;
        RAII_PyObject(decoded, annotation_text(value, i == 0));
        if (!decoded || PyDict_SetItemString(fields, keys[i], decoded) < 0) {
            PyErr_Clear();
            return;
        }
    }
    RAII_PyObject(answer, PyObject_CallMethod(self->callbacks, "speech_command", "sO", op, fields));
    if (id >= 0 && answer && PyUnicode_Check(answer)) {
        const char *reply = PyUnicode_AsUTF8(answer);
        if (reply) {
            const bool capability = strncmp(reply, "op=cap:", 7) == 0;
            RAII_PyObject(response, PyUnicode_FromFormat("777;speech;v=1:op=%s:id=%lld:%s",
                capability ? "cap" : "ack", id, reply + (capability ? 7 : 0)));
            if (response) {
                const char *text = PyUnicode_AsUTF8(response);
                if (text) write_escape_code_to_child(self, ESC_OSC, text);
            }
        }
    }
    if (PyErr_Occurred()) PyErr_Clear();
}

void
screen_selection_protocol(Screen *self, const char *data, size_t size) {
    EXTENSION_FIELDS(f);
    const char *op;
    if (memchr(data, 0, size) || !extension_fields_parse(&f, data, size) ||
        !extension_frame_header(&f, 1, &op)) return;
    if (!strcmp(op, "mode")) {
        long long cut = (self->selection_actions & SELECTION_ACTION_CUT) != 0;
        long long select_all = (self->selection_actions & SELECTION_ACTION_SELECT_ALL) != 0;
        if (!extension_field_int(&f, "cut", 0, 1, &cut) ||
            !extension_field_int(&f, "select-all", 0, 1, &select_all)) return;
        self->selection_actions = (cut ? SELECTION_ACTION_CUT : 0) | (select_all ? SELECTION_ACTION_SELECT_ALL : 0);
        char reply[sizeof("777;selection;v=1:op=mode:cut=1:select-all=1")];
        snprintf(reply, sizeof(reply), "777;selection;v=1:op=mode:cut=%d:select-all=%d", (int)cut, (int)select_all);
        write_escape_code_to_child(self, ESC_OSC, reply);
        return;
    }
    if (self->linebuf != self->alt_linebuf) return;
    if (!strcmp(op, "clear")) {
        Py_CLEAR(self->application_selection);
    } else if (!strcmp(op, "set")) {
        const char *encoded = extension_field(&f, "text");
        if (!encoded || !*encoded) return;
        size_t len = strlen(encoded), decoded = required_buffer_size_for_base64_decode(len);
        if (decoded > PY_SSIZE_T_MAX) {
            log_error("Application selection exceeds the Python input-size representation");
            return;
        }
        RAII_ALLOC(uint8_t, bytes, malloc(decoded));
        if (!bytes) {
            log_error("Could not allocate application selection");
            return;
        }
        if (!base64_decode8_strict((const uint8_t *)encoded, len, bytes, &decoded)) return;
        RAII_PyObject(text, PyUnicode_DecodeUTF8((const char *)bytes, (Py_ssize_t)decoded, "strict"));
        if (text && PyUnicode_GET_LENGTH(text)) screen_set_application_selection(self, text);
        else if (PyErr_ExceptionMatches(PyExc_MemoryError)) PyErr_Print();
        else PyErr_Clear();
    } else if (!strcmp(op, "screen")) {
        long long x, y, end_x, end_y;
        if (!extension_int(extension_field(&f, "x"), 1, self->columns, &x) ||
            !extension_int(extension_field(&f, "y"), 1, self->lines, &y) ||
            !extension_int(extension_field(&f, "end_x"), 1, self->columns, &end_x) ||
            !extension_int(extension_field(&f, "end_y"), 1, self->lines, &end_y)) return;
        const bool forward = y < end_y || (y == end_y && x <= end_x);
        screen_start_selection(self, x - 1, y - 1, forward, false, EXTEND_CELL);
        screen_update_selection(self, end_x - 1, end_y - 1, !forward, (SelectionUpdate){.ended = true});
    }
}

static void
send_action_event(Screen *self, const char *selector, const char *name) {
    const unsigned long long timestamp = (unsigned long long)(MAX(0, monotonic()) / MONOTONIC_T_1e6);
    // The names are protocol literals and a signed 64-bit nanosecond clock has at most 13 decimal digits in milliseconds.
    char event[sizeof("777;selection;v=1:op=event:action=find-selection:t=9223372036854")];
    int n = snprintf(event, sizeof(event), "777;%s;v=1:op=event:action=%s:t=%llu", selector, name, timestamp);
    if (n < 0 || (size_t)n >= sizeof(event)) log_error("Unable to format application action event");
    else write_escape_code_to_child(self, ESC_OSC, event);
}

bool
screen_send_selection_action(Screen *self, SelectionAction action) {
    if (!(self->selection_actions & action)) return false;
    send_action_event(self, "selection", action == SELECTION_ACTION_CUT ? "cut" : "select-all");
    return true;
}

static const char *const application_action_names[] = {
    "find", "find-next", "find-previous", "find-selection", "find-replace",
    "undo", "redo", "open", "save", "save-as", "print",
};
static_assert(arraysz(application_action_names) <= 32, "Application action flags fit in uint32_t");

void
screen_application_action_protocol(Screen *self, const char *data, size_t size) {
    EXTENSION_FIELDS(f);
    const char *op;
    if (memchr(data, 0, size) || !extension_fields_parse(&f, data, size) ||
        !extension_frame_header(&f, 1, &op) || strcmp(op, "mode")) return;
    uint32_t mode = self->application_actions;
    for (size_t i = 0; i < arraysz(application_action_names); i++) {
        const uint32_t bit = UINT32_C(1) << i;
        long long value = (mode & bit) != 0;
        if (!extension_field_int(&f, application_action_names[i], 0, 1, &value)) return;
        mode = value ? mode | bit : mode & ~bit;
    }
    self->application_actions = mode;
    RAII_PyObject(reply, PyUnicode_FromString("777;actions;v=1:op=mode"));
    for (size_t i = 0; reply && i < arraysz(application_action_names); i++) {
        PyUnicode_AppendAndDel(&reply, PyUnicode_FromFormat(":%s=%d", application_action_names[i], (int)((mode >> i) & 1u)));
    }
    const char *text = reply ? PyUnicode_AsUTF8(reply) : NULL;
    if (text) write_escape_code_to_child(self, ESC_OSC, text);
    else PyErr_Print();
}

bool
screen_application_action(Screen *self, const char *name, bool perform) {
    if (!self || !self->application_actions) return false;
    for (size_t i = 0; i < arraysz(application_action_names); i++) {
        if ((self->application_actions & (UINT32_C(1) << i)) && !strcmp(name, application_action_names[i])) {
            if (perform) send_action_event(self, "actions", application_action_names[i]);
            return true;
        }
    }
    return false;
}

// The graphics protocol transmission media (the t key) and pixel formats (the
// f key) this terminal accepts. A branch that adds one adds it here too.
static const char *const media[] = {"d", "f", "t", "s",
#ifdef __APPLE__
    "g",
#endif
};
// The extensions of SGR this terminal understands: the gamut id of
// docs/wide-gamut-protocol.rst, the brightness of docs/hdr-protocol.rst, the
// cell background alpha of docs/cell-alpha-protocol.rst and the 16 bit colors
// of docs/deep-color-protocol.rst. A branch that adds one adds it here too.
static const char *const sgr_extensions[] = {"alpha", "deep", "gamut", "hdr"};
static const char *const formats[] = {"8", "16", "24", "32", "64", "100", "200", "201", "301", "302", "304", "308", "316", "401", "402", "404", "408", "516", "632", "664"};

static bool
append_list(PyObject **reply, const char *key, const char *const *items, size_t count) {
    PyUnicode_AppendAndDel(reply, PyUnicode_FromFormat(":%s=", key));
    if (!*reply) return false;
    for (size_t i = 0; i < count; i++) {
        PyUnicode_AppendAndDel(reply, PyUnicode_FromFormat("%s%s", i ? "," : "", items[i]));
        if (!*reply) return false;
    }
    return true;
}

// Turns off every extension mode of the window, as if each selector had been
// sent mode=0, with the cancels that sends. It runs on the caps reset request
// and at every shell prompt, so it must cost nothing when the modes are off.
// An extension that has a mode adds its lines here.
void
screen_reset_extension_modes(Screen *self) {
    Py_CLEAR(self->application_selection);
    self->selection_actions = 0;
    self->application_actions = 0;
    self->cursor->sgr.depth = 0;
    self->cursor->sgr.depth_pixels = 0;
    self->cursor->sgr.phase = 0;
    self->reading_target = (ReadingTarget){0};
    if (!screen_set_flow(self, self->default_flow)) PyErr_Print();
    // tablet-pointer
    screen_pointer_cancel(self, 0);
    self->pointer.mode = 0;
    // gesture
    screen_gesture_cancel(self);
    self->gesture.mode = 0;
    // scroll
    self->scroll_reports = 0;
    // frame
    self->frame_feedback.on = false;
    self->frame_feedback.pending = false;
    self->frame_feedback.seq = 0;
    // latency
    self->low_latency = false;
    // display
    self->display_events = false;
    self->keyboard_participant_events = false;
    // ink
    screen_ink_off(self);
}

// A frame from the program, see docs/extension-framing.rst for what is rejected
void
screen_caps_query(Screen *self, const char *data, size_t sz) {
    EXTENSION_FIELDS(f);
    const char *op;
    long long id = -1;
    if (!extension_fields_parse(&f, data, sz) || !extension_frame_header(&f, 1, &op)) return;
    if (!extension_field_int(&f, "id", 0, INT32_MAX, &id)) return;
    if (!strcmp(op, "reset")) {
        screen_reset_extension_modes(self);
        return;
    }
    if (strcmp(op, "query") || id < 0) return;
    // caps: the listing 1, the reset request 2
    RAII_PyObject(reply, PyUnicode_FromFormat("777;caps;v=1:op=cap:id=%lld:caps=3:ext=", id));
    for (size_t i = 0; reply && i < arraysz(extensions); i++)
        PyUnicode_AppendAndDel(&reply, PyUnicode_FromFormat("%s%s.%u", i ? "," : "", extensions[i].selector, extensions[i].version));
    if (reply && append_list(&reply, "sgr", sgr_extensions, arraysz(sgr_extensions)) && append_list(&reply, "media", media, arraysz(media)) && append_list(&reply, "format", formats, arraysz(formats))) {
        const char *data = PyUnicode_AsUTF8(reply);
        if (data) write_escape_code_to_child(self, ESC_OSC, data);
    }
    if (PyErr_Occurred()) PyErr_Print();
}
