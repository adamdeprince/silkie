/*
 * Copyright (C) 2016 Kovid Goyal <kovid at kovidgoyal.net>
 *
 * Distributed under terms of the GPL3 license.
 */

#include "native_ui.h"
#include "state.h"
#include "cleanup.h"
#include "monotonic.h"
#include "dnd.h"
#include "charsets.h"
#include "control-codes.h"
#include <structmember.h>
#include "glfw-wrapper.h"
#include "monitor_info.h"
#ifdef __APPLE__
#include "cocoa_window.h"
#include "keys.h"
#undef debug
#else
#include "freetype_render_ui_text.h"
#endif

static bool glfw_is_loaded = false;
#define debug debug_rendering

typedef struct mouse_cursor {
    GLFWcursor *glfw;
    bool initialized, is_custom;
} mouse_cursor;

static mouse_cursor cursors[GLFW_INVALID_CURSOR + 1] = {0};

static void
apply_swap_interval(int val) {
    (void)val;
#ifndef __APPLE__
    if (val < 0) val = OPT(sync_to_monitor) && !global_state.is_wayland ? 1 : 0;
    glfwSwapInterval(val);
#endif
}

void
get_platform_dependent_config_values(void *glfw_window) {
    if (OPT(click_interval) < 0) OPT(click_interval) = glfwGetDoubleClickInterval(glfw_window);
    if (OPT(cursor_blink_interval) < 0) {
        OPT(cursor_blink_interval) = ms_to_monotonic_t(500ll);
#ifdef __APPLE__
        monotonic_t cbi = cocoa_cursor_blink_interval();
        if (cbi >= 0) OPT(cursor_blink_interval) = cbi / 2;
#endif
    }
}

static const char *
appearance_name(GLFWColorScheme appearance) {
    switch (appearance) {
        case GLFW_COLOR_SCHEME_DARK: return "dark";
        case GLFW_COLOR_SCHEME_LIGHT: return "light";
        default: return "no_preference";
    }
}

static GLFWColorScheme fallback_appearance;
static unsigned fallback_accessibility;
static char *preferred_languages;

const char *
desktop_preferred_languages(void) {
    return preferred_languages ? preferred_languages : "und";
}

static GLFWColorScheme
desktop_appearance(GLFWColorScheme appearance) {
    return appearance != GLFW_COLOR_SCHEME_NO_PREFERENCE ? appearance : fallback_appearance;
}

static const char *
resolve_eink_color_scheme(unsigned mode, const char *appearance) {
    if (mode == EINK_SCHEME_DARK ||
        (mode == EINK_SCHEME_FOLLOW_OS && strcmp(appearance, "dark") == 0) ||
        (mode == EINK_SCHEME_INVERT_OS && strcmp(appearance, "light") == 0)) return "dark";
    return "light";
}

static PyObject *
eink_color_scheme_for_appearance(PyObject *self UNUSED, PyObject *args) {
    const char *mode, *appearance;
    if (!PyArg_ParseTuple(args, "ss", &mode, &appearance)) return NULL;
    return PyUnicode_FromString(resolve_eink_color_scheme(parse_eink_scheme(mode), appearance));
}

static void
on_system_color_scheme_change(GLFWColorScheme appearance, bool is_initial_value) {
    const char *which = appearance_name(desktop_appearance(appearance));
    debug("system color-scheme changed to: %s is_initial_value: %d\n", which, is_initial_value);
    // Desktop changes can be reported immediately with the last known monitor information.
    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        OSWindow *w = global_state.os_windows + i;
        if (!w->display_info.appearance || w->display_info.appearance == which) continue;
        w->display_info.appearance = which;
        if (w->display_info.eink & EINK_REFRESH) w->display_info.eink_scheme = resolve_eink_color_scheme(OPT(eink_color_scheme), which);
        report_display_change(w);
    }
    call_boss(on_system_color_scheme_change, "sO", which, is_initial_value ? Py_True : Py_False);
}

static void
apply_display_accessibility(DisplayInfo *d, unsigned flags) {
    const AccessibilityOverride high_contrast = OPT(high_contrast), differentiate = OPT(differentiate_without_color);
    d->high_contrast = high_contrast == ACCESSIBILITY_ON || (high_contrast == ACCESSIBILITY_AUTO &&
        ((flags & GLFW_DISPLAY_ACCESSIBILITY_HIGH_CONTRAST) || (d->eink & EINK_REFRESH) || strcmp(d->kind, "eink") == 0));
    d->differentiate_without_color = differentiate == ACCESSIBILITY_ON || (differentiate == ACCESSIBILITY_AUTO &&
        ((flags & GLFW_DISPLAY_ACCESSIBILITY_DIFFERENTIATE_WITHOUT_COLOR) || (d->eink & EINK_GRAY) || strcmp(d->color, "rgb") != 0));
}

static void
notify_display_accessibility_change(unsigned flags, unsigned previous_flags) {
    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        OSWindow *w = global_state.os_windows + i;
        DisplayInfo *d = &w->display_info;
        if (!d->appearance) {
            os_window_display_info(w, d);
            apply_display_accessibility(d, previous_flags);
        }
        const bool high_contrast = d->high_contrast, differentiate = d->differentiate_without_color;
        apply_display_accessibility(d, flags);
        if (d->high_contrast == high_contrast && d->differentiate_without_color == differentiate) continue;
        report_display_change(w);
        call_boss(on_display_color_change, "K", w->id);
    }
}

static void
on_system_display_accessibility_change(unsigned flags, unsigned previous_flags) {
    notify_display_accessibility_change(flags | fallback_accessibility, previous_flags | fallback_accessibility);
}

static PyObject *
set_desktop_appearance_fallback(PyObject *self UNUSED, PyObject *args) {
    const char *appearance;
    int high_contrast;
    if (!PyArg_ParseTuple(args, "sp", &appearance, &high_contrast)) return NULL;
    const GLFWColorScheme raw = glfwGetCurrentSystemColorTheme ? glfwGetCurrentSystemColorTheme(false) : GLFW_COLOR_SCHEME_NO_PREFERENCE;
    const GLFWColorScheme previous = desktop_appearance(raw);
    const unsigned previous_accessibility = fallback_accessibility;
    fallback_appearance = !strcmp(appearance, "dark") ? GLFW_COLOR_SCHEME_DARK :
        !strcmp(appearance, "light") ? GLFW_COLOR_SCHEME_LIGHT : GLFW_COLOR_SCHEME_NO_PREFERENCE;
    fallback_accessibility = high_contrast ? GLFW_DISPLAY_ACCESSIBILITY_HIGH_CONTRAST : 0;
    if (desktop_appearance(raw) != previous) on_system_color_scheme_change(raw, false);
    if (fallback_accessibility != previous_accessibility) {
        const unsigned flags = glfwGetDisplayAccessibility ? glfwGetDisplayAccessibility() : 0;
        notify_display_accessibility_change(flags | fallback_accessibility, flags | previous_accessibility);
    }
    Py_RETURN_NONE;
}

static PyObject *
set_desktop_preferred_languages(PyObject *self UNUSED, PyObject *value) {
    Py_ssize_t size;
    const char *languages = PyUnicode_AsUTF8AndSize(value, &size);
    if (!languages) return NULL;
    if (!size || strspn(languages, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-,") != (size_t)size) {
        PyErr_SetString(PyExc_ValueError, "Invalid preferred language report");
        return NULL;
    }
    if (strcmp(languages, desktop_preferred_languages()) == 0) Py_RETURN_NONE;
    char *replacement = strdup(languages);
    if (!replacement) return PyErr_NoMemory();
    free(preferred_languages);
    preferred_languages = replacement;
    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        OSWindow *w = global_state.os_windows + i;
        if (!w->display_info.appearance) os_window_display_info(w, &w->display_info);
        report_display_change(w);
        call_boss(on_display_color_change, "K", w->id);
    }
    Py_RETURN_NONE;
}

static void
on_clipboard_lost(GLFWClipboardType which) {
    call_boss(on_clipboard_lost, "s", which == GLFW_CLIPBOARD ? "clipboard" : "primary");
}

static bool
is_continuation_byte(unsigned char byte) {
    return (byte & 0xC0) == 0x80; // Continuation bytes have the form 10xxxxxx
}

static int
utf8_sequence_length(unsigned char byte) {
    if ((byte & 0x80) == 0) return 1;    // 0xxxxxxx: Single-byte ASCII
    if ((byte & 0xE0) == 0xC0) return 2; // 110xxxxx: Two-byte sequence
    if ((byte & 0xF0) == 0xE0) return 3; // 1110xxxx: Three-byte sequence
    if ((byte & 0xF8) == 0xF0) return 4; // 11110xxx: Four-byte sequence
    return -1;                           // Invalid first byte
}

// Function to remove invalid UTF-8 bytes from the end of a string
static void
remove_invalid_utf8_from_end(char *str, size_t len) {
    if (!len) return;
    // Start from the end of the string and move backward
    size_t i = len - 1;
    while (i > 0) {
        if (is_continuation_byte((unsigned char)str[i])) {
            // Continue backward to find the start of the potential UTF-8 sequence
            size_t start = i;
            while (start > 0 && is_continuation_byte((unsigned char)str[start])) start--;
            // Check if the sequence is valid
            int seq_len = utf8_sequence_length((unsigned char)str[start]);
            if (seq_len > 0 && start + seq_len == len) return; // Valid sequence found, stop trimming
            // Invalid sequence, trim it
            str[start] = '\0';
            len = start;
            i = start - 1;
        } else {
            // Not a continuation byte, check if it's a valid start byte
            int seq_len = utf8_sequence_length((unsigned char)str[i]);
            if (seq_len > 0 && i + seq_len == len) return; // Valid sequence found, stop trimming
            // Invalid byte, trim it
            str[i] = '\0';
            len = i;
            i--;
        }
    }
    // Handle the case where the entire string is invalid
    if (utf8_sequence_length((unsigned char)str[0]) < 0) str[0] = '\0';
}

static void
strip_csi_(const char *title, char *buf, size_t bufsz) {
    enum { NORMAL, IN_ESC, IN_CSI } state = NORMAL;
    char *dest = buf, *last = &buf[bufsz - 1];
    *dest = 0;
    *last = 0;

    for (; *title && dest < last; title++) {
        const unsigned char ch = *title;
        switch (state) {
            case NORMAL: {
                if (ch == 0x1b) {
                    state = IN_ESC;
                } else *(dest++) = ch;
            } break;
            case IN_ESC: {
                if (ch == '[') {
                    state = IN_CSI;
                } else {
                    if (ch >= ' ' && ch != DEL) *(dest++) = ch;
                    state = NORMAL;
                }
            } break;
            case IN_CSI: {
                if (!(('0' <= ch && ch <= '9') || ch == ';' || ch == ':')) {
                    if (ch > DEL) *(dest++) = ch; // UTF-8 multibyte
                    state = NORMAL;
                }
            } break;
        }
    }
    *dest = 0;
    remove_invalid_utf8_from_end(buf, dest - buf);
}

// Returns a newly allocated copy of title without escape codes, or NULL if
// title is NULL or memory runs out. Stripping never lengthens the text, so a
// buffer the size of title holds all of it.
static char *
strip_csi_dup(const char *title) {
    if (!title) return NULL;
    const size_t bufsz = strlen(title) + 1;
    char *buf = malloc(bufsz);
    if (buf) strip_csi_(title, buf, bufsz);
    return buf;
}


void
update_menu_bar_title(PyObject *title UNUSED) {
#ifdef __APPLE__
    const char *utf8 = PyUnicode_AsUTF8(title);
    if (!utf8) {
        PyErr_Print();
        return;
    }
    RAII_ALLOC(char, buf, strip_csi_dup(utf8));
    if (!buf) {
        log_error("Out of memory updating the menu bar title");
        return;
    }
    RAII_PyObject(stitle, PyUnicode_FromString(buf));
    if (stitle) cocoa_update_menu_bar_title(stitle);
    else PyErr_Print();
#endif
}


void
request_tick_callback(void) {
    glfwPostEmptyEvent();
}

static void
min_size_for_os_window(OSWindow *window, int *min_width, int *min_height) {
    *min_width = MAX(8u, window->fonts_data->fcm.cell_width + 1);
    *min_height = MAX(8u, window->fonts_data->fcm.cell_height + 1);
}


static void get_window_dpi(GLFWwindow *w, double *x, double *y);
static void get_window_content_scale(GLFWwindow *w, float *xscale, float *yscale, double *xdpi, double *ydpi);

static bool
set_layer_shell_config_for(OSWindow *w, GLFWLayerShellConfig *lsc) {
    if (lsc) {
        lsc->related.background_opacity = effective_os_window_alpha(w);
        lsc->related.background_blur = OPT(background_blur);
        lsc->related.color_space = OPT(macos_colorspace);
        lsc->related.use_physical_screen_frame = OPT(macos_use_physical_screen_frame);
        if (OPT(macos_ns_window_layer)) snprintf(lsc->related.ns_window_layer, sizeof(lsc->related.ns_window_layer), "%s", OPT(macos_ns_window_layer));
        else lsc->related.ns_window_layer[0] = '\0';
        w->hide_on_focus_loss = lsc->hide_on_focus_loss;
    }
    return glfwSetLayerShellConfig(w->handle, lsc);
}

void
update_os_window_viewport(OSWindow *window, bool notify_boss) {
    int w, h, fw, fh;
    glfwGetFramebufferSize(window->handle, &fw, &fh);
    glfwGetWindowSize(window->handle, &w, &h);
    double xdpi = window->fonts_data->logical_dpi_x, ydpi = window->fonts_data->logical_dpi_y, new_xdpi, new_ydpi;
    float xscale, yscale;
    get_window_content_scale(window->handle, &xscale, &yscale, &new_xdpi, &new_ydpi);

    window->spatial.output_width = fw;
    window->spatial.output_height = fh;
    const int eye_width = window->spatial.red_blue ? fw : fw / 2;
    // Moving to a larger backing framebuffer must not overflow an integer or
    // allocate an unsupported texture. Restore the requested scale when space
    // becomes available again. This bound comes from the GPU, not a UI cap.
    if (window->spatial.mode == 2 && eye_width > 0 && fh > 0 && window->spatial.texture_limit > 0)
        window->spatial.scale = (float)fmin(window->spatial.requested_scale,
            fmin((double)window->spatial.texture_limit / eye_width, (double)window->spatial.texture_limit / fh));
    const double spatial_scale = window->spatial.mode == 2 ? window->spatial.scale : 1.;
    const int canvas_width = window->spatial.mode ? (int)(eye_width * spatial_scale) : fw;
    const int canvas_height = window->spatial.mode ? (int)(fh * spatial_scale) : fh;

    if (canvas_width == window->viewport_width && canvas_height == window->viewport_height && w == window->window_width && h == window->window_height && xdpi == new_xdpi &&
        ydpi == new_ydpi) {
        return; // no change, ignore
    }
    int min_width, min_height;
    min_size_for_os_window(window, &min_width, &min_height);
    window->viewport_resized_at = monotonic();
    if (w <= 0 || h <= 0 || fw < min_width || fh < min_height || (xscale >= 1 && fw < w) || (yscale >= 1 && fh < h)) {
        log_error("Invalid geometry ignored: framebuffer: %dx%d window: %dx%d scale: %f %f\n", fw, fh, w, h, xscale, yscale);
        if (!window->viewport_updated_at_least_once) {
            window->viewport_width = min_width;
            window->viewport_height = min_height;
            window->window_width = min_width;
            window->window_height = min_height;
            window->viewport_x_ratio = 1;
            window->viewport_y_ratio = 1;
            window->viewport_size_dirty = true;
            if (notify_boss) { call_boss(on_window_resize, "KiiO", window->id, window->viewport_width, window->viewport_height, Py_False); }
        }
        return;
    }
    window->viewport_updated_at_least_once = true;
    window->viewport_width = canvas_width;
    window->viewport_height = canvas_height;
    double xr = window->viewport_x_ratio, yr = window->viewport_y_ratio;
    window->viewport_x_ratio = (double)fw / (double)w;
    window->viewport_y_ratio = (double)fh / (double)h;
    bool dpi_changed =
        (xr != 0.0 && xr != window->viewport_x_ratio) || (yr != 0.0 && yr != window->viewport_y_ratio) || (xdpi != new_xdpi) || (ydpi != new_ydpi);

    window->viewport_size_dirty = true;
    window->viewport_width = MAX(window->viewport_width, min_width);
    window->viewport_height = MAX(window->viewport_height, min_height);
    window->window_width = MAX(w, min_width);
    window->window_height = MAX(h, min_height);
    if (notify_boss) { call_boss(on_window_resize, "KiiO", window->id, window->viewport_width, window->viewport_height, dpi_changed ? Py_True : Py_False); }
    if (dpi_changed && window->is_layer_shell && window->handle) set_layer_shell_config_for(window, NULL);
}

// callbacks {{{

void
update_os_window_references(void) {
    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        OSWindow *w = global_state.os_windows + i;
        if (w->handle) glfwSetWindowUserPointer(w->handle, w);
    }
}

static OSWindow *
os_window_for_glfw_window(GLFWwindow *w) {
    OSWindow *ans = glfwGetWindowUserPointer(w);
    if (ans != NULL) return ans;
    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        if ((GLFWwindow *)(global_state.os_windows[i].handle) == w) { return global_state.os_windows + i; }
    }
    return NULL;
}

static bool
set_callback_window(GLFWwindow *w) {
    global_state.callback_os_window = os_window_for_glfw_window(w);
    return global_state.callback_os_window != NULL;
}

#ifdef __APPLE__
static uint64_t
pair_mouse(GLFWwindow *window, uint64_t participant, uint64_t capture, double x, double y, int button, bool down,
           unsigned buttons, int mods, double wheel_x, double wheel_y) {
    OSWindow *previous = global_state.callback_os_window;
    uint64_t target = 0;
    if (set_callback_window(window)) {
        OSWindow *osw = global_state.callback_os_window;
        const double old_x = osw->mouse_x, old_y = osw->mouse_y;
        set_os_window_mouse_position(osw, x, y);
        Window *w = window_for_window_id(capture ? capture : pane_at_mouse_position());
        Screen *s = w ? w->render_data.screen : NULL;
        if (s && (s->keyboard_participant_events & 2)) {
            if (button == GLFW_MOUSE_BUTTON_LEFT && down)
                glfwCocoaSetPairedKeyboardPane(participant, w->id, route_keyboard_participant);
            double px = osw->mouse_x - w->render_data.geometry.left, py = osw->mouse_y - w->render_data.geometry.top;
            screen_unmagnify_point(s, &px, &py, w->render_data.geometry.right - w->render_data.geometry.left,
                w->render_data.geometry.bottom - w->render_data.geometry.top);
            screen_logical_pointer(s, &px, &py, 1.);
            int code;
            if (wheel_y != 0 || wheel_x != 0) code = wheel_y != 0 ? (wheel_y > 0 ? 64 : 65) : (wheel_x > 0 ? 66 : 67);
            else {
                int b = button >= 0 ? button : buttons ? __builtin_ctz(buttons) : -1;
                code = b < 0 ? 3 : b == 1 ? 2 : b == 2 ? 1 : b >= 3 ? 128 + b - 3 : b;
                if (button < 0) code |= 32;
            }
            code |= (mods & GLFW_MOD_SHIFT ? 4 : 0) | (mods & GLFW_MOD_ALT ? 8 : 0) | (mods & GLFW_MOD_CONTROL ? 16 : 0);
            screen_participant_mouse(s, participant, px, py, code, button < 0 || down, buttons,
                (int)MIN(INT_MAX, MAX(1., fabs(wheel_y != 0 ? wheel_y : wheel_x))));
            target = w->id;
        }
        osw->mouse_x = old_x;
        osw->mouse_y = old_y;
    }
    global_state.callback_os_window = previous;
    return target;
}

static void
pair_pointer_focus(GLFWwindow *window, uint64_t participant) {
    OSWindow *previous = global_state.callback_os_window;
    if (set_callback_window(window)) {
        const id_type pane = pane_at_mouse_position();
        if (pane) glfwCocoaSetPairedKeyboardPane(participant, pane, route_keyboard_participant);
    }
    global_state.callback_os_window = previous;
}
#endif

static bool
is_window_ready_for_callbacks(void) {
    OSWindow *w = global_state.callback_os_window;
    if (w->num_tabs == 0) return false;
    Tab *t = w->tabs + w->active_tab;
    if (t->num_windows == 0) return false;
    return true;
}

#define WINDOW_CALLBACK(name, fmt, ...) call_boss(name, "K" fmt, global_state.callback_os_window->id, __VA_ARGS__)

static void
show_mouse_cursor(GLFWwindow *w) {
    glfwSetInputMode(w, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
}

void
cursor_active_callback(monotonic_t now) {
    if (!global_state.callback_os_window) return;
    if (OPT(mouse_hide.unhide_wait) == 0) {
        show_mouse_cursor(global_state.callback_os_window->handle);
    } else if (OPT(mouse_hide.unhide_wait) > 0) {
        if (global_state.callback_os_window->mouse_activate_deadline == -1) {
            global_state.callback_os_window->mouse_activate_deadline = OPT(mouse_hide.unhide_wait) + now;
            global_state.callback_os_window->mouse_show_threshold =
                (int)(monotonic_t_to_s_double(OPT(mouse_hide.unhide_wait)) * OPT(mouse_hide.unhide_threshold));
        } else if (now < global_state.callback_os_window->mouse_activate_deadline) {
            if (global_state.callback_os_window->mouse_show_threshold > 0) { global_state.callback_os_window->mouse_show_threshold--; }
        } else {
            if (now < global_state.callback_os_window->mouse_activate_deadline + s_double_to_monotonic_t(0.5) &&
                global_state.callback_os_window->mouse_show_threshold == 0) {
                show_mouse_cursor(global_state.callback_os_window->handle);
            }
            global_state.callback_os_window->mouse_activate_deadline = -1;
        }
    }
}

static void
window_pos_callback(GLFWwindow *window, int x UNUSED, int y UNUSED) {
    if (!set_callback_window(window)) return;
#ifdef __APPLE__
    // Apple needs IME position to be accurate before the next key event
    OSWindow *osw = global_state.callback_os_window;
    if (osw->is_focused && is_window_ready_for_callbacks()) {
        Tab *tab = osw->tabs + osw->active_tab;
        Window *w = tab->windows + tab->active_window;
        if (w->render_data.screen) update_ime_position(w, w->render_data.screen);
    }
#endif
    global_state.callback_os_window = NULL;
}

static void
window_close_callback(GLFWwindow *window) {
    if (!set_callback_window(window)) return;
    global_state.callback_os_window->close_request = CONFIRMABLE_CLOSE_REQUESTED;
    global_state.has_pending_closes = true;
    request_tick_callback();
    glfwSetWindowShouldClose(window, false);
    global_state.callback_os_window = NULL;
}

static void
window_occlusion_callback(GLFWwindow *window, bool occluded) {
    if (!set_callback_window(window)) return;
    debug("OSWindow %llu occlusion state changed, occluded: %d\n", global_state.callback_os_window->id, occluded);
    if (!occluded) global_state.check_for_active_animated_images = true;
    update_os_window_visibility_reports(global_state.callback_os_window);
    request_tick_callback();
    global_state.callback_os_window = NULL;
}

static void
window_iconify_callback(GLFWwindow *window, int iconified) {
    if (!set_callback_window(window)) return;
    if (!iconified) global_state.check_for_active_animated_images = true;
    update_os_window_visibility_reports(global_state.callback_os_window);
    request_tick_callback();
    global_state.callback_os_window = NULL;
}

#ifdef __APPLE__
static void
cocoa_out_of_sequence_render(OSWindow *window) {
    window->needs_render = true;
    make_os_window_context_current(window);

    // On macOS Tahoe, the default framebuffer can become undefined during
    // screen change events. Try to recover by recreating the drawable.
    // See https://github.com/kovidgoyal/kitty/issues/9463
    if (!current_framebuffer_is_ok()) {
        debug_rendering("Cocoa OpenGL framebuffer broken, re-creating\n");
        if (!glfwCocoaRecreateGLDrawable(window->handle) || !current_framebuffer_is_ok()) {
            debug_rendering("Cocoa OpenGL framebuffer re-creation failed\n");
            request_tick_callback();
            return;
        }
        // Recreation creates a new context, which does not inherit per-context
        // state such as uniform buffer binding points
        bind_shader_globals_to_current_context();
    }

    if (eink_frame_wait(window, monotonic())) {
        request_tick_callback();
        return;
    }
    bool rendered = false;
    if (window->fonts_data->sprite_map) {
        window->needs_render = true;
        window->render_state = RENDER_FRAME_READY;
        rendered = render_os_window(window, monotonic(), true);
    }
    if (!rendered) {
        debug_rendering("Cocoa out of sequence render did not happen\n");
        blank_os_window(window);
        swap_window_buffers(window);
    }
    window->needs_render = true;
}

static void
cocoa_os_window_resized(GLFWwindow *w) {
    if (!set_callback_window(w)) return;
    if (global_state.callback_os_window->ignore_resize_events) return;
    cocoa_out_of_sequence_render(global_state.callback_os_window);
    global_state.callback_os_window = NULL;
}
#endif


void
change_live_resize_state(OSWindow *w, bool in_progress) {
    if (in_progress != w->live_resize.in_progress) {
        w->live_resize.in_progress = in_progress;
        w->live_resize.num_of_resize_events = 0;
#ifdef __APPLE__
        cocoa_out_of_sequence_render(w);
#else
        GLFWwindow *orig_ctx = make_os_window_context_current(w);
        apply_swap_interval(in_progress ? 0 : -1);
        if (orig_ctx) glfwMakeContextCurrent(orig_ctx);

#endif
    }
}

static void
live_resize_callback(GLFWwindow *w, bool started) {
    if (!set_callback_window(w)) return;
    if (global_state.callback_os_window->ignore_resize_events) return;
    global_state.callback_os_window->live_resize.from_os_notification = true;
    change_live_resize_state(global_state.callback_os_window, true);
    global_state.has_pending_resizes = true;
    if (!started) {
        global_state.callback_os_window->live_resize.os_says_resize_complete = true;
        request_tick_callback();
    }
    global_state.callback_os_window = NULL;
}

static void
framebuffer_size_callback(GLFWwindow *w, int width, int height) {
    if (!set_callback_window(w)) return;
    if (global_state.callback_os_window->ignore_resize_events) return;
    int min_width, min_height;
    min_size_for_os_window(global_state.callback_os_window, &min_width, &min_height);
    if (width >= min_width && height >= min_height) {
        OSWindow *window = global_state.callback_os_window;
        global_state.has_pending_resizes = true;
        change_live_resize_state(global_state.callback_os_window, true);
        window->live_resize.last_resize_event_at = monotonic();
        window->live_resize.width = MAX(0, width);
        window->live_resize.height = MAX(0, height);
        window->live_resize.num_of_resize_events++;
        make_os_window_context_current(window);
        set_gpu_viewport(width, height);
        request_tick_callback();
    } else log_error("Ignoring resize request for tiny size: %dx%d", width, height);
    global_state.callback_os_window = NULL;
}

static void
dpi_change_callback(GLFWwindow *w, float x_scale UNUSED, float y_scale UNUSED) {
    if (!set_callback_window(w)) return;
    if (global_state.callback_os_window->ignore_resize_events) return;
    // Ensure update_os_window_viewport() is called in the near future, it will
    // take care of DPI changes.
    OSWindow *window = global_state.callback_os_window;
    change_live_resize_state(global_state.callback_os_window, true);
    global_state.has_pending_resizes = true;
    window->live_resize.last_resize_event_at = monotonic();
    global_state.callback_os_window = NULL;
    request_tick_callback();
}

// A wide window on Wayland {{{

// Is the point p inside the triangle abc, with a little room around it
static bool
chromaticity_in_triangle(const float *p, const float *a, const float *b, const float *c) {
#define side(u, v) ((p[0] - v[0]) * (u[1] - v[1]) - (u[0] - v[0]) * (p[1] - v[1]))
    const float d1 = side(a, b), d2 = side(b, c), d3 = side(c, a), room = 2e-4f;
#undef side
    return !((d1 < -room || d2 < -room || d3 < -room) && (d1 > room || d2 > room || d3 > room));
}

// The widest gamut of docs/wide-gamut-protocol.rst whose three primaries the
// display can show, going by the colors the compositor says it reaches
static uint8_t
widest_gamut_shown(const GLFWcolordescription *d) {
    static const float primaries[][6] = {
        [GAMUT_DISPLAY_P3] = {0.680f, 0.320f, 0.265f, 0.690f, 0.150f, 0.060f},
        [GAMUT_REC2020] = {0.708f, 0.292f, 0.170f, 0.797f, 0.131f, 0.046f},
    };
    const float *shown = d->target_chromaticities;
    bool known = false;
    for (int i = 0; i < 6 && !known; i++) known = shown[i] != 0;
    if (!known) shown = d->chromaticities;
    for (uint8_t gamut = GAMUT_REC2020; gamut >= GAMUT_DISPLAY_P3; gamut--) {
        const float *p = primaries[gamut];
        if (chromaticity_in_triangle(p, shown, shown + 2, shown + 4) && chromaticity_in_triangle(p + 2, shown, shown + 2, shown + 4) &&
            chromaticity_in_triangle(p + 4, shown, shown + 2, shown + 4))
            return gamut;
    }
    return 0;
}

// The gamut the user wants this window drawn in, an id of
// docs/wide-gamut-protocol.rst, zero being the sRGB a window always was
static uint8_t
gamut_wanted_for_os_window(OSWindow *w) {
    const uint8_t wanted = (uint8_t)OPT(wayland_colorspace);
    if (wanted <= GAMUT_REC2020) return wanted;
    // auto
    GLFWcolordescription shown;
    return glfwGetWindowPreferredColorDescription(w->handle, &shown) ? widest_gamut_shown(&shown) : 0;
}

// The primaries of a gamut of docs/wide-gamut-protocol.rst
static GLFWcolorprimaries
primaries_of_gamut(uint8_t gamut) {
    static const GLFWcolorprimaries primaries[] = {
        [0] = GLFW_COLOR_PRIMARIES_SRGB,
        [GAMUT_DISPLAY_P3] = GLFW_COLOR_PRIMARIES_DISPLAY_P3,
        [GAMUT_REC2020] = GLFW_COLOR_PRIMARIES_BT2020,
    };
    return primaries[gamut < arraysz(primaries) ? gamut : 0];
}

// How a window in a gamut is described to the compositor when it is not an
// HDR window, whose description is another, see update_os_window_colorspace().
//
// What is drawn is sRGB encoded: linear values go through the two piece curve
// of sRGB on their way to the window. That curve is how the colors were
// encoded, not how they are meant to be shown. They are made on and for
// displays with a gamma of 2.2, which is what compositors take a window
// without a description to be, and what the protocol says to declare for
// computer graphics. So the window is declared as gamma 2.2: grays come out
// with the very values they have in an sRGB window and the compositor has
// nothing to change in them. Declaring the two piece curve would have the
// compositor lift every dark tone on its way to a gamma 2.2 display. The
// price is that the change of primaries is done in light that is linear for
// the two piece curve rather than for the declared one, which can move a
// saturated untagged color by a step in 255.
static GLFWcolordescription
color_description_for_gamut(uint8_t gamut) {
    return (GLFWcolordescription){.primaries = primaries_of_gamut(gamut), .transfer = GLFW_COLOR_TRANSFER_GAMMA22};
}

// Tells the compositor that the window is in the wide gamut the user asked
// for with wayland_colorspace, or that it no longer is, and returns whether
// that changed, which changes how the window has to be drawn: see
// GAMUT_EXTENDED in shaders/gamut.slang. Called before a frame is drawn.
//
// A surface has a single description, and which one a window has depends on
// what the window is. An HDR window, one with a floating point surface that
// holds linear values, is described by glfwSetWindowHDRRange() as linear,
// with the luminances its contents reach, and all that is said from here is
// the primaries of that description. Any other window is described here in
// full, by its primaries and the curve its values are encoded with, and has
// no description at all while it is sRGB. A window is the one or the other for
// as long as it exists, so the two never describe the same surface. What the
// window is drawn as follows what the compositor took: an HDR window whose
// wide primaries are refused stays an HDR window in sRGB, a window without
// HDR is wide if that is taken, and plain sRGB is what is left.
bool
update_os_window_colorspace(OSWindow *w) {
    if (!global_state.is_wayland || !w->handle) return false;
    const uint8_t wanted = gamut_wanted_for_os_window(w);
    if (wanted == w->wide_gamut) return false;
    if (wanted && wanted == w->refused_wide_gamut) return false;
    const uint8_t before = w->wide_gamut;
    w->wide_gamut = 0;
    w->refused_wide_gamut = 0;
    if (w->linear_output) {
        if (wanted && wide_gamut_can_be_drawn() && glfwSetWindowHDRPrimaries(w->handle, primaries_of_gamut(wanted))) w->wide_gamut = wanted;
        else glfwSetWindowHDRPrimaries(w->handle, GLFW_COLOR_PRIMARIES_SRGB);
    } else if (wanted && wide_gamut_can_be_drawn()) {
        GLFWcolordescription desc = color_description_for_gamut(wanted);
        bool accepted = glfwSetWindowColorDescription(w->handle, &desc, GLFW_COLOR_INTENT_PERCEPTUAL);
        if (!accepted) {
            // The two piece curve itself, where gamma 2.2 is not on offer
            desc.transfer = GLFW_COLOR_TRANSFER_SRGB;
            accepted = glfwSetWindowColorDescription(w->handle, &desc, GLFW_COLOR_INTENT_PERCEPTUAL);
        }
        if (accepted) w->wide_gamut = wanted;
    }
    if (wanted && !w->wide_gamut) {
        // Not asked for again until something else is wanted
        w->refused_wide_gamut = wanted;
        debug("The window %llu stays sRGB, the compositor does not take a description for gamut %u\n", w->id, wanted);
    }
    if (before && !w->wide_gamut && !w->linear_output) glfwSetWindowColorDescription(w->handle, NULL, GLFW_COLOR_INTENT_PERCEPTUAL);
    if (before != w->wide_gamut) debug("The window %llu is now drawn in gamut %u\n", w->id, w->wide_gamut);
    return before != w->wide_gamut;
}
// }}}

static void
refresh_callback(GLFWwindow *w) {
    if (!set_callback_window(w)) return;
    if (!global_state.callback_os_window->redraw_count) global_state.callback_os_window->redraw_count++;
    global_state.callback_os_window = NULL;
    request_tick_callback();
}

static int
key_to_modifier(uint32_t key, bool *is_left) {
    *is_left = false;
    switch (key) {
        case GLFW_FKEY_LEFT_SHIFT: *is_left = true; /* fallthrough */
        case GLFW_FKEY_RIGHT_SHIFT: return GLFW_MOD_SHIFT;
        case GLFW_FKEY_LEFT_CONTROL: *is_left = true; /* fallthrough */
        case GLFW_FKEY_RIGHT_CONTROL: return GLFW_MOD_CONTROL;
        case GLFW_FKEY_LEFT_ALT: *is_left = true; /* fallthrough */
        case GLFW_FKEY_RIGHT_ALT: return GLFW_MOD_ALT;
        case GLFW_FKEY_LEFT_SUPER: *is_left = true; /* fallthrough */
        case GLFW_FKEY_RIGHT_SUPER: return GLFW_MOD_SUPER;
        case GLFW_FKEY_LEFT_HYPER: *is_left = true; /* fallthrough */
        case GLFW_FKEY_RIGHT_HYPER: return GLFW_MOD_HYPER;
        case GLFW_FKEY_LEFT_META: *is_left = true; /* fallthrough */
        case GLFW_FKEY_RIGHT_META: return GLFW_MOD_META;
        default: return -1;
    }
}

// The inverse of key_to_modifier(), used to keep a modifier key's own identity
// consistent with its remapped modifier bit.
static uint32_t
modifier_to_key(int modifier, bool is_left) {
    switch (modifier) {
        case GLFW_MOD_SHIFT: return is_left ? GLFW_FKEY_LEFT_SHIFT : GLFW_FKEY_RIGHT_SHIFT;
        case GLFW_MOD_CONTROL: return is_left ? GLFW_FKEY_LEFT_CONTROL : GLFW_FKEY_RIGHT_CONTROL;
        case GLFW_MOD_ALT: return is_left ? GLFW_FKEY_LEFT_ALT : GLFW_FKEY_RIGHT_ALT;
        case GLFW_MOD_SUPER: return is_left ? GLFW_FKEY_LEFT_SUPER : GLFW_FKEY_RIGHT_SUPER;
        case GLFW_MOD_HYPER: return is_left ? GLFW_FKEY_LEFT_HYPER : GLFW_FKEY_RIGHT_HYPER;
        case GLFW_MOD_META: return is_left ? GLFW_FKEY_LEFT_META : GLFW_FKEY_RIGHT_META;
        default: return 0;
    }
}

static_assert(
    GLFW_MOD_LAST < (1 << arraysz(((Options *)NULL)->modifier_remap)),
    "Options.modifier_remap is indexed by modifier bit position, it must cover every GLFW modifier");

#ifdef __APPLE__
// Map a modifier named in silkie.conf back to the physical modifier that now
// produces it (for the macOS menu bar). Unlike apply_modifier_remap() this is not
// always possible, so it reports failure rather than guessing: false when more
// than one source maps onto these modifiers, or when a requested modifier has
// been remapped away so nothing physical produces it any more.
static bool
invert_modifier_remap(int mods, int *ans) {
    if (!OPT(modifier_remap_mask)) {
        *ans = mods;
        return true;
    }
    int consumed = 0, produced = 0;
    for (unsigned i = 0; i < arraysz(OPT(modifier_remap)); i++) {
        const int dest = OPT(modifier_remap)[i];
        if (!dest || (mods & dest) != dest) continue;
        if (consumed & dest) return false;
        consumed |= dest;
        produced |= 1 << i;
    }
    const int leftover = mods & ~consumed;
    if (leftover & OPT(modifier_remap_mask)) return false;
    *ans = leftover | produced;
    return true;
}
#endif

#ifndef __APPLE__
typedef struct modifier_key_state {
    bool left, right;
} modifier_key_state;

static void
update_modifier_state_on_modifier_key_event(GLFWkeyevent *ev, int key_modifier, bool is_left) {
    // Update mods state to be what the kitty keyboard protocol requires, as on Linux modifier key events do not update modifier bits
    static modifier_key_state all_states[8] = {0};
    modifier_key_state *state = all_states + MIN((unsigned)__builtin_ctz(key_modifier), sizeof(all_states) - 1);
    const int modifier_was_set_before_event = ev->mods & key_modifier;
    const bool is_release = ev->action == GLFW_RELEASE;
    if (modifier_was_set_before_event) {
        // a press with modifier already set means other modifier key is pressed
        if (!is_release) {
            if (is_left) state->right = true;
            else state->left = true;
        }
    } else {
        // if modifier is not set before event, means both keys are released
        state->left = false;
        state->right = false;
    }
    if (is_release) {
        if (is_left) state->left = false;
        else state->right = false;
        if (modifier_was_set_before_event && !state->left && !state->right) ev->mods &= ~key_modifier;
    } else {
        if (is_left) state->left = true;
        else state->right = true;
        ev->mods |= key_modifier;
    }
}
#endif

static void
key_callback(GLFWwindow *w, GLFWkeyevent *ev) {
    if (!set_callback_window(w)) return;
#ifdef __APPLE__
    cocoa_clear_dock_badge_if_set();
#endif
    bool is_left;
    int key_modifier = key_to_modifier(ev->key, &is_left);
    // remap_modifier is applied to the modifier bits inside glfw, before the
    // platform produces the keysym and text. What is left to do here is a
    // modifier key's own identity, so that a program reading the keyboard
    // protocol does not see a self-contradictory event such as ctrl+LEFT_HYPER.
    //
    // This has to happen BEFORE the state fixup below, and key_modifier has to
    // become the remapped modifier: the event's mods already carry the remapped
    // bit, so adding the physical one there would report the physical modifier
    // on press and the remapped one on release.
    if (key_modifier > 0 && (OPT(modifier_remap_mask) & key_modifier)) {
        const int dest = OPT(modifier_remap)[__builtin_ctz((unsigned)key_modifier)];
        if (dest && !(dest & (dest - 1))) { // only when the destination is a single modifier
            const uint32_t remapped_key = modifier_to_key(dest, is_left);
            if (remapped_key) {
                debug_input("\x1b[35mremap_modifier\x1b[m: modifier key 0x%x -> 0x%x\n", ev->key, remapped_key);
                ev->key = remapped_key;
                key_modifier = dest;
            }
        }
    }
#ifndef __APPLE__
    if (key_modifier != -1) update_modifier_state_on_modifier_key_event(ev, key_modifier, is_left);
#endif
    const int old_mods = global_state.mods_at_last_key_or_button_event;
    global_state.mods_at_last_key_or_button_event = ev->mods;
    global_state.callback_os_window->cursor_blink_zero_time = monotonic();
    global_state.callback_os_window->user_is_idle = false;
    global_state.callback_os_window->shader_anim_event_registry |= (1u << SHADER_ANIM_EVENT_USER_ACTIVITY);
    if (is_window_ready_for_callbacks()) {
        update_link_hover_for_modifiers(old_mods, ev->mods);
        if (!ev->fake_event_on_focus_change) on_key_input(ev);
    }
    global_state.callback_os_window = NULL;
    request_tick_callback();
}

// Sets the mouse position from window co-ordinates, converting to viewport
// pixels and then to where the content under it actually is: through the
// projection of a spatial display, or else to where custom shaders show it.
// Custom shaders are not drawn on a spatial display.
void
set_os_window_mouse_position(OSWindow *window, double x, double y) {
    window->mouse_x = x * window->viewport_x_ratio;
    window->mouse_y = y * window->viewport_y_ratio;
    if (window->spatial.mode) spatial_map_pointer(window, &window->mouse_x, &window->mouse_y);
    else map_pointer_position(window, &window->mouse_x, &window->mouse_y);
}

static void
cursor_enter_callback(GLFWwindow *w, int entered) {
    if (!set_callback_window(w)) return;
    double x, y;
    glfwGetCursorPos(w, &x, &y);
    monotonic_t now = monotonic();
    global_state.callback_os_window->last_mouse_activity_at = now;
    const double old_mouse_x = global_state.callback_os_window->mouse_x, old_mouse_y = global_state.callback_os_window->mouse_y;
    set_os_window_mouse_position(global_state.callback_os_window, x, y);
    // focus_follows_mouse should react to the mouse moving, not to a window
    // appearing under a stationary cursor (such as when returning to this
    // desktop/space). Detect genuine motion by comparing against the last
    // known cursor position so an enter caused by mouse motion still switches
    // focus, while a stationary reappearance does not.
    bool cursor_moved = old_mouse_x != global_state.callback_os_window->mouse_x || old_mouse_y != global_state.callback_os_window->mouse_y;
    if (entered) {
        debug_input("Mouse cursor entered window: %llu at %fx%f\n", global_state.callback_os_window->id, x, y);
        cursor_active_callback(now);
        if (is_window_ready_for_callbacks()) enter_event(global_state.mods_at_last_key_or_button_event, cursor_moved);
    } else {
        debug_input("Mouse cursor left window: %llu\n", global_state.callback_os_window->id);
        if (is_window_ready_for_callbacks()) leave_event(global_state.mods_at_last_key_or_button_event);
    }
    request_tick_callback();
    global_state.callback_os_window = NULL;
}

static bool
refresh_mouse_position_for_hit_test(GLFWwindow *w, OSWindow *window) {
#ifdef __APPLE__
    if (__builtin_available(macOS 26.0, *)) {
        // AppKit can report stale mouseMoved locations after application focus changes.
        // Query the current position for discrete pointer events without emitting a move event.
        double x, y;
        glfwGetCursorPos(w, &x, &y);
        set_os_window_mouse_position(window, x, y);
        return true;
    }
#else
    (void)w;
    (void)window;
#endif
    return false;
}

static void
dispatch_mouse_button(OSWindow *window, int button, int action, int mods) {
    window->mouse_button_pressed[button] = action == GLFW_PRESS;
    if (button == GLFW_MOUSE_BUTTON_LEFT && action == GLFW_PRESS) {
        window->mouse_left_press_x = window->mouse_x;
        window->mouse_left_press_y = window->mouse_y;
    }
    if (is_window_ready_for_callbacks()) mouse_event(button, mods, action);
}

static void
mouse_button_callback(GLFWwindow *w, int button, int action, int mods) {
    if (!set_callback_window(w)) return;
#ifdef __APPLE__
    cocoa_clear_dock_badge_if_set();
#endif
    monotonic_t now = monotonic();
    cursor_active_callback(now);
    global_state.mods_at_last_key_or_button_event = mods;
    OSWindow *window = global_state.callback_os_window;
    window->last_mouse_activity_at = now;
    if (button >= 0 && (unsigned int)button < arraysz(global_state.callback_os_window->mouse_button_pressed)) {
        bool position_was_refreshed = refresh_mouse_position_for_hit_test(w, window);
        if (!window->has_received_cursor_pos_event) { // ensure mouse position is correct
            window->has_received_cursor_pos_event = true;
            if (!position_was_refreshed) {
                double x, y;
                glfwGetCursorPos(w, &x, &y);
                set_os_window_mouse_position(window, x, y);
            }
            if (is_window_ready_for_callbacks()) mouse_event(-1, mods, -1);
        }
        dispatch_mouse_button(window, button, action, mods);
    }
    request_tick_callback();
    global_state.callback_os_window = NULL;
}

static void
on_mouse_position_update(double x, double y) {
    monotonic_t now = monotonic();
    cursor_active_callback(now);
    global_state.callback_os_window->last_mouse_activity_at = now;
    global_state.callback_os_window->cursor_blink_zero_time = now;
    global_state.callback_os_window->user_is_idle = false;
    global_state.callback_os_window->shader_anim_event_registry |= (1u << SHADER_ANIM_EVENT_USER_ACTIVITY);
    set_os_window_mouse_position(global_state.callback_os_window, x, y);
    global_state.callback_os_window->has_received_cursor_pos_event = true;
    if (is_window_ready_for_callbacks()) mouse_event(-1, global_state.mods_at_last_key_or_button_event, -1);
    request_tick_callback();
}

static void
cursor_pos_callback(GLFWwindow *w, double x, double y) {
    if (!set_callback_window(w)) return;
    on_mouse_position_update(x, y);
    global_state.callback_os_window = NULL;
}

static void
scroll_callback(GLFWwindow *w, const GLFWScrollEvent *ev) {
    if (!set_callback_window(w)) return;
    if (global_state.callback_os_window->is_focused) refresh_mouse_position_for_hit_test(w, global_state.callback_os_window);
    monotonic_t now = monotonic();
    if (OPT(mouse_hide.scroll_unhide)) cursor_active_callback(now);
    global_state.callback_os_window->last_mouse_activity_at = now;
    if (is_window_ready_for_callbacks()) scroll_event(ev);
    request_tick_callback();
    global_state.callback_os_window = NULL;
}

// Touch {{{
// A touchscreen is turned into mouse and scroll events. Only the first finger of a
// sequence counts, the others are ignored. A finger that stays within
// TOUCH_TAP_SLOP is a left click where it landed, sent when it lifts. A finger that
// moves at once scrolls, through the momentum scroller, so the content follows it
// and coasts once it lifts, as with a touchpad. A finger held still for
// TOUCH_SELECT_HOLD before it moves drags the left button from where it landed,
// which selects text as a mouse drag does.
#define TOUCH_TAP_SLOP 8.0
#define TOUCH_SELECT_HOLD ms_to_monotonic_t(400ll)

typedef enum TouchGestureState { TOUCH_IDLE, TOUCH_PENDING, TOUCH_SCROLLING, TOUCH_SELECTING, TOUCH_IGNORED, TOUCH_MAGNIFYING } TouchGestureState;

static struct {
    TouchGestureState state;
    id_type os_window_id;
    int32_t point_id;
    double start_x, start_y, last_x, last_y;
    monotonic_t down_at;
    id_type magnified_pane;
    double last_distance;
} touch_gesture = {0};

static const char *
touch_event_type_name(GLFWTouchEventType t) {
    switch (t) {
        case GLFW_TOUCH_BEGIN: return "begin";
        case GLFW_TOUCH_UPDATE: return "update";
        case GLFW_TOUCH_END: return "end";
        case GLFW_TOUCH_CANCEL: return "cancel";
    }
    return "unknown";
}

static const char *
touch_point_state_name(GLFWTouchPointState t) {
    switch (t) {
        case GLFW_TOUCH_POINT_PRESSED: return "pressed";
        case GLFW_TOUCH_POINT_MOVED: return "moved";
        case GLFW_TOUCH_POINT_STATIONARY: return "stationary";
        case GLFW_TOUCH_POINT_RELEASED: return "released";
    }
    return "unknown";
}

// Moves the mouse position kitty uses to the finger and reports the move, without
// showing the mouse cursor, which is not where the finger is
static void
touch_move_mouse(OSWindow *osw, double x, double y, int mods) {
    const monotonic_t now = monotonic();
    osw->last_mouse_activity_at = now;
    osw->cursor_blink_zero_time = now;
    osw->user_is_idle = false;
    osw->shader_anim_event_registry |= (1u << SHADER_ANIM_EVENT_USER_ACTIVITY);
    set_os_window_mouse_position(osw, x, y);
    osw->has_received_cursor_pos_event = true;
    if (is_window_ready_for_callbacks()) mouse_event(-1, mods, -1);
}

static void
touch_press_left_button(OSWindow *osw, int action, int mods) {
    global_state.mods_at_last_key_or_button_event = mods;
    dispatch_mouse_button(osw, GLFW_MOUSE_BUTTON_LEFT, action, mods);
}

// The momentum scroller delivers its scroll events through scroll_callback() at
// once, which clears global_state.callback_os_window, so it is restored afterwards
static void
touch_scroll(GLFWwindow *w, OSWindow *osw, double dx, double dy, bool stopped, int mods, monotonic_t timestamp) {
    if (!glfwFeedMomentumScroller) return;
    glfwFeedMomentumScroller(w, dx, dy, mods, stopped, timestamp);
    global_state.callback_os_window = osw;
}

static void
touch_gesture_reset(void) {
    zero_at_ptr(&touch_gesture);
}

static void
touch_gesture_cancel(OSWindow *osw, int mods) {
    switch (touch_gesture.state) {
        case TOUCH_SELECTING:
            // The button is let go, so that it is not left held down
            if (osw) touch_press_left_button(osw, GLFW_RELEASE, mods);
            break;
        case TOUCH_SCROLLING:
            if (glfwCancelMomentumScroll) glfwCancelMomentumScroll();
            break;
        case TOUCH_IDLE:
        case TOUCH_PENDING:
        case TOUCH_IGNORED:
        case TOUCH_MAGNIFYING: break;
    }
    touch_gesture_reset();
}

static void
touch_gesture_moved(GLFWwindow *w, OSWindow *osw, const GLFWTouchPoint *p, int mods, monotonic_t timestamp) {
    switch (touch_gesture.state) {
        case TOUCH_PENDING:
            if (fabs(p->x - touch_gesture.start_x) <= TOUCH_TAP_SLOP && fabs(p->y - touch_gesture.start_y) <= TOUCH_TAP_SLOP) return;
            if (timestamp - touch_gesture.down_at >= TOUCH_SELECT_HOLD) {
                touch_gesture.state = TOUCH_SELECTING;
                touch_move_mouse(osw, touch_gesture.start_x, touch_gesture.start_y, mods);
                touch_press_left_button(osw, GLFW_PRESS, mods);
                touch_move_mouse(osw, p->x, p->y, mods);
            } else {
                touch_gesture.state = TOUCH_SCROLLING;
                // Scroll events go to the kitty window under the mouse position, and
                // are reported at it to programs that track the mouse
                touch_move_mouse(osw, touch_gesture.start_x, touch_gesture.start_y, mods);
                touch_scroll(w, osw, p->x - touch_gesture.start_x, p->y - touch_gesture.start_y, false, mods, timestamp);
            }
            break;
        case TOUCH_SELECTING: touch_move_mouse(osw, p->x, p->y, mods); break;
        case TOUCH_SCROLLING: touch_scroll(w, osw, p->x - touch_gesture.last_x, p->y - touch_gesture.last_y, false, mods, timestamp); break;
        case TOUCH_IDLE:
        case TOUCH_IGNORED:
        case TOUCH_MAGNIFYING: break;
    }
    touch_gesture.last_x = p->x;
    touch_gesture.last_y = p->y;
}

static void
touch_gesture_released(GLFWwindow *w, OSWindow *osw, int mods, monotonic_t timestamp) {
    switch (touch_gesture.state) {
        case TOUCH_PENDING:
            touch_move_mouse(osw, touch_gesture.start_x, touch_gesture.start_y, mods);
            touch_press_left_button(osw, GLFW_PRESS, mods);
            touch_press_left_button(osw, GLFW_RELEASE, mods);
            break;
        case TOUCH_SELECTING: touch_press_left_button(osw, GLFW_RELEASE, mods); break;
        case TOUCH_SCROLLING: touch_scroll(w, osw, 0, 0, true, mods, timestamp); break;
        case TOUCH_IDLE:
        case TOUCH_IGNORED:
        case TOUCH_MAGNIFYING: break;
    }
    touch_gesture_reset();
}

static void
gesture_callback(GLFWwindow *w, const GLFWGestureEvent *ev) {
    if (!set_callback_window(w)) return;
    OSWindow *osw = global_state.callback_os_window;
    osw->last_mouse_activity_at = monotonic();
    set_os_window_mouse_position(osw, ev->x, ev->y);
    const bool reported = is_window_ready_for_callbacks() && gesture_event(ev);
    debug_input(
        "\x1b[33mGesture\x1b[m kind: %d phase: %d x: %.1f y: %.1f delta: %.3f dx: %d dy: %d fingers: %u reported: %d\n",
        ev->kind, ev->phase, ev->x, ev->y, ev->delta, ev->dx, ev->dy, ev->fingers, reported);
    if (reported) request_tick_callback();
    global_state.callback_os_window = NULL;
}

static bool
touch_magnify(OSWindow *osw, const GLFWTouchEvent *ev) {
    const bool tracking = touch_gesture.state == TOUCH_MAGNIFYING;
    if (!tracking && touch_gesture.state != TOUCH_PENDING && touch_gesture.state != TOUCH_IDLE) return false;
    size_t contacts = 0;
    double x = 0., y = 0., distance = 0.;
    for (size_t i = 0; i < ev->num_points; i++) {
        const GLFWTouchPoint *p = ev->points + i;
        if (p->state == GLFW_TOUCH_POINT_RELEASED || p->confidence == GLFW_TOUCH_ACCIDENTAL) continue;
        const double px = p->x * osw->viewport_x_ratio, py = p->y * osw->viewport_y_ratio;
        if (++contacts == 2) distance = hypot(px - x, py - y);
        x += px;
        y += py;
    }
    if (contacts != 2 || distance <= 0.) {
        if (tracking) touch_gesture.state = ev->type == GLFW_TOUCH_END ? TOUCH_IDLE : TOUCH_IGNORED;
        return tracking;
    }
    x *= 0.5;
    y *= 0.5;
    Window *pane = tracking ? window_for_window_id(touch_gesture.magnified_pane) : NULL;
    if (!tracking && osw->active_tab < osw->num_tabs) {
        Tab *tab = osw->tabs + osw->active_tab;
        for (size_t i = 0; i < tab->num_windows; i++) {
            Window *w = tab->windows + i;
            const WindowGeometry *g = &w->render_data.geometry;
            if (w->visible && w->render_data.screen &&
                x >= g->left && x < g->right && y >= g->top && y < g->bottom) {
                pane = w;
                break;
            }
        }
    }
    if (!pane || !pane->render_data.screen) return tracking;
    const WindowGeometry *g = &pane->render_data.geometry;
    x = (x - g->left) / MAX(1u, g->right - g->left);
    y = (y - g->top) / MAX(1u, g->bottom - g->top);
    if (tracking) screen_pinch_magnification(pane->render_data.screen, distance / touch_gesture.last_distance,
        touch_gesture.last_x, touch_gesture.last_y, x, y);
    touch_gesture.state = TOUCH_MAGNIFYING;
    touch_gesture.os_window_id = osw->id;
    touch_gesture.magnified_pane = pane->id;
    touch_gesture.last_x = x;
    touch_gesture.last_y = y;
    touch_gesture.last_distance = distance;
    return true;
}

static void
touch_callback(GLFWwindow *w, const GLFWTouchEvent *ev) {
    if (!set_callback_window(w)) return;
    OSWindow *osw = global_state.callback_os_window;
    if (OPT(debug_keyboard)) {
        // Every point is listed, however many there are: measure, then format
#define FMT_POINT(buf, sz, p) \
    snprintf(buf, sz, " [%d %s %.1f,%.1f%s]", (p)->id, touch_point_state_name((p)->state), (p)->x, (p)->y, \
             (p)->confidence == GLFW_TOUCH_ACCIDENTAL ? " accidental" : "")
        size_t total = 1;
        bool ok = true;
        for (size_t i = 0; ok && i < ev->num_points; i++) {
            const int n = FMT_POINT(NULL, 0, ev->points + i);
            if (n < 0 || (size_t)n > SIZE_MAX - total) ok = false;
            else total += (size_t)n;
        }
        RAII_ALLOC(char, points, ok ? malloc(total) : NULL);
        if (points) {
            size_t pos = 0;
            points[0] = 0;
            for (size_t i = 0; i < ev->num_points; i++) {
                const int n = FMT_POINT(points + pos, total - pos, ev->points + i);
                if (n < 0 || (size_t)n >= total - pos) break;
                pos += (size_t)n;
            }
        }
#undef FMT_POINT
        timed_debug_print(
            "\x1b[33mTouch\x1b[m %s modifiers: %s%s\n", touch_event_type_name(ev->type), format_mods(ev->keyboard_modifiers),
            points ? points : " [points not shown: out of memory]");
    }
    // A window that asked for finger reports gets the fingers themselves
    if (is_window_ready_for_callbacks() && touch_pointer_event(ev)) {
        request_tick_callback();
        global_state.callback_os_window = NULL;
        return;
    }
    // The fingers on a touchpad are not at any place in the window, and the
    // system already makes pointer and scroll events from them
    if (ev->indirect) {
        global_state.callback_os_window = NULL;
        return;
    }
    const int mods = ev->keyboard_modifiers;
    // The OS window of a gesture can close before its fingers lift, and then it
    // gets no more events
    if (touch_gesture.state != TOUCH_IDLE && !os_window_for_id(touch_gesture.os_window_id)) touch_gesture_reset();
    if (touch_gesture.state != TOUCH_IDLE && touch_gesture.os_window_id != osw->id) {
        // A finger on another OS window: only the first finger of a sequence counts
        global_state.callback_os_window = NULL;
        return;
    }
    if (ev->type == GLFW_TOUCH_CANCEL) {
        touch_gesture_cancel(osw, mods);
        request_tick_callback();
        global_state.callback_os_window = NULL;
        return;
    }
    if (touch_magnify(osw, ev)) {
        request_tick_callback();
        global_state.callback_os_window = NULL;
        return;
    }
    if (ev->type == GLFW_TOUCH_BEGIN) {
        touch_gesture_cancel(osw, mods);
        touch_gesture.os_window_id = osw->id;
        if (ev->num_points == 1) {
            const GLFWTouchPoint *p = ev->points;
            touch_gesture.state = TOUCH_PENDING;
            touch_gesture.point_id = p->id;
            touch_gesture.start_x = touch_gesture.last_x = p->x;
            touch_gesture.start_y = touch_gesture.last_y = p->y;
            touch_gesture.down_at = ev->timestamp;
        } else touch_gesture.state = TOUCH_IGNORED; // several fingers at once are not handled
    }
    for (size_t i = 0; i < ev->num_points && touch_gesture.state != TOUCH_IDLE; i++) {
        const GLFWTouchPoint *p = ev->points + i;
        if (p->id != touch_gesture.point_id) {
            // A second finger before the first was recognised makes a gesture
            // that is not handled
            if (p->state == GLFW_TOUCH_POINT_PRESSED && touch_gesture.state == TOUCH_PENDING) touch_gesture.state = TOUCH_IGNORED;
            continue;
        }
        switch (p->state) {
            case GLFW_TOUCH_POINT_MOVED: touch_gesture_moved(w, osw, p, mods, ev->timestamp); break;
            case GLFW_TOUCH_POINT_RELEASED: touch_gesture_released(w, osw, mods, ev->timestamp); break;
            case GLFW_TOUCH_POINT_PRESSED:
            case GLFW_TOUCH_POINT_STATIONARY: break;
        }
    }
    // The sequence is over once every finger has lifted
    if (ev->type == GLFW_TOUCH_END) touch_gesture_reset();
    request_tick_callback();
    global_state.callback_os_window = NULL;
}

static void
tablet_pad_callback(GLFWwindow *w, const GLFWTabletPadEvent *ev) {
    if (!set_callback_window(w)) return;
    const bool reported = is_window_ready_for_callbacks() && tablet_pad_event(ev);
    debug_input(
        "\x1b[33mTablet pad\x1b[m type: %d device: %llu index: %u pressed: %d value: %.3f stopped: %d delta: %d mode: %u reported: %d\n",
        ev->type, (unsigned long long)ev->device, ev->index, ev->pressed, ev->value, ev->stopped, ev->delta, ev->mode, reported);
    if (reported) request_tick_callback();
    global_state.callback_os_window = NULL;
}

static bool
tablet_callback(GLFWwindow *w, const GLFWTabletEvent *ev) {
    if (!set_callback_window(w)) return false;
    OSWindow *osw = global_state.callback_os_window;
    osw->last_mouse_activity_at = monotonic();
    // A tool is found and reported by where it is. On Wayland that is not
    // where the pointer is: the compositor may give tablets a cursor of their
    // own, and the pointer, which gestures and scrolling are reported at, has
    // not moved. So there the position of the pointer is put back afterwards,
    // and a tool that acts as a mouse moves it with the pointer events that
    // are made from it. Elsewhere the tool is the pointer
    const double pointer_x = osw->mouse_x, pointer_y = osw->mouse_y;
    if (ev->type == GLFW_TABLET_POINT || (global_state.is_wayland && ev->type != GLFW_TABLET_ACTION)) {
        set_os_window_mouse_position(osw, ev->x, ev->y);
    }
    const bool consumed = is_window_ready_for_callbacks() && tablet_event(ev);
    if (global_state.is_wayland) {
        osw->mouse_x = pointer_x;
        osw->mouse_y = pointer_y;
    }
    debug_input(
        "\x1b[33mTablet\x1b[m type: %d tool: %d buttons: %u axes: %u x: %.1f y: %.1f pressure: %.3f consumed: %d\n",
        ev->type, ev->tool, ev->buttons, ev->axes, ev->x, ev->y, ev->pressure, consumed);
    if (consumed) request_tick_callback();
    global_state.callback_os_window = NULL;
    return consumed;
}
// }}}

static id_type focus_counter = 0;

static void
set_os_window_visibility(OSWindow *w, int set_visible, bool move_to_active_screen) {
    if (set_visible) {
        glfwShowWindow(w->handle, move_to_active_screen);
        w->needs_render = true;
        w->render_state = RENDER_FRAME_NOT_REQUESTED;
        w->keep_rendering_till_swap = 256; // try this many times
        request_tick_callback();
    } else glfwHideWindow(w->handle);
    update_os_window_visibility_reports(w);
}

static void
update_os_window_visibility_based_on_focus(id_type timer_id UNUSED, void *d) {
    OSWindow *osw = os_window_for_id((uintptr_t)d);
    if (osw && osw->hide_on_focus_loss && !osw->is_focused) set_os_window_visibility(osw, 0, false);
}

static void
window_focus_callback(GLFWwindow *w, int focused) {
    if (!set_callback_window(w)) return;
#define osw global_state.callback_os_window
    debug_input("\x1b[35mon_focus_change\x1b[m: window id: 0x%llu focused: %d\n", osw->id, focused);
    bool focus_changed = osw->is_focused != focused;
    osw->is_focused = focused ? true : false;
    if (focus_changed) record_os_window_focus_change_for_shaders(osw, focused);
    monotonic_t now = monotonic();
    id_type wid = osw->id;
    if (focused) {
        cursor_active_callback(now);
        focus_in_event();
        osw->last_focused_counter = ++focus_counter;
        global_state.check_for_active_animated_images = true;
    }
    osw->last_mouse_activity_at = now;
    osw->cursor_blink_zero_time = now;
    if (is_window_ready_for_callbacks()) {
        GLFWIMEUpdateEvent ev = {.type = GLFW_IME_UPDATE_FOCUS, .focused = focused};
        // On focus loss update the IME before reporting the focus change, so
        // that any pre-edit text the IME commits reaches the child before the
        // focus out event. Updating the IME can dispatch key events which reset
        // callback_os_window, so look it up again.
        if (!focused) {
            glfwUpdateIMEState(osw->handle, &ev);
            osw = os_window_for_id(wid);
        }
        if (osw) {
            WINDOW_CALLBACK(on_focus, "O", focused ? Py_True : Py_False);
            if (!osw || osw->id != wid) osw = os_window_for_id(wid);
        }
        if (osw && focused) {
            glfwUpdateIMEState(osw->handle, &ev);
            if ((osw = os_window_for_id(wid))) {
                Tab *tab = osw->tabs + osw->active_tab;
                Window *window = tab->windows + tab->active_window;
                if (window->render_data.screen) update_ime_position(window, window->render_data.screen);
            }
        }
    }
    request_tick_callback();
    if (osw && osw->handle && !focused && focus_changed && osw->hide_on_focus_loss && glfwGetWindowAttrib(osw->handle, GLFW_VISIBLE)) {
        add_main_loop_timer(0, false, update_os_window_visibility_based_on_focus, (void *)(uintptr_t)osw->id, NULL);
    }
    osw = NULL;
#undef osw
}

#define TAB_DRAG_MIME_NUMBER 400
#define WINDOW_DRAG_MIME_NUMBER 401

// Whether mime is prefix followed by the decimal pid of this process, as
// written by Python's f'{prefix}{os.getpid()}', compared without formatting
// the pid into a buffer
static bool
is_mime_for_this_process(const char *mime, const char *prefix) {
    const size_t plen = strlen(prefix);
    if (strncmp(mime, prefix, plen) != 0) return false;
    const char *digits = mime + plen;
    if (!digits[0] || (digits[0] == '0' && digits[1])) return false;
    const uintmax_t pid = (uintmax_t)getpid();
    uintmax_t val = 0;
    for (const char *p = digits; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        // val <= pid here, so val * 10 + 9 cannot overflow: pid is at most INT_MAX
        if (val > pid / 10u) return false;
        val = val * 10u + (unsigned)(*p - '0');
        if (val > pid) return false;
    }
    return val == pid;
}

static int
is_droppable_mime(const char *mime) {
    if (is_mime_for_this_process(mime, "application/net.kovidgoyal.kitty-tab-")) return TAB_DRAG_MIME_NUMBER;
    if (is_mime_for_this_process(mime, "application/net.kovidgoyal.kitty-window-")) return WINDOW_DRAG_MIME_NUMBER;
    if (strcmp(mime, "text/uri-list") == 0) return 3;
    if (strcmp(mime, "text/plain;charset=utf-8") == 0) return 2;
    if (strcmp(mime, "text/plain") == 0) return 1;
    return 0;
}

static size_t
remove_duplicate_mimes(const char **mimes, size_t count) {
    // Use simple O(n²) scan since lists are typically small
    size_t new_count = 0;
    for (size_t i = 0; i < count; i++) {
        bool is_duplicate = false;
        for (size_t j = 0; j < new_count; j++) {
            if (strcmp(mimes[i], mimes[j]) == 0) {
                is_duplicate = true;
                break;
            }
        }
        if (!is_duplicate) {
            if (new_count != i) SWAP(mimes[i], mimes[new_count]);
            new_count++;
        }
    }
    return new_count;
}

static void
update_allowed_mimes_for_drop(GLFWDropEvent *ev) {
    if (ev->mimes && ev->num_mimes) {
        // Sort MIME types by priority (descending) and keep only accepted ones
        // Use simple bubble sort since lists are typically small
        size_t new_count = 0;
        // Use stack-allocated array for priorities (count is typically small)
        int priorities[32];
        int *prio_arr = (ev->num_mimes <= (int)arraysz(priorities)) ? priorities : (int *)malloc(ev->num_mimes * sizeof(int));
        if (!prio_arr) return;
        // First pass: filter droppable MIME types and cache priorities
        for (size_t i = 0; i < ev->num_mimes; i++) {
            int prio = is_droppable_mime(ev->mimes[i]);
            if (prio > 0) {
                // Move this mime to the new_count position
                if (new_count != i) { SWAP(ev->mimes[i], ev->mimes[new_count]); }
                prio_arr[new_count] = prio;
                new_count++;
            }
        }
        // Second pass: sort by cached priorities (descending)
        for (size_t i = 0; i + 1 < new_count; i++) {
            for (size_t j = i + 1; j < new_count; j++) {
                if (prio_arr[j] > prio_arr[i]) {
                    SWAP(ev->mimes[i], ev->mimes[j]);
                    SWAP(prio_arr[i], prio_arr[j]);
                }
            }
        }
        if (prio_arr != priorities) free(prio_arr);
        ev->num_mimes = new_count;
    }
}

static void
read_drop_data(GLFWwindow *window, GLFWDropEvent *ev) {
    RAII_PyObject(chunk, PyBytes_FromStringAndSize(NULL, 8192));
#define finish(ok)                                                                        \
    ev->finish_drop(window, ok ? GLFW_DRAG_OPERATION_COPY : GLFW_DRAG_OPERATION_GENERIC); \
    Py_CLEAR(global_state.drop_dest.data);                                                \
    if (PyErr_Occurred()) PyErr_Print()
    if (!chunk) {
        finish(false);
        return;
    }
    ssize_t ret = ev->read_data(window, ev, PyBytes_AS_STRING(chunk), PyBytes_GET_SIZE(chunk));
    if (ret == 0) {
        global_state.drop_dest.num_left--;
        if (!global_state.drop_dest.num_left) {
#ifdef __APPLE__
            // Files dropped as file promises are fulfilled into a temp dir that is deleted
            // when the drop ends. Since their paths are what is given to the program running
            // in the window, keep them alive for a while, see Boss.dropped_file_promises_dir()
            if (glfwCocoaPreserveDroppedFilePromises) {
                const char *promises_dir = glfwCocoaPreserveDroppedFilePromises(window);
                if (promises_dir && promises_dir[0]) call_boss(dropped_file_promises_dir, "s", promises_dir);
            }
#endif
            WINDOW_CALLBACK(
                on_drop,
                "OOii",
                global_state.drop_dest.data,
                Py_False,
                global_state.callback_os_window->last_drag_event.x,
                global_state.callback_os_window->last_drag_event.y);
            finish(true);
        }
    } else if (ret > 0) {
        _PyBytes_Resize(&chunk, ret);
        PyObject *data = chunk;
        RAII_PyObject(existing, PyDict_GetItemString(global_state.drop_dest.data, ev->mimes[0]));
        if (existing) {
            existing = Py_NewRef(existing); // because PyBytes_Concat steals a reference
            PyBytes_Concat(&existing, chunk);
            data = existing;
        }
        if (!data || PyDict_SetItemString(global_state.drop_dest.data, ev->mimes[0], data) != 0) { finish(false); }
    } else {
        int posix_errno = -ret;
        WINDOW_CALLBACK(
            on_drop, "iOii", posix_errno, Py_False, global_state.callback_os_window->last_drag_event.x, global_state.callback_os_window->last_drag_event.y);
        finish(false);
    }
#undef finish
}

void
register_mimes_for_drop(OSWindow *w, const char **mimes, size_t sz) {
    (void)w;
    (void)mimes;
    (void)sz;
#ifdef __APPLE__
    if (w->handle) glfwCocoaRegisterMIMETypes(w->handle, mimes, sz);
#endif
}

int
request_drop_data(OSWindow *w, id_type wid, const char *mime) {
    global_state.drop_dest.client_window_data_request = wid;
    if (w->handle) return glfwRequestDropData(w->handle, mime);
    return ENOENT;
}

static void
drop_dest_callback(GLFWwindow *window, GLFWDropEvent *ev) {
    if (!set_callback_window(window)) return;
    OSWindow *os_window = global_state.callback_os_window;
    Window *w = NULL;
    id_type wid = global_state.mouse_hover_in_window;
    bool is_kitty_ui_drag = false;
    for (size_t i = 0; i < ev->num_mimes; i++) {
        if (is_droppable_mime(ev->mimes[i]) >= TAB_DRAG_MIME_NUMBER) {
            is_kitty_ui_drag = true;
            break;
        }
    }
    bool is_client_drop = !is_kitty_ui_drag && wid && (w = window_for_window_id(wid)) && w->drop.wanted;
    switch (ev->type) {
        case GLFW_DROP_ENTER:
        case GLFW_DROP_MOVE:
            global_state.drop_dest.drop_has_happened = false;
            global_state.drop_dest.os_window_id = os_window->id;
            on_mouse_position_update(ev->xpos, ev->ypos);
            os_window->last_drag_event.x = (int)os_window->mouse_x;
            os_window->last_drag_event.y = (int)os_window->mouse_y;
            // Re-evaluate which kitty window is now under the cursor after the
            // position update, so that drag enter/leave events are sent to the
            // correct kitty window when the drag crosses a kitty window boundary
            // within the same OS window.
            wid = global_state.mouse_hover_in_window;
            w = wid ? window_for_window_id(wid) : NULL;
            is_client_drop = !is_kitty_ui_drag && wid && w && w->drop.wanted;
            global_state.drop_dest.allowed_ops = ev->operation.source_actions;
            if (is_client_drop) {
                drop_move_on_child(w, ev->mimes, ev->num_mimes, false);
                ev->num_mimes = drop_update_mimes(w, ev->mimes, ev->num_mimes);
                ev->operation.allowed = w->drop.accepted_operation;
                ev->operation.preferred = w->drop.accepted_operation;
                return;
            }
            call_boss(
                on_drop_move, "KiiOO", os_window->id, os_window->last_drag_event.x, os_window->last_drag_event.y, ev->from_self ? Py_True : Py_False, Py_False);
            /* fallthrough */
        case GLFW_DROP_STATUS_UPDATE:
            if (is_client_drop) {
                ev->num_mimes = drop_update_mimes(w, ev->mimes, ev->num_mimes);
                ev->operation.allowed = w->drop.accepted_operation;
                ev->operation.preferred = w->drop.accepted_operation;
            } else {
                update_allowed_mimes_for_drop(ev);
                if (ev->num_mimes == 0) zero_at_ptr(&ev->operation);
                else if (is_kitty_ui_drag) {
                    ev->operation.preferred = GLFW_DRAG_OPERATION_MOVE;
                    ev->operation.allowed = GLFW_DRAG_OPERATION_MOVE;
                } else {
                    ev->operation.preferred = GLFW_DRAG_OPERATION_MOVE;
                    ev->operation.allowed = GLFW_DRAG_OPERATION_MOVE | GLFW_DRAG_OPERATION_COPY;
                }
            }
            break;
        case GLFW_DROP_LEAVE:
            global_state.drop_dest.os_window_id = 0;
            for (size_t tc = 0; tc < os_window->num_tabs; tc++) {
                Tab *t = os_window->tabs + tc;
                for (size_t i = 0; i < t->num_windows; i++) {
                    Window *w = t->windows + i;
                    if (w->drop.hovered) drop_left_child(w);
                }
            }
            call_boss(
                on_drop_move, "KiiOO", os_window->id, os_window->last_drag_event.x, os_window->last_drag_event.y, ev->from_self ? Py_True : Py_False, Py_True);
            break;
        case GLFW_DROP_DROP:
            if (w && OPT(focus_follows_mouse).on_drop) { call_boss(set_active_window, "KO", w->id, Py_True); }
            Py_CLEAR(global_state.drop_dest.data);
            global_state.drop_dest.drop_has_happened = true;
            global_state.drop_dest.client_window_data_request = 0;
            global_state.drop_dest.os_window_id = os_window->id;
            if (is_client_drop) {
                drop_move_on_child(w, ev->mimes, ev->num_mimes, true);
                ev->num_mimes = 0; // we wait for the client to request MIMEs
            } else {
                if (ev->from_self && !global_state.drag_source.from_window) {
                    PyObject *data = global_state.drag_source.drag_data ? global_state.drag_source.drag_data : global_state.drop_dest.self_drag_data;
                    if (data) {
                        global_state.drag_source.was_dropped = true;
                        WINDOW_CALLBACK(
                            on_drop,
                            "OOii",
                            data,
                            Py_True,
                            global_state.callback_os_window->last_drag_event.x,
                            global_state.callback_os_window->last_drag_event.y);
                    } else log_error("Got a drop from self but drag_source.drag_data is NULL");
                    Py_CLEAR(global_state.drop_dest.self_drag_data);
                    ev->finish_drop(window, GLFW_DRAG_OPERATION_COPY);
                    break;
                }
                update_allowed_mimes_for_drop(ev);
                ev->num_mimes = remove_duplicate_mimes(ev->mimes, ev->num_mimes);
                global_state.drop_dest.num_left = ev->num_mimes;
                if (!global_state.drop_dest.num_left || !(global_state.drop_dest.data = PyDict_New())) { ev->finish_drop(window, GLFW_DRAG_OPERATION_GENERIC); }
            }
            break;
        case GLFW_DROP_DATA_AVAILABLE:
            if (global_state.drop_dest.client_window_data_request) {
                if ((w = window_for_window_id(global_state.drop_dest.client_window_data_request))) {
                    if (w->drop.getting_data_for_mime && strcmp(w->drop.getting_data_for_mime, ev->mimes[0]) == 0) {
                        // One chunk of a stream: DATA_AVAILABLE repeats until all of the data is read
                        char buf[3072];
                        ssize_t ret = ev->read_data(window, ev, buf, sizeof(buf));
                        drop_dispatch_data(w, ev->mimes[0], buf, ret);
                        if (ret < 0) ev->finish_drop(window, GLFW_DRAG_OPERATION_GENERIC);
                    }
                }
            } else {
                if (!global_state.drop_dest.data) ev->finish_drop(window, GLFW_DRAG_OPERATION_GENERIC);
                else read_drop_data(window, ev);
            }
            break;
    }
}

void
request_drop_status_update(OSWindow *osw) {
    if (osw && osw->handle && !global_state.drop_dest.drop_has_happened && global_state.drop_dest.os_window_id == osw->id) {
        glfwRequestDropUpdate(osw->handle);
    }
}

static void
application_close_requested_callback(int flags) {
    if (flags & GLFW_APPLICATION_CLOSE_LOGOUT) {
        global_state.logout_quit.requested = true;
        global_state.logout_quit.at = monotonic();
    }
    if (flags & GLFW_APPLICATION_CLOSE_FATAL_ERROR) {
        global_state.quit_request = IMPERATIVE_CLOSE_REQUESTED;
        global_state.quit_cause = QUIT_CAUSE_FATAL_ERROR;
        global_state.has_pending_closes = true;
        request_tick_callback();
    } else {
        if (global_state.quit_request == NO_CLOSE_REQUESTED) {
            global_state.quit_cause = (flags & GLFW_APPLICATION_CLOSE_LOGOUT) ? QUIT_CAUSE_LOGOUT : QUIT_CAUSE_OS_REQUEST;
            global_state.has_pending_closes = true;
            global_state.quit_request = CONFIRMABLE_CLOSE_REQUESTED;
            request_tick_callback();
        }
    }
}

#define ds (global_state.drag_source)

void
free_drag_source(void) {
    if (ds.accepted_mime_type) free(ds.accepted_mime_type);
    Py_CLEAR(ds.drag_data);
    Py_CLEAR(ds.thumbnails);
    zero_at_ptr(&ds);
}

void
cancel_current_drag_source(void) {
    if (!ds.from_os_window) return;
    OSWindow *w = os_window_for_id(ds.from_os_window);
    if (!w || !w->handle) return;
    glfwStartDrag(w->handle, NULL, 0, NULL, -3, false);
}

static void
drag_source_callback(GLFWwindow *window UNUSED, GLFWDragEvent *ev) {
#define finish                                                                           \
    {                                                                                    \
        call_boss(                                                                       \
            on_drag_source_finished,                                                     \
            "OOsiOOO",                                                                   \
            ds.was_dropped && !global_state.drop_dest.os_window_id ? Py_True : Py_False, \
            ds.was_canceled ? Py_True : Py_False,                                        \
            ds.accepted_mime_type ? ds.accepted_mime_type : "",                          \
            ds.action,                                                                   \
            ds.drag_data ? ds.drag_data : Py_None,                                       \
            ds.needs_toplevel_on_wayland ? Py_True : Py_False,                           \
            ds.was_dropped && global_state.drop_dest.os_window_id ? Py_True : Py_False); \
        free_drag_source();                                                              \
    }
    Window *w = NULL;
    bool is_client_drag = false;
    if (ds.from_window && (w = window_for_window_id(ds.from_window)) && w->drag_source.state) { is_client_drag = true; }
    // On Wayland, when compositor doesn't support top level drag protocol we get
    // a drop event for what is either a cancel or a drop on something that
    // does not accept the drop. In both of these cases we need to send the
    // client a drop cancel.
    GLFWDragEventType t = ev->type;
    if (is_client_drag && ev->drop_maybe_a_cancel) t = GLFW_DRAG_CANCELLED;

    switch (t) {
        case GLFW_DRAG_DATA_REQUEST:
            if (is_client_drag) {
                ev->err_num = 0;
                if (ev->data_sz) {
                    ev->err_num = drag_free_data(w, ev->mime_type, ev->data, ev->data_sz);
                } else {
                    ev->data = drag_get_data(w, ev->mime_type, &ev->data_sz, &ev->err_num);
                }
            } else ev->err_num = ENOENT;
            break;
        case GLFW_DRAG_ACCEPTED:
            free(ds.accepted_mime_type);
            ds.accepted_mime_type = ev->mime_type ? strdup(ev->mime_type) : NULL;
            if (is_client_drag) drag_notify(w, DRAG_NOTIFY_ACCEPTED);
            break;
        case GLFW_DRAG_ACTION_CHANGED:
            ds.action = ev->action;
            if (is_client_drag) drag_notify(w, DRAG_NOTIFY_ACTION_CHANGED);
            break;
        case GLFW_DRAG_DROPPED:
            ds.was_dropped = true;
            // On Wayland, we cant trust the value of ev->action as it is zero
            // when dropping outside any application which is a case we want to
            // handle.
            if (is_client_drag) {
                drag_notify(w, DRAG_NOTIFY_DROPPED);
            } else {
                if (global_state.drop_dest.os_window_id && ds.drag_data) {
                    Py_CLEAR(global_state.drop_dest.self_drag_data);
                    global_state.drop_dest.self_drag_data = Py_NewRef(ds.drag_data);
                }
                finish;
            }
            break;
        case GLFW_DRAG_CANCELLED:
            ds.was_canceled = true;
            /* fallthrough */
        case GLFW_DRAG_FINSHED:
            if (is_client_drag) drag_notify(w, DRAG_NOTIFY_FINISHED);
            finish break;
    }
#undef finish
}
#undef ds

int
notify_drag_data_ready(id_type os_window_id, const char *mime_type, const char *data, size_t data_sz, int type) {
    OSWindow *w = os_window_for_id(os_window_id);
    if (w && w->handle) {
        GLFWDragSourceItem item = {.mime_type = mime_type, .optional_data = data, .data_size = data_sz, .type = type};
        return glfwStartDrag(w->handle, &item, 1, NULL, -1, false);
    }
    return ENOENT;
}

static char *
get_current_selection(void) {
    if (!global_state.boss) return NULL;
    PyObject *ret = PyObject_CallMethod(global_state.boss, "get_active_selection", NULL);
    if (!ret) {
        PyErr_Print();
        return NULL;
    }
    char *ans = NULL;
    if (PyUnicode_Check(ret)) ans = strdup(PyUnicode_AsUTF8(ret));
    Py_DECREF(ret);
    return ans;
}

static bool
has_current_selection(void) {
    if (!global_state.boss) return false;
    PyObject *ret = PyObject_CallMethod(global_state.boss, "has_active_selection", NULL);
    if (!ret) {
        PyErr_Print();
        return false;
    }
    bool ans = ret == Py_True;
    Py_DECREF(ret);
    return ans;
}

void prepare_ime_position_update_event(OSWindow *osw, Window *w, Screen *screen, GLFWIMEUpdateEvent *ev);

static Screen *
screen_for_focused_window(GLFWwindow *glfw_window, OSWindow **osw_out, Window **w_out) {
    OSWindow *osw = os_window_for_glfw_window(glfw_window);
    if (!osw || !osw->is_focused || osw->active_tab >= osw->num_tabs) return NULL;
    Tab *tab = osw->tabs + osw->active_tab;
    if (tab->active_window >= tab->num_windows) return NULL;
    Window *w = tab->windows + tab->active_window;
    if (!w->render_data.screen) return NULL;
    if (osw_out) *osw_out = osw;
    if (w_out) *w_out = w;
    return w->render_data.screen;
}

#ifdef __APPLE__
static bool
cocoa_edit_action(GLFWwindow *glfw_window, GLFWEditAction edit_action, bool perform) {
    Screen *screen = screen_for_focused_window(glfw_window, NULL, NULL);
    if (!screen) return false;
    const SelectionAction action = edit_action == GLFW_EDIT_CUT ? SELECTION_ACTION_CUT : SELECTION_ACTION_SELECT_ALL;
    if (perform) return screen_send_selection_action(screen, action);
    return (screen->selection_actions & action) != 0;
}
#endif

static bool
get_ime_cursor_position(GLFWwindow *glfw_window, GLFWIMEUpdateEvent *ev) {
    OSWindow *osw;
    Window *w;
    Screen *screen = screen_for_focused_window(glfw_window, &osw, &w);
    if (!screen) return false;
    prepare_ime_position_update_event(osw, w, screen, ev);
    return true;
}

static bool
get_ime_text_around_cursor(GLFWwindow *glfw_window, GLFWIMETextAroundCursor *output) {
    Screen *screen = screen_for_focused_window(glfw_window, NULL, NULL);
    if (!screen) return false;
    return screen_ime_text_around_cursor(screen, &output->before, &output->after);
}


#ifdef __APPLE__
static bool
apple_url_open_callback(const char *url) {
    set_cocoa_pending_action(LAUNCH_URLS, url);
    return true;
}


bool
draw_window_title(
    double font_sz_pts UNUSED,
    double ydpi UNUSED,
    const char *text,
    color_type fg,
    color_type bg,
    uint8_t *output_buf,
    size_t width,
    size_t height,
    size_t *actual_width) {
    // Stripping escape codes never lengthens the text, so a buffer the size of text holds it all
    const size_t bufsz = strlen(text) + 1;
    RAII_ALLOC(char, buf, malloc(bufsz));
    if (!buf) return false;
    strip_csi_(text, buf, bufsz);
    if (actual_width) {
        size_t text_w = cocoa_text_width_for_single_line(buf, height);
        if (text_w > 0 && text_w < width) width = text_w;
        *actual_width = width;
    }
    return cocoa_render_line_of_text(buf, fg, bg, output_buf, width, height);
}


uint8_t *
draw_single_ascii_char(const char ch, size_t *result_width, size_t *result_height) {
    uint8_t *ans = render_single_ascii_char_as_mask(ch, result_width, result_height);
    if (PyErr_Occurred()) PyErr_Print();
    return ans;
}

#else

static FreeTypeRenderCtx bold_render_ctx = NULL, normal_render_ctx = NULL;

static FreeTypeRenderCtx
freetype_render_ctx(bool bold) {
    FreeTypeRenderCtx *which = bold ? &bold_render_ctx : &normal_render_ctx;
    if (!*which) {
        *which = create_freetype_render_context(NULL, bold, false);
        if (!*which) {
            if (PyErr_Occurred()) PyErr_Print();
            return NULL;
        }
    }
    return *which;
}

static FreeTypeRenderCtx csd_title_render_ctx = NULL;
static struct {
    char *family; // allocated to fit, the font the context above was created for
    bool bold, italic, initialized;
} csd_title_render_ctx_key;

static FreeTypeRenderCtx
csd_title_render_ctx_for(const GLFWTitlebarFont *font) {
    const char *family = font->family ? font->family : "";
    if (csd_title_render_ctx_key.initialized && csd_title_render_ctx_key.bold == font->bold && csd_title_render_ctx_key.italic == font->italic &&
        strcmp(csd_title_render_ctx_key.family, family) == 0)
        return csd_title_render_ctx;
    // Remember failures as well, so as to not retry and report them on every redraw
    release_freetype_render_context(csd_title_render_ctx);
    csd_title_render_ctx = create_freetype_render_context(family[0] ? family : NULL, font->bold, font->italic);
    if (!csd_title_render_ctx && PyErr_Occurred()) PyErr_Print();
    free(csd_title_render_ctx_key.family);
    // Out of memory leaves the key unset, so the context is made again on the next redraw
    csd_title_render_ctx_key.family = strdup(family);
    csd_title_render_ctx_key.bold = font->bold;
    csd_title_render_ctx_key.italic = font->italic;
    csd_title_render_ctx_key.initialized = csd_title_render_ctx_key.family != NULL;
    return csd_title_render_ctx;
}

static bool
draw_text_callback(
    GLFWwindow *window,
    const char *text,
    uint32_t fg,
    uint32_t bg,
    uint8_t *output_buf,
    size_t width,
    size_t height,
    float x_offset,
    float y_offset,
    size_t right_margin,
    bool is_single_glyph) {
    // Used only to render the title in Wayland client side decorations
    if (!set_callback_window(window)) return false;
    double xdpi, ydpi;
    get_window_dpi(window, &xdpi, &ydpi);
    const GLFWTitlebarFont font = glfwGetTitlebarFont();
    FreeTypeRenderCtx ctx = csd_title_render_ctx_for(&font);
    if (!ctx && !(ctx = freetype_render_ctx(true))) return false;
    // Limited to the titlebar in floating point, as the font size from the desktop has no upper bound
    const unsigned px_sz = (unsigned)fmin(round(font.point_size * ydpi / 72. * font.text_scale), (double)(height * 3 / 4));
    // Center the title
    size_t text_width = freetype_text_width_for_single_line(ctx, text, px_sz);
    size_t available = width > right_margin + (size_t)x_offset ? width - right_margin - (size_t)x_offset : 0;
    if (text_width < available) x_offset += (float)((available - text_width) / 2.);
    bool ok = render_single_line(ctx, text, px_sz, fg, bg, output_buf, width, height, x_offset, y_offset, right_margin, is_single_glyph);
    if (!ok && PyErr_Occurred()) PyErr_Print();
    return ok;
}

bool
draw_window_title(
    double font_sz_pts, double ydpi, const char *text, color_type fg, color_type bg, uint8_t *output_buf, size_t width, size_t height, size_t *actual_width) {
    FreeTypeRenderCtx ctx;
    if (!(ctx = freetype_render_ctx(false))) return false;
    // Stripping escape codes never lengthens the text, so a buffer the size of text holds it all
    const size_t bufsz = strlen(text) + 1;
    RAII_ALLOC(char, buf, malloc(bufsz));
    if (!buf) return false;
    strip_csi_(text, buf, bufsz);
    unsigned px_sz = (unsigned)(font_sz_pts * ydpi / 72.);
    px_sz = MIN(px_sz, 3 * height / 4);
    if (actual_width) {
        size_t text_w = freetype_text_width_for_single_line(ctx, buf, px_sz);
        if (text_w > 0 && text_w < width) width = text_w;
        *actual_width = width;
    }
#define RGB2BGR(x) (x & 0xFF000000) | ((x & 0xFF0000) >> 16) | (x & 0x00FF00) | ((x & 0x0000FF) << 16)
    bool ok = render_single_line(ctx, buf, px_sz, RGB2BGR(fg), RGB2BGR(bg), output_buf, width, height, 0, 0, 0, false);
#undef RGB2BGR
    if (!ok && PyErr_Occurred()) PyErr_Print();
    return ok;
}

uint8_t *
draw_single_ascii_char(const char ch, size_t *result_width, size_t *result_height) {
    FreeTypeRenderCtx ctx;
    if (!(ctx = freetype_render_ctx(true))) return false;
    uint8_t *ans = render_single_ascii_char_as_mask(ctx, ch, result_width, result_height);
    if (PyErr_Occurred()) PyErr_Print();
    return ans;
}
#endif
// }}}

static void
set_glfw_mouse_cursor(GLFWwindow *w, GLFWCursorShape shape) {
    if (!cursors[shape].initialized) {
        cursors[shape].initialized = true;
        cursors[shape].glfw = glfwCreateStandardCursor(shape);
    }
    if (cursors[shape].glfw) glfwSetCursor(w, cursors[shape].glfw);
}

static void apply_image_cursor(GLFWwindow *w);

static void
set_glfw_mouse_pointer_shape_in_window(GLFWwindow *w, MouseShape type) {
    switch (type) {
        case INVALID_POINTER: break;
        case IMAGE_POINTER: apply_image_cursor(w); break; // recorded by set_mouse_cursor_image()
        /* start enum to glfw (auto generated by gen-key-constants.py do not edit) */
        case DEFAULT_POINTER: set_glfw_mouse_cursor(w, GLFW_DEFAULT_CURSOR); break;
        case TEXT_POINTER: set_glfw_mouse_cursor(w, GLFW_TEXT_CURSOR); break;
        case POINTER_POINTER: set_glfw_mouse_cursor(w, GLFW_POINTER_CURSOR); break;
        case HELP_POINTER: set_glfw_mouse_cursor(w, GLFW_HELP_CURSOR); break;
        case WAIT_POINTER: set_glfw_mouse_cursor(w, GLFW_WAIT_CURSOR); break;
        case PROGRESS_POINTER: set_glfw_mouse_cursor(w, GLFW_PROGRESS_CURSOR); break;
        case CROSSHAIR_POINTER: set_glfw_mouse_cursor(w, GLFW_CROSSHAIR_CURSOR); break;
        case CELL_POINTER: set_glfw_mouse_cursor(w, GLFW_CELL_CURSOR); break;
        case VERTICAL_TEXT_POINTER: set_glfw_mouse_cursor(w, GLFW_VERTICAL_TEXT_CURSOR); break;
        case MOVE_POINTER: set_glfw_mouse_cursor(w, GLFW_MOVE_CURSOR); break;
        case E_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_E_RESIZE_CURSOR); break;
        case NE_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_NE_RESIZE_CURSOR); break;
        case NW_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_NW_RESIZE_CURSOR); break;
        case N_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_N_RESIZE_CURSOR); break;
        case SE_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_SE_RESIZE_CURSOR); break;
        case SW_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_SW_RESIZE_CURSOR); break;
        case S_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_S_RESIZE_CURSOR); break;
        case W_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_W_RESIZE_CURSOR); break;
        case EW_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_EW_RESIZE_CURSOR); break;
        case NS_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_NS_RESIZE_CURSOR); break;
        case NESW_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_NESW_RESIZE_CURSOR); break;
        case NWSE_RESIZE_POINTER: set_glfw_mouse_cursor(w, GLFW_NWSE_RESIZE_CURSOR); break;
        case ZOOM_IN_POINTER: set_glfw_mouse_cursor(w, GLFW_ZOOM_IN_CURSOR); break;
        case ZOOM_OUT_POINTER: set_glfw_mouse_cursor(w, GLFW_ZOOM_OUT_CURSOR); break;
        case ALIAS_POINTER: set_glfw_mouse_cursor(w, GLFW_ALIAS_CURSOR); break;
        case COPY_POINTER: set_glfw_mouse_cursor(w, GLFW_COPY_CURSOR); break;
        case NOT_ALLOWED_POINTER: set_glfw_mouse_cursor(w, GLFW_NOT_ALLOWED_CURSOR); break;
        case NO_DROP_POINTER: set_glfw_mouse_cursor(w, GLFW_NO_DROP_CURSOR); break;
        case GRAB_POINTER: set_glfw_mouse_cursor(w, GLFW_GRAB_CURSOR); break;
        case GRABBING_POINTER:
            set_glfw_mouse_cursor(w, GLFW_GRABBING_CURSOR);
            break;
            /* end enum to glfw */
    }
}

static struct {
    GLFWcursor *glfw;
    id_type window_id, image;
    uint64_t frame;  // the version of the image, see grman_image_version()
    PointerImage spec;
} image_cursor = {0};

// The image a screen asked for as its pointer, recorded by
// set_mouse_cursor_image() and shown only if the pointer shape finally chosen
// for the event is IMAGE_POINTER, so that a shape chosen after it, such as the
// hand over a link, does not fight it. Holds a reference to the screen.
static struct {
    Screen *screen;
    PointerImage spec;
} recorded_image_cursor = {0};

void
set_mouse_cursor(MouseShape type) {
    // Headless mock OS windows have no native cursor.
    if (global_state.callback_os_window && global_state.callback_os_window->handle) {
        GLFWwindow *w = (GLFWwindow *)global_state.callback_os_window->handle;
        set_glfw_mouse_pointer_shape_in_window(w, type);
    }
    Py_CLEAR(recorded_image_cursor.screen);
}

void
set_mouse_cursor_image(Screen *screen, const PointerImage *spec) {
    // show a graphics protocol image as the pointer, see docs/pointer-shapes.rst
    if (!global_state.callback_os_window || !global_state.callback_os_window->handle) return;
    Py_XSETREF(recorded_image_cursor.screen, (Screen *)Py_NewRef(screen));
    recorded_image_cursor.spec = *spec;
}

static void
apply_image_cursor(GLFWwindow *w) {
    Screen *screen = recorded_image_cursor.screen;
    if (screen) {
        const PointerImage *spec = &recorded_image_cursor.spec;
        id_type image;
        uint64_t frame;
        if (!grman_image_version(screen->grman, spec->image_id, &image, &frame)) return;
        if (!image_cursor.glfw || image_cursor.window_id != screen->window_id || image_cursor.image != image || image_cursor.frame != frame ||
            image_cursor.spec.image_id != spec->image_id || image_cursor.spec.xhot != spec->xhot || image_cursor.spec.yhot != spec->yhot) {
            uint32_t width, height;
            uint8_t *pixels = grman_image_rgba(screen->grman, spec->image_id, &width, &height);
            if (!pixels) return;
            GLFWimage img = {.width = width, .height = height, .pixels = pixels};
            GLFWcursor *c = glfwCreateCursorForWindow(w, &img, spec->xhot, spec->yhot);
            free(pixels);
            if (!c) return;
            if (image_cursor.glfw) glfwDestroyCursor(image_cursor.glfw);
            image_cursor.glfw = c;
            image_cursor.window_id = screen->window_id;
            image_cursor.image = image;
            image_cursor.frame = frame;
            image_cursor.spec = *spec;
        }
    }
    if (image_cursor.glfw) glfwSetCursor(w, image_cursor.glfw);
}

static GLFWimage logo = {0};

static PyObject *
set_default_window_icon(PyObject UNUSED *self, PyObject *args) {
    size_t sz;
    unsigned int width, height;
    const char *path;
    uint8_t *data;
    if (!PyArg_ParseTuple(args, "s", &path)) return NULL;
    if (png_path_to_bitmap(path, &data, &width, &height, &sz)) {
#ifndef __APPLE__
        if (!global_state.is_wayland && (width > 128 || height > 128)) {
            return PyErr_Format(
                PyExc_ValueError,
                "The window icon is too large (%dx%d). On X11 max window icon size is: 128x128. Create a file called ~/.config/kitty.app-128.png containing a "
                "128x128 image to use as the window icon on X11.",
                width,
                height);
        }
#endif
        logo.width = width;
        logo.height = height;
        logo.pixels = data;
    }
    Py_RETURN_NONE;
}

static PyObject *
set_os_window_icon(PyObject UNUSED *self, PyObject *args) {
    size_t sz;
    unsigned int width, height;
    PyObject *what = NULL;
    uint8_t *data;
    unsigned long long id;
    if (!PyArg_ParseTuple(args, "K|O", &id, &what)) return NULL;
    OSWindow *os_window = os_window_for_id(id);
    if (!os_window) {
        PyErr_Format(PyExc_KeyError, "No OS Window with id: %llu", id);
        return NULL;
    }
    if (os_window->is_layer_shell && global_state.is_wayland) Py_RETURN_NONE;
    if (!what || what == Py_None) {
        glfwSetWindowIcon(os_window->handle, 0, NULL);
        Py_RETURN_NONE;
    }
    if (PyUnicode_Check(what)) {
        const char *path = PyUnicode_AsUTF8(what);
        if (png_path_to_bitmap(path, &data, &width, &height, &sz)) {
            GLFWimage img = {.pixels = data, .width = width, .height = height};
            glfwSetWindowIcon(os_window->handle, 1, &img);
            free(data);
        } else {
            PyErr_Format(PyExc_ValueError, "%s is not a valid PNG image", path);
            return NULL;
        }
        Py_RETURN_NONE;
    }
    RAII_PY_BUFFER(buf);
    if (!PyArg_ParseTuple(args, "Ky*", &id, &buf)) return NULL;
    if (png_from_data(buf.buf, buf.len, "<data>", &data, &width, &height, &sz)) {
        GLFWimage img = {.pixels = data, .width = width, .height = height};
        glfwSetWindowIcon(os_window->handle, 1, &img);
    } else {
        PyErr_Format(PyExc_ValueError, "The supplied data of %lu bytes is not a valid PNG image", (unsigned long)buf.len);
        return NULL;
    }
    Py_RETURN_NONE;
}


void *
make_os_window_context_current(OSWindow *w) {
    GLFWwindow *current_context = glfwGetCurrentContext();
    if (w->handle != current_context) {
        glfwMakeContextCurrent(w->handle);
        return current_context;
    }
    return NULL;
}

void
get_os_window_size(OSWindow *os_window, int *w, int *h, int *fw, int *fh) {
    if (w && h) glfwGetWindowSize(os_window->handle, w, h);
    if (fw && fh) glfwGetFramebufferSize(os_window->handle, fw, fh);
}

void
set_os_window_size(OSWindow *os_window, int x, int y) {
    glfwSetWindowSize(os_window->handle, x, y);
}

void
get_os_window_pos(OSWindow *os_window, int *x, int *y) {
    glfwGetWindowPos(os_window->handle, x, y);
}

void
set_os_window_pos(OSWindow *os_window, int x, int y) {
    glfwSetWindowPos(os_window->handle, x, y);
}

static void
dpi_from_scale(float xscale, float yscale, double *xdpi, double *ydpi) {
#ifdef __APPLE__
    const double factor = 72.0;
#else
    const double factor = 96.0;
#endif
    *xdpi = xscale * factor;
    *ydpi = yscale * factor;
}

static void
get_window_content_scale(GLFWwindow *w, float *xscale, float *yscale, double *xdpi, double *ydpi) {
    // if you change this function also change createSurface() in wl_window.c
    *xscale = 1;
    *yscale = 1;
    if (w) glfwGetWindowContentScale(w, xscale, yscale);
    else {
        GLFWmonitor *monitor = glfwGetPrimaryMonitor();
        if (monitor) glfwGetMonitorContentScale(monitor, xscale, yscale);
    }
    // check for zero, negative, NaN or excessive values of xscale/yscale
    if (*xscale <= 0.0001 || *xscale != *xscale || *xscale >= 24) *xscale = 1.0;
    if (*yscale <= 0.0001 || *yscale != *yscale || *yscale >= 24) *yscale = 1.0;
    dpi_from_scale(*xscale, *yscale, xdpi, ydpi);
}

static void
get_window_dpi(GLFWwindow *w, double *x, double *y) {
    float xscale, yscale;
    get_window_content_scale(w, &xscale, &yscale, x, y);
}

void
get_os_window_content_scale(OSWindow *os_window, double *xdpi, double *ydpi, float *xscale, float *yscale) {
    get_window_content_scale(os_window->handle, xscale, yscale, xdpi, ydpi);
}

static bool
do_toggle_fullscreen(OSWindow *w, unsigned int flags, bool restore_sizes) {
    int width, height, x, y;
    glfwGetWindowSize(w->handle, &width, &height);
    if (!global_state.is_wayland) glfwGetWindowPos(w->handle, &x, &y);
    bool was_maximized = glfwGetWindowAttrib(w->handle, GLFW_MAXIMIZED);
    if (glfwToggleFullscreen(w->handle, flags)) {
        w->before_fullscreen.is_set = true;
        w->before_fullscreen.w = width;
        w->before_fullscreen.h = height;
        w->before_fullscreen.x = x;
        w->before_fullscreen.y = y;
        w->before_fullscreen.was_maximized = was_maximized;
        return true;
    }
    if (w->before_fullscreen.is_set && restore_sizes) {
        glfwSetWindowSize(w->handle, w->before_fullscreen.w, w->before_fullscreen.h);
        if (!global_state.is_wayland) glfwSetWindowPos(w->handle, w->before_fullscreen.x, w->before_fullscreen.y);
        if (w->before_fullscreen.was_maximized) glfwMaximizeWindow(w->handle);
    }
    return false;
}

static bool
toggle_fullscreen_for_os_window(OSWindow *w) {
    if (!w || !w->handle) return false;
    if (native_ui_window_op(w, NATIVE_OP_TOGGLE_FULLSCREEN)) {
        bool ans = false;
        native_ui_window_query(w, NATIVE_QUERY_IS_FULLSCREEN, &ans);
        return ans;
    }
    if (!w->is_layer_shell) {
#ifdef __APPLE__
        if (!OPT(macos_traditional_fullscreen)) return do_toggle_fullscreen(w, 1, false);
        unsigned int flags = OPT(macos_fullscreen_ignore_safe_area_insets) ? 2u : 0u;
        return do_toggle_fullscreen(w, flags, true);
#endif
        return do_toggle_fullscreen(w, 0, true);
    }
    const GLFWLayerShellConfig *prev = glfwGetLayerShellConfig(w->handle);
    if (!prev) return false;
    GLFWLayerShellConfig lsc;
    memcpy(&lsc, prev, sizeof(lsc));
    if (prev->type == GLFW_LAYER_SHELL_OVERLAY || prev->type == GLFW_LAYER_SHELL_TOP) {
        if (prev->was_toggled_to_fullscreen) {
            lsc.edge = prev->previous.edge;
            lsc.requested_bottom_margin = prev->previous.requested_bottom_margin;
            lsc.requested_top_margin = prev->previous.requested_top_margin;
            lsc.requested_left_margin = prev->previous.requested_left_margin;
            lsc.requested_right_margin = prev->previous.requested_right_margin;
            lsc.was_toggled_to_fullscreen = false;
            glfwSetLayerShellConfig(w->handle, &lsc);
            return true;
        }
        lsc.edge = GLFW_EDGE_CENTER;
        lsc.previous.edge = prev->edge;
        lsc.previous.requested_right_margin = prev->requested_right_margin;
        lsc.previous.requested_left_margin = prev->requested_left_margin;
        lsc.previous.requested_top_margin = prev->requested_top_margin;
        lsc.previous.requested_bottom_margin = prev->requested_bottom_margin;
        lsc.requested_bottom_margin = 0;
        lsc.requested_top_margin = 0;
        lsc.requested_left_margin = 0;
        lsc.requested_right_margin = 0;
        lsc.was_toggled_to_fullscreen = true;
        glfwSetLayerShellConfig(w->handle, &lsc);
        return true;
    }
    return false;
}

bool
is_os_window_fullscreen(OSWindow *w) {
    unsigned int flags = 0;
    if (!w || !w->handle) return false;
    bool hosted_answer = false;
    if (native_ui_window_query(w, NATIVE_QUERY_IS_FULLSCREEN, &hosted_answer)) return hosted_answer;
    if (w->is_layer_shell) {
        const GLFWLayerShellConfig *c = glfwGetLayerShellConfig(w->handle);
        return c && c->was_toggled_to_fullscreen;
    }
#ifdef __APPLE__
    if (!OPT(macos_traditional_fullscreen)) flags = 1;
#endif
    return glfwIsFullscreen(w->handle, flags);
}

static bool
toggle_maximized_for_os_window(OSWindow *w) {
    bool maximized = false;
    if (w && native_ui_window_op(w, NATIVE_OP_TOGGLE_MAXIMIZED)) {
        native_ui_window_query(w, NATIVE_QUERY_IS_MAXIMIZED, &maximized);
        return maximized;
    }
    if (w && w->handle && !w->is_layer_shell) {
        if (glfwGetWindowAttrib(w->handle, GLFW_MAXIMIZED)) {
            glfwRestoreWindow(w->handle);
        } else {
            glfwMaximizeWindow(w->handle);
            maximized = true;
        }
    }
    return maximized;
}

static void
change_state_for_os_window(OSWindow *w, int state) {
    if (!w || !w->handle) return;
    if (w->hosted_in_native_window) {
        switch (state) {
            case WINDOW_MAXIMIZED: native_ui_window_op(w, NATIVE_OP_MAXIMIZE); break;
            case WINDOW_MINIMIZED: native_ui_window_op(w, NATIVE_OP_MINIMIZE); break;
            case WINDOW_FULLSCREEN:
                if (!is_os_window_fullscreen(w)) native_ui_window_op(w, NATIVE_OP_TOGGLE_FULLSCREEN);
                break;
            case WINDOW_NORMAL: native_ui_window_op(w, NATIVE_OP_RESTORE); break;
        }
        update_os_window_visibility_reports(w);
        return;
    }
    switch (state) {
        case WINDOW_MAXIMIZED:
            if (!w->is_layer_shell) glfwMaximizeWindow(w->handle);
            break;
        case WINDOW_MINIMIZED:
            if (!w->is_layer_shell) glfwIconifyWindow(w->handle);
            break;
        case WINDOW_FULLSCREEN:
            if (!is_os_window_fullscreen(w)) toggle_fullscreen_for_os_window(w);
            break;
        case WINDOW_NORMAL:
            if (is_os_window_fullscreen(w)) toggle_fullscreen_for_os_window(w);
            else if (!w->is_layer_shell) glfwRestoreWindow(w->handle);
            break;
        case WINDOW_HIDDEN: glfwHideWindow(w->handle); break;
    }
    update_os_window_visibility_reports(w);
}

#ifdef __APPLE__

static int
filter_option(int key UNUSED, int mods, unsigned int native_key UNUSED, unsigned long flags) {
    mods &= ~(GLFW_MOD_NUM_LOCK | GLFW_MOD_CAPS_LOCK);
    if ((mods == GLFW_MOD_ALT) || (mods == (GLFW_MOD_ALT | GLFW_MOD_SHIFT))) {
        if (OPT(macos_option_as_alt) == 3) return 1;
        if (cocoa_alt_option_key_pressed(flags)) return 1;
    }
    return 0;
}

static bool
on_application_reopen(int has_visible_windows) {
    if (cocoa_yield_reopen_to_other_instance()) return false;
    if (has_visible_windows) return true;
    set_cocoa_pending_action(NEW_OS_WINDOW, NULL);
    return false;
}

static bool
intercept_cocoa_fullscreen(GLFWwindow *w) {
    if (!set_callback_window(w)) return false;
    if (!OPT(macos_traditional_fullscreen)) {
        OSWindow *osw = global_state.callback_os_window;
        const bool is_fullscreen = is_os_window_fullscreen(osw);
        if (!is_fullscreen) {
            // Remember the geometry from before macOS makes the window fullscreen, as do_toggle_fullscreen() does
            glfwGetWindowSize(w, &osw->before_fullscreen.w, &osw->before_fullscreen.h);
            glfwGetWindowPos(w, &osw->before_fullscreen.x, &osw->before_fullscreen.y);
            osw->before_fullscreen.was_maximized = glfwGetWindowAttrib(w, GLFW_MAXIMIZED);
            osw->before_fullscreen.is_set = true;
        }
        // In non traditional fullscreen macOS forces the window to opaque
        osw->background_opacity.os_forces_opaque = !is_fullscreen;
        return false;
    }
    // macOS Split View uses Cocoa fullscreen internally, so the window
    // can end up with NSWindowStyleMaskFullScreen set even when
    // macos_traditional_fullscreen is enabled. Redirecting to traditional
    // fullscreen would crash in setStyleMask: (see #9572).
    if (glfwIsFullscreen(w, 1)) {
        global_state.callback_os_window->background_opacity.os_forces_opaque = false;
        return false;
    }
    toggle_fullscreen_for_os_window(global_state.callback_os_window);
    global_state.callback_os_window = NULL;
    return true;
}
#endif

static void
init_window_chrome_state(WindowChromeState *s, color_type active_window_bg, float background_opacity) {
    zero_at_ptr(s);
    const bool should_blur = background_opacity < 1.f && OPT(background_blur) > 0;
#define SET_TCOL(val)                               \
    s->use_system_color = false;                    \
    switch (val & 0xff) {                           \
        case 0:                                     \
            s->use_system_color = true;             \
            s->color = active_window_bg;            \
            break;                                  \
        case 1: s->color = active_window_bg; break; \
        default: s->color = val >> 8; break;        \
    }

#ifdef __APPLE__
    if (OPT(macos_titlebar_color) < 0) {
        s->use_system_color = true;
        s->system_color = -OPT(macos_titlebar_color);
    } else {
        unsigned long val = OPT(macos_titlebar_color);
        SET_TCOL(val);
    }
    s->macos_colorspace = OPT(macos_colorspace);
    s->resizable = OPT(macos_window_resizable);
#else
    if (global_state.is_wayland) { SET_TCOL(OPT(wayland_titlebar_color)); }
#endif
    s->background_blur = should_blur ? OPT(background_blur) : 0;
    s->hide_window_decorations = OPT(hide_window_decorations);
    s->show_title_in_titlebar = (OPT(macos_show_window_title_in) & WINDOW) != 0;
    s->background_opacity = background_opacity;
}

static void
apply_window_chrome_state(GLFWwindow *w, WindowChromeState new_state, int width, int height, bool window_decorations_changed) {
#ifdef __APPLE__
    glfwCocoaSetWindowChrome(
        w,
        new_state.color,
        new_state.use_system_color,
        new_state.system_color,
        new_state.background_blur,
        new_state.hide_window_decorations,
        new_state.show_title_in_titlebar,
        new_state.macos_colorspace,
        new_state.background_opacity,
        new_state.resizable);
    // Need to resize the window again after hiding decorations or title bar to take up screen space
    if (window_decorations_changed) glfwSetWindowSize(w, width, height);
#else
    if (global_state.is_wayland && glfwWaylandSetTitlebarHidden) {
        bool titlebar_only = (new_state.hide_window_decorations & 2) != 0;
        glfwWaylandSetTitlebarHidden(w, titlebar_only);
    }
    if (window_decorations_changed) {
        bool hide_window_decorations = new_state.hide_window_decorations & 1;
        glfwSetWindowAttrib(w, GLFW_DECORATED, !hide_window_decorations);
        glfwSetWindowSize(w, width, height);
    }
    glfwSetWindowBlur(w, new_state.background_blur);
    if (global_state.is_wayland) {
        if (glfwWaylandSetTitlebarColor) glfwWaylandSetTitlebarColor(w, new_state.color, new_state.use_system_color);
    }
#endif
}

void
set_os_window_chrome(OSWindow *w) {
    if (!w->handle || w->is_layer_shell) return;
    color_type bg = os_window_background(w);
    if (w->num_tabs > w->active_tab) {
        Tab *tab = w->tabs + w->active_tab;
        if (tab->num_windows > tab->active_window) {
            Window *window = tab->windows + tab->active_window;
            ColorProfile *c;
            if (window->render_data.screen && (c = window->render_data.screen->color_profile)) {
                bg = colorprofile_to_color(c, c->overridden.default_bg, c->configured.default_bg).rgb;
            }
        }
    }

    WindowChromeState new_state;
    init_window_chrome_state(&new_state, bg, effective_os_window_alpha(w));
    if (memcmp(&new_state, &w->last_window_chrome, sizeof(WindowChromeState)) != 0) {
        int width, height;
        glfwGetWindowSize(w->handle, &width, &height);
        bool window_decorations_changed = new_state.hide_window_decorations != w->last_window_chrome.hide_window_decorations;
        apply_window_chrome_state(w->handle, new_state, width, height, window_decorations_changed);
        w->last_window_chrome = new_state;
    }
}

static PyObject *
native_window_handle(GLFWwindow *w) {
#ifdef __APPLE__
    void *ans = glfwGetCocoaWindow(w);
    return PyLong_FromVoidPtr(ans);
#endif
    if (glfwGetX11Window) return PyLong_FromUnsignedLong(glfwGetX11Window(w));
    return Py_None;
}

static PyObject *edge_spacing_func = NULL;

static double
edge_spacing(GLFWEdge which) {
    const char *edge = "top";
    switch (which) {
        case GLFW_EDGE_TOP: edge = "top"; break;
        case GLFW_EDGE_BOTTOM: edge = "bottom"; break;
        case GLFW_EDGE_LEFT: edge = "left"; break;
        case GLFW_EDGE_RIGHT: edge = "right"; break;
        case GLFW_EDGE_CENTER:
        case GLFW_EDGE_NONE:
        case GLFW_EDGE_CENTER_SIZED: return 0;
    }
    if (!edge_spacing_func) {
        log_error("Attempt to call edge_spacing() without first setting edge_spacing_func");
        return 100;
    }
    RAII_PyObject(ret, PyObject_CallFunction(edge_spacing_func, "s", edge));
    if (!ret) {
        PyErr_Print();
        return 100;
    }
    if (!PyFloat_Check(ret)) {
        log_error("edge_spacing_func() return something other than a float");
        return 100;
    }
    return PyFloat_AsDouble(ret);
}

static void
calculate_layer_shell_window_size(
    GLFWwindow *window,
    float xscale,
    float yscale,
    unsigned *cell_width,
    unsigned *cell_height,
    double *left_edge_spacing,
    double *top_edge_spacing,
    double *right_edge_spacing,
    double *bottom_edge_spacing) {
    OSWindow *os_window = os_window_for_glfw_window(window);
    double xdpi, ydpi;
    dpi_from_scale(xscale, yscale, &xdpi, &ydpi);
    FONTS_DATA_HANDLE fonts_data = load_fonts_data(os_window ? os_window->fonts_data->font_sz_in_pts : OPT(font_size), xdpi, ydpi, os_window ? os_window->font_set : 0);
    *cell_width = fonts_data->fcm.cell_width;
    *cell_height = fonts_data->fcm.cell_height;
    double x_factor = xdpi / 72., y_factor = ydpi / 72.;
    *left_edge_spacing = edge_spacing(GLFW_EDGE_LEFT) * x_factor;
    *top_edge_spacing = edge_spacing(GLFW_EDGE_TOP) * y_factor;
    *right_edge_spacing = edge_spacing(GLFW_EDGE_RIGHT) * x_factor;
    *bottom_edge_spacing = edge_spacing(GLFW_EDGE_BOTTOM) * y_factor;
}

static PyObject *
layer_shell_config_to_python(const GLFWLayerShellConfig *c) {
    RAII_PyObject(ans, PyDict_New());
    if (!ans) return ans;
#define fl(x) PyLong_FromLong((long)x)
#define fu(x) PyLong_FromUnsignedLong((unsigned long)x)
#define b(x) Py_NewRef(x ? Py_True : Py_False)
#define A(attr, convert)                   \
    RAII_PyObject(attr, convert(c->attr)); \
    if (!attr) return NULL;                \
    if (PyDict_SetItemString(ans, #attr, attr) != 0) return NULL;
    A(type, fl);
    A(output_name, PyUnicode_FromString);
    A(edge, fl);
    A(focus_policy, fl);
    A(x_size_in_cells, fu);
    A(y_size_in_cells, fu);
    A(x_size_in_pixels, fu);
    A(y_size_in_pixels, fu);
    A(requested_top_margin, fl);
    A(requested_left_margin, fl);
    A(requested_bottom_margin, fl);
    A(requested_right_margin, fl);
    A(requested_exclusive_zone, fl);
    A(hide_on_focus_loss, b)
    A(override_exclusive_zone, b);
#undef A
#undef fl
#undef fu
#undef b
    return Py_NewRef(ans);
}

static bool
layer_shell_config_from_python(PyObject *p, GLFWLayerShellConfig *ans) {
    memset(ans, 0, sizeof(GLFWLayerShellConfig));
    ans->size_callback = calculate_layer_shell_window_size;
#define A(attr, type_check, convert)                                        \
    RAII_PyObject(attr, PyObject_GetAttrString(p, #attr));                  \
    if (attr == NULL) return false;                                         \
    if (!type_check(attr)) {                                                \
        PyErr_SetString(PyExc_TypeError, #attr " not of the correct type"); \
        return false;                                                       \
    };                                                                      \
    ans->attr = convert(attr);
    A(type, PyLong_Check, PyLong_AsLong);
    A(edge, PyLong_Check, PyLong_AsLong);
    A(focus_policy, PyLong_Check, PyLong_AsLong);
    A(x_size_in_cells, PyLong_Check, PyLong_AsUnsignedLong);
    A(y_size_in_cells, PyLong_Check, PyLong_AsUnsignedLong);
    A(x_size_in_pixels, PyLong_Check, PyLong_AsUnsignedLong);
    A(y_size_in_pixels, PyLong_Check, PyLong_AsUnsignedLong);
    A(requested_top_margin, PyLong_Check, PyLong_AsLong);
    A(requested_left_margin, PyLong_Check, PyLong_AsLong);
    A(requested_bottom_margin, PyLong_Check, PyLong_AsLong);
    A(requested_right_margin, PyLong_Check, PyLong_AsLong);
    A(requested_exclusive_zone, PyLong_Check, PyLong_AsLong);
    A(override_exclusive_zone, PyBool_Check, PyLong_AsLong);
    A(hide_on_focus_loss, PyBool_Check, PyLong_AsLong);
#undef A
#define A(attr)                                                             \
    {                                                                       \
        RAII_PyObject(attr, PyObject_GetAttrString(p, #attr));              \
        if (attr == NULL) return false;                                     \
        if (!PyUnicode_Check(attr)) {                                       \
            PyErr_SetString(PyExc_TypeError, #attr " not a string");        \
            return false;                                                   \
        };                                                                  \
        Py_ssize_t sz;                                                      \
        const char *t = PyUnicode_AsUTF8AndSize(attr, &sz);                 \
        if (sz > (ssize_t)sizeof(ans->attr) - 1) {                          \
            PyErr_Format(PyExc_ValueError, "%s: %s is too long", #attr, t); \
            return false;                                                   \
        }                                                                   \
        memcpy(ans->attr, t, sz);                                           \
    }

    A(output_name);
    return true;
#undef A
}

static void
os_window_update_size_increments(OSWindow *window) {
    if (OPT(resize_in_steps)) {
        if (window->handle && window->fonts_data)
            glfwSetWindowSizeIncrements(window->handle, window->fonts_data->fcm.cell_width, window->fonts_data->fcm.cell_height);
    } else {
        if (window->handle) glfwSetWindowSizeIncrements(window->handle, GLFW_DONT_CARE, GLFW_DONT_CARE);
    }
}


// Borrowed reference to the get_window_size callable, valid only for the
// duration of a create_os_window() call. Used by the Wayland initial-size hook
// below, which fires synchronously from inside glfwCreateWindow().
static PyObject *initial_window_size_py_callback = NULL;

static void
wayland_initial_size_callback(GLFWwindow *window UNUSED, float xscale, float yscale, int *width, int *height) {
    // The compositor has told us the real scale before the window is mapped;
    // recompute the cell-based logical size for that scale so the window is
    // mapped at the correct size in the first place.
    if (!initial_window_size_py_callback) return;
    double xdpi, ydpi;
    dpi_from_scale(xscale, yscale, &xdpi, &ydpi);
    FONTS_DATA_HANDLE fonts_data = load_fonts_data(OPT(font_size), xdpi, ydpi, 0);
    if (!fonts_data) return;
    PyObject *ret = PyObject_CallFunction(
        initial_window_size_py_callback,
        "IIddff",
        fonts_data->fcm.cell_width,
        fonts_data->fcm.cell_height,
        fonts_data->logical_dpi_x,
        fonts_data->logical_dpi_y,
        xscale,
        yscale);
    if (ret) {
        int w = PyLong_AsLong(PyTuple_GET_ITEM(ret, 0)), h = PyLong_AsLong(PyTuple_GET_ITEM(ret, 1));
        if (!PyErr_Occurred() && w > 0 && h > 0) {
            *width = w;
            *height = h;
        } else PyErr_Clear();
        Py_DECREF(ret);
    } else PyErr_Clear();
}

static void
set_window_creation_error(bool is_panel) {
    const char *desc = NULL;
    glfwGetError(&desc);
    if (is_panel) {
        PyErr_Format(
            PyExc_OSError,
            "Failed to create panel window%s%s. This usually happens because the window manager/compositor does not support the features "
            "needed for panels. See https://sw.kovidgoyal.net/kitty/kittens/panel/#compatibility-with-various-platforms",
            desc ? " with error: " : "",
            desc ? desc : "");
    } else {
        PyErr_Format(
            PyExc_OSError,
            "Failed to create GLFWwindow%s%s. This usually happens because of old/broken OpenGL drivers. kitty requires working OpenGL %d.%d drivers.",
            desc ? " with error: " : "",
            desc ? desc : "",
            OPENGL_REQUIRED_VERSION_MAJOR,
            OPENGL_REQUIRED_VERSION_MINOR);
    }
}

static bool
is_visible_on_a_monitor(int x, int y, int width, int height) {
    int count = 0;
    GLFWmonitor **monitors = glfwGetMonitors(&count);
    if (count <= 0 || !monitors) return true;
    for (int i = 0; i < count; i++) {
        int mx, my, mw, mh;
        glfwGetMonitorWorkarea(monitors[i], &mx, &my, &mw, &mh);
        if (x < mx + mw && mx < x + width && y < my + mh && my < y + height) return true;
    }
    return false;
}

static PyObject *
create_os_window(PyObject UNUSED *self, PyObject *args, PyObject *kw) {
    int x = INT_MIN, y = INT_MIN, window_state = WINDOW_NORMAL, disallow_override_title = 0, want_transparency = 0, native_host = 0;
    unsigned long long native_tab_parent = 0;
    const char *native_tab_location = "last";
    char *wm_class_class, *wm_class_name;
    PyObject *title, *optional_window_state = NULL, *load_programs = NULL, *get_window_size, *pre_show_callback, *optional_x = NULL, *optional_y = NULL,
                     *layer_shell_config = NULL;
    static const char *kwlist[] = {
        "get_window_size",
        "pre_show_callback",
        "title",
        "wm_class_name",
        "wm_class_class",
        "window_state",
        "load_programs",
        "x",
        "y",
        "disallow_override_title",
        "layer_shell_config",
        "native_tab_parent",
        "native_tab_location",
        "want_transparency",
        "native_host",
        NULL};
    if (!PyArg_ParseTupleAndKeywords(
            args,
            kw,
            "OOUss|OOOOpOKspp",
            (char **)kwlist,
            &get_window_size,
            &pre_show_callback,
            &title,
            &wm_class_name,
            &wm_class_class,
            &optional_window_state,
            &load_programs,
            &optional_x,
            &optional_y,
            &disallow_override_title,
            &layer_shell_config,
            &native_tab_parent,
            &native_tab_location,
            &want_transparency,
            &native_host))
        return NULL;
    const char *title_utf8 = PyUnicode_AsUTF8(title);
    if (!title_utf8) return NULL;
    GLFWLayerShellConfig *lsc = NULL, lsc_stack = {0};
    if (optional_window_state && optional_window_state != Py_None) {
        if (!PyLong_Check(optional_window_state)) {
            PyErr_SetString(PyExc_TypeError, "window_state must be an int");
            return NULL;
        }
        window_state = (int)PyLong_AsLong(optional_window_state);
    }
    if (layer_shell_config && layer_shell_config != Py_None) {
        if (!glfwIsLayerShellSupported()) {
            PyErr_SetString(PyExc_RuntimeError, "The window manager/compositor does not support the primitives needed to make panels.");
            return NULL;
        }
        lsc = &lsc_stack;
    } else {
        if (optional_x && optional_x != Py_None) {
            if (!PyLong_Check(optional_x)) {
                PyErr_SetString(PyExc_TypeError, "x must be an int");
                return NULL;
            }
            x = (int)PyLong_AsLong(optional_x);
        }
        if (optional_y && optional_y != Py_None) {
            if (!PyLong_Check(optional_y)) {
                PyErr_SetString(PyExc_TypeError, "y must be an int");
                return NULL;
            }
            y = (int)PyLong_AsLong(optional_y);
        }
        if (window_state < WINDOW_NORMAL || window_state > WINDOW_HIDDEN) window_state = WINDOW_NORMAL;
    }
    if (PyErr_Occurred()) return NULL;
    if (lsc && window_state != WINDOW_HIDDEN) window_state = WINDOW_NORMAL;

    static bool is_first_window = true;
    if (is_first_window) {
#ifndef __APPLE__
        glfwConfigureMomentumScroller(OPT(momentum_scroll), -1, -1, 0);
#endif
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, OPENGL_REQUIRED_VERSION_MAJOR);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, OPENGL_REQUIRED_VERSION_MINOR);
        glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, true);
        // We don't use depth and stencil buffers
        glfwWindowHint(GLFW_DEPTH_BITS, 0);
        glfwWindowHint(GLFW_STENCIL_BITS, 0);
        glfwSetApplicationCloseCallback(application_close_requested_callback);
        glfwSetCurrentSelectionCallback(get_current_selection);
        glfwSetHasCurrentSelectionCallback(has_current_selection);
        glfwSetIMECursorPositionCallback(get_ime_cursor_position);
        glfwSetIMETextAroundCursorCallback(get_ime_text_around_cursor);
        glfwSetSystemColorThemeChangeCallback(on_system_color_scheme_change);
        glfwSetDisplayAccessibilityChangeCallback(on_system_display_accessibility_change);
        glfwSetClipboardLostCallback(on_clipboard_lost);
        // Request SRGB output buffer
        // Prevents kitty from starting on Wayland + NVIDIA, sigh: https://github.com/kovidgoyal/kitty/issues/7021
        // Remove after https://github.com/NVIDIA/egl-wayland/issues/85 is fixed.
        // Also apparently mesa has introduced a bug with sRGB surfaces and Wayland.
        // Sigh. Wayland is such a pile of steaming crap.
        // See https://github.com/kovidgoyal/kitty/issues/7174#issuecomment-2000033873
        // GL_FRAMEBUFFER_SRGB works anyway without this on Wayland.
        if (!global_state.is_wayland) glfwWindowHint(GLFW_SRGB_CAPABLE, true);
#ifdef __APPLE__
        cocoa_set_activation_policy(OPT(macos_hide_from_tasks) || lsc != NULL);
        glfwWindowHint(GLFW_COCOA_GRAPHICS_SWITCHING, true);
        glfwSetApplicationShouldHandleReopen(on_application_reopen);
        glfwSetApplicationWillFinishLaunching(cocoa_application_lifecycle_event);
#endif
    }
    if (OPT(hide_window_decorations) & 1) glfwWindowHint(GLFW_DECORATED, false);

    glfwWindowHint(GLFW_DEEP_COLOR, OPT(deep_color) == DEEP_COLOR_NEVER ? GLFW_DEEP_COLOR_NEVER : GLFW_DEEP_COLOR_ALWAYS);
    const bool set_blur = OPT(background_blur) > 0 && OPT(background_opacity) < 1.f;
    glfwWindowHint(GLFW_BLUR_RADIUS, set_blur ? OPT(background_blur) : 0);
#ifdef __APPLE__
    glfwWindowHint(GLFW_COCOA_COLOR_SPACE, OPT(macos_colorspace));
    glfwWindowHint(GLFW_COCOA_HDR, OPT(hdr) != HDR_OFF);
#else
    glfwWindowHint(GLFW_WAYLAND_HDR, OPT(hdr) != HDR_OFF);
    glfwWindowHintString(GLFW_X11_INSTANCE_NAME, wm_class_name);
    glfwWindowHintString(GLFW_X11_CLASS_NAME, wm_class_class);
    glfwWindowHintString(GLFW_WAYLAND_APP_ID, wm_class_class);
    // wm_class_name defaults to wm_class_class when not specified, only set the tag when it was specified
    glfwWindowHintString(GLFW_WAYLAND_WINDOW_TAG, strcmp(wm_class_name, wm_class_class) == 0 ? "" : wm_class_name);
#endif

    if (!reserve_os_window_slot()) {
        PyErr_SetString(PyExc_MemoryError, "Out of memory creating an OS window");
        return NULL;
    }
    update_os_window_references();
    bool want_semi_transparent = (1.0 - OPT(background_opacity) >= 0.01) || OPT(dynamic_background_opacity) || want_transparency;
    glfwWindowHint(GLFW_TRANSPARENT_FRAMEBUFFER, want_semi_transparent);
    uint32_t bgcolor = OPT(background);
    uint32_t bgalpha = (uint32_t)((MAX(0.f, MIN((OPT(background_opacity) * 255), 255.f))));
    glfwWindowHint(GLFW_WAYLAND_BGCOLOR, ((bgalpha & 0xff) << 24) | bgcolor);
    // We use a temp window to avoid the need to set the window size after
    // creation, which causes a resize event and all the associated processing.
    // The temp window is used to get the DPI. On Wayland no temp window can be
    // used, so start with window visible unless hidden window requested.
    GLFWwindow *common_context = global_state.num_os_windows ? global_state.os_windows[0].handle : NULL;
    GLFWwindow *temp_window = NULL;
    glfwWindowHint(GLFW_VISIBLE, window_state != WINDOW_HIDDEN && global_state.is_wayland);
    float xscale, yscale;
    double xdpi, ydpi;
    if (global_state.is_wayland) {
        // Cannot use temp window on Wayland as scale is only sent by compositor after window is displayed.
        // For the first window, query the xdg-output fractional scale of the primary monitor directly;
        // this blocks until the compositor has sent size information so we get the true fractional scale
        // before creating any window.
#define QUERY_MONITOR                                                           \
    debug_rendering("Querying Wayland compositor for current monitor scale\n"); \
    double fscale = glfwGetWaylandCurrentMonitorFractionalScale();              \
    debug_rendering("Current monitor scale reported as: %.5f\n", fscale);       \
    xscale = yscale = (float)fscale;                                            \
    dpi_from_scale(xscale, yscale, &xdpi, &ydpi);

        if (is_first_window && glfwGetWaylandCurrentMonitorFractionalScale) {
            QUERY_MONITOR
        } else {
            bool found_window = false;
            get_window_content_scale(NULL, &xscale, &yscale, &xdpi, &ydpi);
            for (unsigned i = 0; i < global_state.num_os_windows; i++) {
                OSWindow *osw = global_state.os_windows + i;
                if (osw->handle && glfwGetWindowAttrib(osw->handle, GLFW_FOCUSED)) {
                    get_window_content_scale(osw->handle, &xscale, &yscale, &xdpi, &ydpi);
                    found_window = false;
                    break;
                }
            }
            if (!found_window) {
                // no focused window use monitor of last focused window
                QUERY_MONITOR
            }
#undef QUERY_MONITOR
        }
    } else {
#define glfw_failure(is_panel)               \
    {                                        \
        set_window_creation_error(is_panel); \
        return NULL;                         \
    }

        glfwGetError(NULL); // clear any stale error
        temp_window = glfwCreateWindow(640, 480, "temp", NULL, common_context, NULL);
        if (temp_window == NULL) glfw_failure(false);
        get_window_content_scale(temp_window, &xscale, &yscale, &xdpi, &ydpi);
    }
    FONTS_DATA_HANDLE fonts_data = load_fonts_data(OPT(font_size), xdpi, ydpi, 0);
    PyObject *ret = PyObject_CallFunction(
        get_window_size,
        "IIddff",
        fonts_data->fcm.cell_width,
        fonts_data->fcm.cell_height,
        fonts_data->logical_dpi_x,
        fonts_data->logical_dpi_y,
        xscale,
        yscale);
    if (ret == NULL) return NULL;
    int width = PyLong_AsLong(PyTuple_GET_ITEM(ret, 0)), height = PyLong_AsLong(PyTuple_GET_ITEM(ret, 1));
    Py_CLEAR(ret);
    if (lsc) {
        if (!layer_shell_config_from_python(layer_shell_config, lsc)) return NULL;
        lsc->expected.xscale = xscale;
        lsc->expected.yscale = yscale;
    }
    // On Wayland the true (fractional) scale is only known after the surface
    // exists. Register a hook so the window is mapped at the correct cell-based
    // size once the compositor reveals the scale, rather than being resized
    // afterwards (which loses to the compositor's authoritative configure).
    if (global_state.is_wayland && glfwWaylandSetInitialWindowSizeCallback) {
        glfwWaylandSetInitialWindowSizeCallback(wayland_initial_size_callback);
        initial_window_size_py_callback = get_window_size;
    }
    glfwGetError(NULL); // clear any stale error
    if (global_state.is_wayland && native_host && glfwWaylandSetNextWindowEmbedded) glfwWaylandSetNextWindowEmbedded(true);
    GLFWwindow *glfw_window = glfwCreateWindow(width, height, title_utf8, NULL, temp_window ? temp_window : common_context, lsc);
    initial_window_size_py_callback = NULL;
    if (temp_window) {
        glfwDestroyWindow(temp_window);
        temp_window = NULL;
    }
    if (glfw_window == NULL) glfw_failure(lsc != NULL);
#undef glfw_failure
    // Set titlebar-only mode before the window becomes visible
    if (global_state.is_wayland && (OPT(hide_window_decorations) & 2) && glfwWaylandSetTitlebarHidden) { glfwWaylandSetTitlebarHidden(glfw_window, true); }
    glfwMakeContextCurrent(glfw_window);
    if (is_first_window) initialize_gpu();
    bool is_semi_transparent = glfwGetWindowAttrib(glfw_window, GLFW_TRANSPARENT_FRAMEBUFFER);
    // blank the window once so that there is no initial flash of color
    // changing, in case the background color is not black
    blank_canvas(is_semi_transparent ? OPT(background_opacity) : 1.0f, OPT(background), true);
    apply_swap_interval(-1);
    // On Wayland the initial swap is allowed only after the first XDG configure event
    monotonic_t initial_swap_at = 0;
    if (glfwAreSwapsAllowed(glfw_window)) {
        glfwSwapBuffers(glfw_window);
        initial_swap_at = monotonic();
    }
    glfwSetInputMode(glfw_window, GLFW_LOCK_KEY_MODS, true);
    PyObject *pret = PyObject_CallFunction(pre_show_callback, "N", native_window_handle(glfw_window));
    if (pret == NULL) return NULL;
    Py_DECREF(pret);
    // Ignore positions that are not on any monitor, for example, because the monitor was disconnected
    if (x != INT_MIN && y != INT_MIN && is_visible_on_a_monitor(x, y, width, height)) glfwSetWindowPos(glfw_window, x, y);
    // A window that goes inside a native window is shown by it, without ever being managed by the window manager
    if (!global_state.is_apple && !global_state.is_wayland && window_state != WINDOW_HIDDEN && !native_host) glfwShowWindow(glfw_window, false);
    if (global_state.is_wayland || global_state.is_apple) {
        float n_xscale, n_yscale;
        double n_xdpi, n_ydpi;
        get_window_content_scale(glfw_window, &n_xscale, &n_yscale, &n_xdpi, &n_ydpi);
        if (n_xdpi != xdpi || n_ydpi != ydpi || lsc) {
            // this can happen if the window is moved by the OS to a different monitor when shown or with fractional scales on Wayland
            // it can also happen with layer shell windows if the callback is
            // called before the window is fully created
            xdpi = n_xdpi;
            ydpi = n_ydpi;
            fonts_data = load_fonts_data(OPT(font_size), xdpi, ydpi, 0);
        }
    }
    if (is_first_window) {
        PyObject *ret = PyObject_CallNoArgs(load_programs);
        if (ret == NULL) return NULL;
        Py_DECREF(ret);
        get_platform_dependent_config_values(glfw_window);
        if (!global_state.supports_framebuffer_srgb) {
            log_error("The OpenGL drivers dont support GL_FRAMEBUFFER_SRGB this will cause a small rendering performance penalty");
        }
        is_first_window = false;
    }
    bind_shader_globals_to_current_context();
    OSWindow *w = add_os_window();
    w->handle = glfw_window;
    w->hdr_enabled_by_default = glfwGetWindowHDRDefault(glfw_window);
    w->hdr_headroom = glfwGetWindowHDRHeadroom(glfw_window);
    w->hdr_white_level = 1.f;
    w->disallow_title_changes = disallow_override_title;
    // A fixed title is never synced from the active window, so store it here
    if (disallow_override_title) w->window_title = Py_NewRef(title);
    if (lsc != NULL) {
        w->is_layer_shell = true;
        w->hide_on_focus_loss = lsc->hide_on_focus_loss;
    }
    update_os_window_references();
    if (!w->is_layer_shell || (global_state.is_apple && w->is_layer_shell && lsc->focus_policy == GLFW_FOCUS_EXCLUSIVE)) {
        for (size_t i = 0; i < global_state.num_os_windows; i++) {
            // On some platforms (macOS) newly created windows don't get the initial focus in event
            OSWindow *q = global_state.os_windows + i;
            q->is_focused = q == w ? true : false;
        }
    }
    w->fonts_data = fonts_data;
    w->last_frame_swap_at = initial_swap_at;
    w->shown_once = true;
    w->last_focused_counter = ++focus_counter;
    os_window_update_size_increments(w);
#ifdef __APPLE__
    if (OPT(macos_option_as_alt)) glfwSetCocoaTextInputFilter(glfw_window, filter_option);
    if (glfwCocoaSetEditActionCallback) glfwCocoaSetEditActionCallback(glfw_window, cocoa_edit_action);
    glfwSetCocoaToggleFullscreenIntercept(glfw_window, intercept_cocoa_fullscreen);
    glfwCocoaSetWindowResizeCallback(glfw_window, cocoa_os_window_resized);
#endif
    send_prerendered_sprites_for_window(w);
    if (logo.pixels && logo.width && logo.height && (!lsc || !global_state.is_wayland)) glfwSetWindowIcon(glfw_window, 1, &logo);
    set_glfw_mouse_pointer_shape_in_window(glfw_window, OPT(default_pointer_shape));
    update_os_window_viewport(w, false);
    glfwSetWindowPosCallback(glfw_window, window_pos_callback);
    // missing size callback
    glfwSetWindowCloseCallback(glfw_window, window_close_callback);
    glfwSetWindowRefreshCallback(glfw_window, refresh_callback);
    glfwSetWindowFocusCallback(glfw_window, window_focus_callback);
    glfwSetWindowOcclusionCallback(glfw_window, window_occlusion_callback);
    glfwSetWindowIconifyCallback(glfw_window, window_iconify_callback);
    // missing maximize/restore callback
    glfwSetFramebufferSizeCallback(glfw_window, framebuffer_size_callback);
    glfwSetLiveResizeCallback(glfw_window, live_resize_callback);
    glfwSetWindowContentScaleCallback(glfw_window, dpi_change_callback);
    glfwSetMouseButtonCallback(glfw_window, mouse_button_callback);
    glfwSetCursorPosCallback(glfw_window, cursor_pos_callback);
    glfwSetCursorEnterCallback(glfw_window, cursor_enter_callback);
    glfwSetScrollCallback(glfw_window, scroll_callback);
    glfwSetTouchCallback(glfw_window, touch_callback);
    glfwSetGestureCallback(glfw_window, gesture_callback);
    glfwSetTabletCallback(glfw_window, tablet_callback);
    glfwSetTabletPadCallback(glfw_window, tablet_pad_callback);
    glfwSetKeyboardCallback(glfw_window, key_callback);

    glfwSetDragSourceCallback(glfw_window, drag_source_callback);
    glfwSetDropEventCallback(glfw_window, drop_dest_callback);
    monotonic_t now = monotonic();
    w->is_focused = true;
    record_os_window_focus_change_for_shaders(w, true);
    w->cursor_blink_zero_time = now;
    w->last_mouse_activity_at = now;
    w->mouse_activate_deadline = -1;
    w->mouse_show_threshold = 0;
    w->background_opacity.supports_transparency = is_semi_transparent;
    if (want_semi_transparent && !w->background_opacity.supports_transparency) {
        static bool warned = false;
        if (!warned) {
            log_error("Failed to enable transparency. This happens when your desktop environment does not support compositing.");
            warned = true;
        }
    }
    init_window_chrome_state(&w->last_window_chrome, OPT(background), effective_os_window_alpha(w));
    if (w->is_layer_shell) {
        if (global_state.is_apple) set_layer_shell_config_for(w, lsc);
    } else apply_window_chrome_state(w->handle, w->last_window_chrome, width, height, global_state.is_apple ? OPT(hide_window_decorations) != 0 : false);
#ifdef __APPLE__
    if (!w->is_layer_shell) glfwCocoaSetWindowLevel(w->handle, OPT(macos_ns_window_layer));
#endif
    // Update window state
    // We do not call glfwWindowHint to set GLFW_MAXIMIZED before the window is created.
    // That would cause the window to be set to maximize immediately after creation and use the wrong initial size when restored.
    if (window_state != WINDOW_NORMAL) change_state_for_os_window(w, window_state);
    if (!w->is_layer_shell && native_host) native_ui_adopt_os_window(w, native_tab_parent, native_tab_location);
#ifdef __APPLE__
    // macOS: Show the window after it is ready
    if (window_state != WINDOW_HIDDEN) glfwShowWindow(glfw_window, false);
#endif
    w->redraw_count = 1;
    debug("OS Window created\n");
    return PyLong_FromUnsignedLongLong(w->id);
}

void
on_os_window_font_size_change(OSWindow *os_window, double new_sz) {
    double xdpi, ydpi;
    float xscale, yscale;
    get_os_window_content_scale(os_window, &xdpi, &ydpi, &xscale, &yscale);
    os_window->fonts_data = load_fonts_data(new_sz, xdpi, ydpi, os_window->font_set);
    os_window_update_size_increments(os_window);
    if (os_window->is_layer_shell) set_layer_shell_config_for(os_window, NULL);
}

#ifdef __APPLE__
static bool
window_in_same_cocoa_workspace(void *w, size_t *source_workspaces, size_t source_workspace_count) {
    static size_t workspaces[64];
    size_t workspace_count = cocoa_get_workspace_ids(w, workspaces, arraysz(workspaces));
    for (size_t i = 0; i < workspace_count; i++) {
        for (size_t s = 0; s < source_workspace_count; s++) {
            if (source_workspaces[s] == workspaces[i]) return true;
        }
    }
    return false;
}

static void
cocoa_focus_last_window(id_type source_window_id, size_t *source_workspaces, size_t source_workspace_count) {
    id_type highest_focus_number = 0;
    OSWindow *window_to_focus = NULL;
    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        OSWindow *w = global_state.os_windows + i;
        if (w->id != source_window_id && w->handle && w->shown_once && w->last_focused_counter >= highest_focus_number &&
            !glfwGetWindowAttrib(w->handle, GLFW_ICONIFIED) &&
            (!source_workspace_count || window_in_same_cocoa_workspace(glfwGetCocoaWindow(w->handle), source_workspaces, source_workspace_count))) {
            highest_focus_number = w->last_focused_counter;
            window_to_focus = w;
        }
    }
    if (window_to_focus) glfwFocusWindow(window_to_focus->handle);
}
#endif

void
destroy_os_window(OSWindow *w) {
    native_ui_os_window_closing(w);
#ifdef __APPLE__
    static size_t source_workspaces[64];
    size_t source_workspace_count = 0;
#endif
    if (w->handle) {
#ifdef __APPLE__
        source_workspace_count = cocoa_get_workspace_ids(glfwGetCocoaWindow(w->handle), source_workspaces, arraysz(source_workspaces));
#endif
        // Ensure mouse cursor is visible and reset to default shape, needed on macOS
        show_mouse_cursor(w->handle);
        glfwSetCursor(w->handle, NULL);
        glfwDestroyWindow(w->handle);
    }
    w->handle = NULL;
#ifdef __APPLE__
    // On macOS when closing a window, any other existing windows belonging to the same application do not
    // automatically get focus, so we do it manually.
    cocoa_focus_last_window(w->id, source_workspaces, source_workspace_count);
#endif
}

void
focus_os_window(OSWindow *w, bool also_raise, const char *activation_token) {
    if (native_ui_window_op(w, NATIVE_OP_FOCUS)) return;
    if (w->handle) {
#ifdef __APPLE__
        if (!also_raise) cocoa_focus_window(glfwGetCocoaWindow(w->handle));
        else glfwFocusWindow(w->handle);
        (void)activation_token;
#else
        if (global_state.is_wayland && activation_token && activation_token[0] && also_raise) {
            glfwWaylandActivateWindow(w->handle, activation_token);
            return;
        }
        glfwFocusWindow(w->handle);
#endif
    }
}

// Global functions {{{
static void
error_callback(int error, const char *description) {
    log_error("[glfw error %d]: %s", error, description);
}


#ifndef __APPLE__
static PyObject *dbus_notification_callback = NULL;

static PyObject *
dbus_set_notification_callback(PyObject *self UNUSED, PyObject *callback) {
    Py_CLEAR(dbus_notification_callback);
    if (callback && callback != Py_None) {
        dbus_notification_callback = callback;
        Py_INCREF(callback);
        GLFWDBUSNotificationData d = {.timeout = -99999, .urgency = 255};
        if (!glfwDBusUserNotify) {
            PyErr_SetString(PyExc_RuntimeError, "Failed to load glfwDBusUserNotify, did you call glfw_init?");
            return NULL;
        }
        glfwDBusUserNotify(&d, NULL, NULL);
    }
    Py_RETURN_NONE;
}

#define send_dbus_notification_event_to_python(event_type, a, b)                                                                              \
    {                                                                                                                                         \
        if (dbus_notification_callback) {                                                                                                     \
            const char call_args_fmt[] = {                                                                                                    \
                's', _Generic((a), unsigned long: 'k', unsigned long long: 'K'), _Generic((b), unsigned long: 'k', const char *: 's'), '\0'}; \
            RAII_PyObject(ret, PyObject_CallFunction(dbus_notification_callback, call_args_fmt, event_type, a, b));                           \
            if (!ret) PyErr_Print();                                                                                                          \
        }                                                                                                                                     \
    }


static void
dbus_user_notification_activated(uint32_t notification_id, int type, const char *action) {
    unsigned long nid = notification_id;
    const char *stype = "activated";
    switch (type) {
        case 0: stype = "closed"; break;
        case 1: stype = "activation_token"; break;
        case -1: stype = "capabilities"; break;
    }
    send_dbus_notification_event_to_python(stype, nid, action);
}

static PyObject *dbus_session_state_callback = NULL;

static void
dbus_session_state_changed(uint32_t state) {
    if (dbus_session_state_callback) {
        RAII_PyObject(ret, PyObject_CallFunction(dbus_session_state_callback, "k", (unsigned long)state));
        if (!ret) PyErr_Print();
    }
}

static PyObject *
dbus_monitor_session_state(PyObject *self UNUSED, PyObject *callback) {
    if (!PyCallable_Check(callback)) {
        PyErr_SetString(PyExc_TypeError, "callback must be callable");
        return NULL;
    }
    if (!glfwDBusMonitorSessionState) {
        PyErr_SetString(PyExc_RuntimeError, "Failed to load glfwDBusMonitorSessionState, did you call glfw_init?");
        return NULL;
    }
    Py_CLEAR(dbus_session_state_callback);
    dbus_session_state_callback = Py_NewRef(callback);
    if (glfwDBusMonitorSessionState(dbus_session_state_changed)) Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}
#endif

static PyObject *
glfw_init(PyObject UNUSED *self, PyObject *args) {
    const char *path;
    int debug_keyboard = 0, debug_rendering = 0, wayland_enable_ime = 0;
    PyObject *edge_sf;
    if (!PyArg_ParseTuple(args, "sO|ppp", &path, &edge_sf, &debug_keyboard, &debug_rendering, &wayland_enable_ime)) return NULL;
    if (!PyCallable_Check(edge_sf)) {
        PyErr_SetString(PyExc_TypeError, "edge_spacing_func must be a callable");
        return NULL;
    }
    Py_CLEAR(edge_spacing_func);
#ifdef __APPLE__
    cocoa_set_uncaught_exception_handler();
#endif
    const char *err = load_glfw(path);
    if (err) {
        PyErr_SetString(PyExc_RuntimeError, err);
        return NULL;
    }
    glfw_is_loaded = true;
    push_modifier_remap_to_glfw();
    glfwSetErrorCallback(error_callback);
    glfwInitHint(GLFW_DEBUG_KEYBOARD, debug_keyboard);
    glfwInitHint(GLFW_DEBUG_RENDERING, debug_rendering);
    OPT(debug_keyboard) = debug_keyboard != 0;
    glfwInitHint(GLFW_WAYLAND_IME, wayland_enable_ime != 0);
#ifdef __APPLE__
    glfwInitHint(GLFW_COCOA_CHDIR_RESOURCES, 0);
    glfwInitHint(GLFW_COCOA_MENUBAR, 0);
#else
    if (glfwDBusSetUserNotificationHandler) { glfwDBusSetUserNotificationHandler(dbus_user_notification_activated); }
#endif
    bool supports_window_occlusion = false;
    void *shared_wayland_display = native_ui_wayland_display();
    if (shared_wayland_display && glfwWaylandSetExternalDisplay) glfwWaylandSetExternalDisplay(shared_wayland_display);
    bool ok = glfwInit(monotonic_start_time, &supports_window_occlusion);
    if (ok) {
#ifdef __APPLE__
        glfwSetCocoaURLOpenCallback(apple_url_open_callback);
        if (glfwCocoaSetPairMouseCallback && glfwCocoaSetPairedKeyboardPane) glfwCocoaSetPairMouseCallback(pair_mouse);
        if (glfwCocoaSetPairPointerPaneCallback && glfwCocoaSetPairedKeyboardPane)
            glfwCocoaSetPairPointerPaneCallback(pair_pointer_focus);
#else
        glfwSetDrawTextFunction(draw_text_callback);
#endif
        get_window_dpi(NULL, &global_state.default_dpi.x, &global_state.default_dpi.y);
        edge_spacing_func = edge_sf;
        Py_INCREF(edge_spacing_func);
    }
    return Py_BuildValue("OO", ok ? Py_True : Py_False, supports_window_occlusion ? Py_True : Py_False);
}

static PyObject *
glfw_terminate(PYNOARG) {
    cleanup_shader_resources_on_terminate();
    for (size_t i = 0; i < arraysz(cursors); i++) {
        if (cursors[i].is_custom && cursors[i].glfw) {
            glfwDestroyCursor(cursors[i].glfw);
            cursors[i] = (mouse_cursor){0};
        }
    }
    glfwTerminate();
    Py_CLEAR(edge_spacing_func);
    Py_RETURN_NONE;
}

static PyObject *
glfw_wayland_inject_init(PyObject UNUSED *self, PyObject *args) {
    const char *path, *wayland_display;
    if (!PyArg_ParseTuple(args, "ss", &path, &wayland_display)) return NULL;
    if (setenv("WAYLAND_DISPLAY", wayland_display, 1) != 0) {
        PyErr_SetFromErrno(PyExc_OSError);
        return NULL;
    }
    const char *err = load_glfw(path);
    if (err) {
        PyErr_SetString(PyExc_RuntimeError, err);
        return NULL;
    }
    bool supports_window_occlusion = false;
    if (!glfwInit((monotonic_t)0, &supports_window_occlusion)) {
        PyErr_SetString(PyExc_RuntimeError, "glfwInit failed for wayland input injection");
        return NULL;
    }
    if (glfwWaylandCreateVirtualDevices && !glfwWaylandCreateVirtualDevices()) {
        PyErr_SetString(PyExc_RuntimeError, "failed to create virtual pointer/keyboard devices");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *
glfw_wayland_inject_terminate(PYNOARG) {
    glfwTerminate();
    Py_RETURN_NONE;
}

static PyObject *
glfw_wayland_inject_mouse_motion_absolute(PyObject UNUSED *self, PyObject *args) {
    unsigned int x, y, x_extent, y_extent;
    if (!PyArg_ParseTuple(args, "IIII", &x, &y, &x_extent, &y_extent)) return NULL;
    if (glfwWaylandInjectMouseMotionAbsolute) glfwWaylandInjectMouseMotionAbsolute(x, y, x_extent, y_extent);
    Py_RETURN_NONE;
}

static PyObject *
glfw_wayland_inject_mouse_button(PyObject UNUSED *self, PyObject *args) {
    int button, action;
    if (!PyArg_ParseTuple(args, "ii", &button, &action)) return NULL;
    if (glfwWaylandInjectMouseButton) glfwWaylandInjectMouseButton(button, action);
    Py_RETURN_NONE;
}

static PyObject *
glfw_wayland_inject_key(PyObject UNUSED *self, PyObject *args) {
    int key, action, mods = 0;
    if (!PyArg_ParseTuple(args, "ii|i", &key, &action, &mods)) return NULL;
    if (glfwWaylandInjectKey) glfwWaylandInjectKey(key, action, mods);
    Py_RETURN_NONE;
}

static PyObject *
get_physical_dpi(GLFWmonitor *m) {
    int width = 0, height = 0;
    glfwGetMonitorPhysicalSize(m, &width, &height);
    if (width == 0 || height == 0) {
        PyErr_SetString(PyExc_ValueError, "Failed to get primary monitor size");
        return NULL;
    }
    const GLFWvidmode *vm = glfwGetVideoMode(m);
    if (vm == NULL) {
        PyErr_SetString(PyExc_ValueError, "Failed to get video mode for monitor");
        return NULL;
    }
    float dpix = (float)(vm->width / (width / 25.4));
    float dpiy = (float)(vm->height / (height / 25.4));
    return Py_BuildValue("ff", dpix, dpiy);
}

static PyObject *
glfw_get_physical_dpi(PYNOARG) {
    GLFWmonitor *m = glfwGetPrimaryMonitor();
    if (m == NULL) {
        PyErr_SetString(PyExc_ValueError, "Failed to get primary monitor");
        return NULL;
    }
    return get_physical_dpi(m);
}

static PyObject *
glfw_get_system_color_theme(PyObject UNUSED *self, PyObject *args) {
    int query_if_unintialized = 1;
    if (!PyArg_ParseTuple(args, "|p", &query_if_unintialized)) return NULL;
    if (!glfwGetCurrentSystemColorTheme) {
        PyErr_SetString(PyExc_RuntimeError, "must initialize GFLW before calling this function");
        return NULL;
    }
    const char *which = appearance_name(desktop_appearance(glfwGetCurrentSystemColorTheme(query_if_unintialized)));
    return PyUnicode_FromString(which);
}

static PyObject *
glfw_get_key_name(PyObject UNUSED *self, PyObject *args) {
    int key, native_key;
    if (!PyArg_ParseTuple(args, "ii", &key, &native_key)) return NULL;
    if (key) {
        switch (key) {
            /* start glfw functional key names (auto generated by gen-key-constants.py do not edit) */
            case GLFW_FKEY_ESCAPE: return PyUnicode_FromString("escape");
            case GLFW_FKEY_ENTER: return PyUnicode_FromString("enter");
            case GLFW_FKEY_TAB: return PyUnicode_FromString("tab");
            case GLFW_FKEY_BACKSPACE: return PyUnicode_FromString("backspace");
            case GLFW_FKEY_INSERT: return PyUnicode_FromString("insert");
            case GLFW_FKEY_DELETE: return PyUnicode_FromString("delete");
            case GLFW_FKEY_LEFT: return PyUnicode_FromString("left");
            case GLFW_FKEY_RIGHT: return PyUnicode_FromString("right");
            case GLFW_FKEY_UP: return PyUnicode_FromString("up");
            case GLFW_FKEY_DOWN: return PyUnicode_FromString("down");
            case GLFW_FKEY_PAGE_UP: return PyUnicode_FromString("page_up");
            case GLFW_FKEY_PAGE_DOWN: return PyUnicode_FromString("page_down");
            case GLFW_FKEY_HOME: return PyUnicode_FromString("home");
            case GLFW_FKEY_END: return PyUnicode_FromString("end");
            case GLFW_FKEY_CAPS_LOCK: return PyUnicode_FromString("caps_lock");
            case GLFW_FKEY_SCROLL_LOCK: return PyUnicode_FromString("scroll_lock");
            case GLFW_FKEY_NUM_LOCK: return PyUnicode_FromString("num_lock");
            case GLFW_FKEY_PRINT_SCREEN: return PyUnicode_FromString("print_screen");
            case GLFW_FKEY_PAUSE: return PyUnicode_FromString("pause");
            case GLFW_FKEY_MENU: return PyUnicode_FromString("menu");
            case GLFW_FKEY_F1: return PyUnicode_FromString("f1");
            case GLFW_FKEY_F2: return PyUnicode_FromString("f2");
            case GLFW_FKEY_F3: return PyUnicode_FromString("f3");
            case GLFW_FKEY_F4: return PyUnicode_FromString("f4");
            case GLFW_FKEY_F5: return PyUnicode_FromString("f5");
            case GLFW_FKEY_F6: return PyUnicode_FromString("f6");
            case GLFW_FKEY_F7: return PyUnicode_FromString("f7");
            case GLFW_FKEY_F8: return PyUnicode_FromString("f8");
            case GLFW_FKEY_F9: return PyUnicode_FromString("f9");
            case GLFW_FKEY_F10: return PyUnicode_FromString("f10");
            case GLFW_FKEY_F11: return PyUnicode_FromString("f11");
            case GLFW_FKEY_F12: return PyUnicode_FromString("f12");
            case GLFW_FKEY_F13: return PyUnicode_FromString("f13");
            case GLFW_FKEY_F14: return PyUnicode_FromString("f14");
            case GLFW_FKEY_F15: return PyUnicode_FromString("f15");
            case GLFW_FKEY_F16: return PyUnicode_FromString("f16");
            case GLFW_FKEY_F17: return PyUnicode_FromString("f17");
            case GLFW_FKEY_F18: return PyUnicode_FromString("f18");
            case GLFW_FKEY_F19: return PyUnicode_FromString("f19");
            case GLFW_FKEY_F20: return PyUnicode_FromString("f20");
            case GLFW_FKEY_F21: return PyUnicode_FromString("f21");
            case GLFW_FKEY_F22: return PyUnicode_FromString("f22");
            case GLFW_FKEY_F23: return PyUnicode_FromString("f23");
            case GLFW_FKEY_F24: return PyUnicode_FromString("f24");
            case GLFW_FKEY_F25: return PyUnicode_FromString("f25");
            case GLFW_FKEY_F26: return PyUnicode_FromString("f26");
            case GLFW_FKEY_F27: return PyUnicode_FromString("f27");
            case GLFW_FKEY_F28: return PyUnicode_FromString("f28");
            case GLFW_FKEY_F29: return PyUnicode_FromString("f29");
            case GLFW_FKEY_F30: return PyUnicode_FromString("f30");
            case GLFW_FKEY_F31: return PyUnicode_FromString("f31");
            case GLFW_FKEY_F32: return PyUnicode_FromString("f32");
            case GLFW_FKEY_F33: return PyUnicode_FromString("f33");
            case GLFW_FKEY_F34: return PyUnicode_FromString("f34");
            case GLFW_FKEY_F35: return PyUnicode_FromString("f35");
            case GLFW_FKEY_KP_0: return PyUnicode_FromString("kp_0");
            case GLFW_FKEY_KP_1: return PyUnicode_FromString("kp_1");
            case GLFW_FKEY_KP_2: return PyUnicode_FromString("kp_2");
            case GLFW_FKEY_KP_3: return PyUnicode_FromString("kp_3");
            case GLFW_FKEY_KP_4: return PyUnicode_FromString("kp_4");
            case GLFW_FKEY_KP_5: return PyUnicode_FromString("kp_5");
            case GLFW_FKEY_KP_6: return PyUnicode_FromString("kp_6");
            case GLFW_FKEY_KP_7: return PyUnicode_FromString("kp_7");
            case GLFW_FKEY_KP_8: return PyUnicode_FromString("kp_8");
            case GLFW_FKEY_KP_9: return PyUnicode_FromString("kp_9");
            case GLFW_FKEY_KP_DECIMAL: return PyUnicode_FromString("kp_decimal");
            case GLFW_FKEY_KP_DIVIDE: return PyUnicode_FromString("kp_divide");
            case GLFW_FKEY_KP_MULTIPLY: return PyUnicode_FromString("kp_multiply");
            case GLFW_FKEY_KP_SUBTRACT: return PyUnicode_FromString("kp_subtract");
            case GLFW_FKEY_KP_ADD: return PyUnicode_FromString("kp_add");
            case GLFW_FKEY_KP_ENTER: return PyUnicode_FromString("kp_enter");
            case GLFW_FKEY_KP_EQUAL: return PyUnicode_FromString("kp_equal");
            case GLFW_FKEY_KP_SEPARATOR: return PyUnicode_FromString("kp_separator");
            case GLFW_FKEY_KP_LEFT: return PyUnicode_FromString("kp_left");
            case GLFW_FKEY_KP_RIGHT: return PyUnicode_FromString("kp_right");
            case GLFW_FKEY_KP_UP: return PyUnicode_FromString("kp_up");
            case GLFW_FKEY_KP_DOWN: return PyUnicode_FromString("kp_down");
            case GLFW_FKEY_KP_PAGE_UP: return PyUnicode_FromString("kp_page_up");
            case GLFW_FKEY_KP_PAGE_DOWN: return PyUnicode_FromString("kp_page_down");
            case GLFW_FKEY_KP_HOME: return PyUnicode_FromString("kp_home");
            case GLFW_FKEY_KP_END: return PyUnicode_FromString("kp_end");
            case GLFW_FKEY_KP_INSERT: return PyUnicode_FromString("kp_insert");
            case GLFW_FKEY_KP_DELETE: return PyUnicode_FromString("kp_delete");
            case GLFW_FKEY_KP_BEGIN: return PyUnicode_FromString("kp_begin");
            case GLFW_FKEY_MEDIA_PLAY: return PyUnicode_FromString("media_play");
            case GLFW_FKEY_MEDIA_PAUSE: return PyUnicode_FromString("media_pause");
            case GLFW_FKEY_MEDIA_PLAY_PAUSE: return PyUnicode_FromString("media_play_pause");
            case GLFW_FKEY_MEDIA_REVERSE: return PyUnicode_FromString("media_reverse");
            case GLFW_FKEY_MEDIA_STOP: return PyUnicode_FromString("media_stop");
            case GLFW_FKEY_MEDIA_FAST_FORWARD: return PyUnicode_FromString("media_fast_forward");
            case GLFW_FKEY_MEDIA_REWIND: return PyUnicode_FromString("media_rewind");
            case GLFW_FKEY_MEDIA_TRACK_NEXT: return PyUnicode_FromString("media_track_next");
            case GLFW_FKEY_MEDIA_TRACK_PREVIOUS: return PyUnicode_FromString("media_track_previous");
            case GLFW_FKEY_MEDIA_RECORD: return PyUnicode_FromString("media_record");
            case GLFW_FKEY_LOWER_VOLUME: return PyUnicode_FromString("lower_volume");
            case GLFW_FKEY_RAISE_VOLUME: return PyUnicode_FromString("raise_volume");
            case GLFW_FKEY_MUTE_VOLUME: return PyUnicode_FromString("mute_volume");
            case GLFW_FKEY_LEFT_SHIFT: return PyUnicode_FromString("left_shift");
            case GLFW_FKEY_LEFT_CONTROL: return PyUnicode_FromString("left_control");
            case GLFW_FKEY_LEFT_ALT: return PyUnicode_FromString("left_alt");
            case GLFW_FKEY_LEFT_SUPER: return PyUnicode_FromString("left_super");
            case GLFW_FKEY_LEFT_HYPER: return PyUnicode_FromString("left_hyper");
            case GLFW_FKEY_LEFT_META: return PyUnicode_FromString("left_meta");
            case GLFW_FKEY_RIGHT_SHIFT: return PyUnicode_FromString("right_shift");
            case GLFW_FKEY_RIGHT_CONTROL: return PyUnicode_FromString("right_control");
            case GLFW_FKEY_RIGHT_ALT: return PyUnicode_FromString("right_alt");
            case GLFW_FKEY_RIGHT_SUPER: return PyUnicode_FromString("right_super");
            case GLFW_FKEY_RIGHT_HYPER: return PyUnicode_FromString("right_hyper");
            case GLFW_FKEY_RIGHT_META: return PyUnicode_FromString("right_meta");
            case GLFW_FKEY_ISO_LEVEL3_SHIFT: return PyUnicode_FromString("iso_level3_shift");
            case GLFW_FKEY_ISO_LEVEL5_SHIFT:
                return PyUnicode_FromString("iso_level5_shift");
                /* end glfw functional key names */
        }
        char buf[8] = {0};  // a UTF-8 encoded code point is at most 4 bytes
        encode_utf8(key, buf);
        return PyUnicode_FromString(buf);
    }
    if (!glfwGetKeyName) { return PyUnicode_FromFormat("0x%x", native_key); }
    return Py_BuildValue("z", glfwGetKeyName(key, native_key));
}


static PyObject *
glfw_window_hint(PyObject UNUSED *self, PyObject *args) {
    int key, val;
    if (!PyArg_ParseTuple(args, "ii", &key, &val)) return NULL;
    glfwWindowHint(key, val);
    Py_RETURN_NONE;
}


// }}}

static PyObject *
toggle_secure_input(PYNOARG) {
#ifdef __APPLE__
    cocoa_toggle_secure_keyboard_entry();
#endif
    Py_RETURN_NONE;
}

static PyObject *
macos_cycle_through_os_windows(PyObject *self UNUSED, PyObject *backwards) {
#ifdef __APPLE__
    glfwCocoaCycleThroughOSWindows(PyObject_IsTrue(backwards));
#else
    (void)backwards;
#endif
    Py_RETURN_NONE;
}


static PyObject *
cocoa_hide_app(PYNOARG) {
#ifdef __APPLE__
    cocoa_hide();
#endif
    Py_RETURN_NONE;
}

static PyObject *
cocoa_hide_other_apps(PYNOARG) {
#ifdef __APPLE__
    cocoa_hide_others();
#endif
    Py_RETURN_NONE;
}

static void
ring_audio_bell(OSWindow *w) {
    static monotonic_t last_bell_at = -1;
    monotonic_t now = monotonic();
    if (last_bell_at >= 0 && now - last_bell_at <= ms_to_monotonic_t(100ll)) return;
    last_bell_at = now;
#ifdef __APPLE__
    (void)w;
    cocoa_system_beep(OPT(bell_path));
#else
    if (OPT(bell_path)) play_canberra_sound(OPT(bell_path), "kitty bell", true, "event", OPT(bell_theme));
    else {
        if (!global_state.is_wayland || !glfwWaylandBeep(w ? w->handle : NULL)) play_canberra_sound("bell", "kitty bell", false, "event", OPT(bell_theme));
    }
#endif
}

static PyObject *
ring_bell(PyObject *self UNUSED, PyObject *args) {
    unsigned long long os_window_id = 0;
    if (!PyArg_ParseTuple(args, "|K", &os_window_id)) return NULL;
    OSWindow *w = os_window_for_id(os_window_id);
    ring_audio_bell(w);
    Py_RETURN_NONE;
}

static PyObject *
request_attention(PyObject *self UNUSED, PyObject *args) {
    unsigned long long os_window_id;
    if (!PyArg_ParseTuple(args, "K", &os_window_id)) return NULL;
    OSWindow *w = os_window_for_id(os_window_id);
    if (w && w->handle) glfwRequestWindowAttention(w->handle);
    Py_RETURN_NONE;
}


static PyObject *
get_content_scale_for_window(PYNOARG) {
    OSWindow *w = global_state.callback_os_window ? global_state.callback_os_window : global_state.os_windows;
    float xscale, yscale;
    glfwGetWindowContentScale(w->handle, &xscale, &yscale);
    return Py_BuildValue("ff", xscale, yscale);
}

static void
activation_token_callback(GLFWwindow *window UNUSED, const char *token, void *data) {
    if (!token || !token[0]) {
        token = "";
        log_error("Wayland: Did not get activation token from compositor. Use a better compositor.");
    }
    PyObject *ret = PyObject_CallFunction(data, "s", token);
    if (ret == NULL) PyErr_Print();
    else Py_DECREF(ret);
    Py_CLEAR(data);
}

void
run_with_activation_token_in_os_window(OSWindow *w, PyObject *callback) {
    if (global_state.is_wayland) {
        Py_INCREF(callback);
        glfwWaylandRunWithActivationToken(w->handle, activation_token_callback, callback);
    }
}

static PyObject *
toggle_fullscreen(PyObject UNUSED *self, PyObject *args) {
    id_type os_window_id = 0;
    if (!PyArg_ParseTuple(args, "|K", &os_window_id)) return NULL;
    OSWindow *w = os_window_id ? os_window_for_id(os_window_id) : current_os_window();
    if (!w) Py_RETURN_NONE;
    if (toggle_fullscreen_for_os_window(w)) { Py_RETURN_TRUE; }
    Py_RETURN_FALSE;
}

static PyObject *
toggle_maximized(PyObject UNUSED *self, PyObject *args) {
    id_type os_window_id = 0;
    if (!PyArg_ParseTuple(args, "|K", &os_window_id)) return NULL;
    OSWindow *w = os_window_id ? os_window_for_id(os_window_id) : current_os_window();
    if (!w) Py_RETURN_NONE;
    if (toggle_maximized_for_os_window(w)) { Py_RETURN_TRUE; }
    Py_RETURN_FALSE;
}

static PyObject *
cocoa_minimize_os_window(PyObject UNUSED *self, PyObject *args) {
    id_type os_window_id = 0;
    if (!PyArg_ParseTuple(args, "|K", &os_window_id)) return NULL;
#ifdef __APPLE__
    OSWindow *w = os_window_id ? os_window_for_id(os_window_id) : current_os_window();
    if (!w || !w->handle || w->is_layer_shell) Py_RETURN_NONE;
    if (!glfwGetCocoaWindow) {
        PyErr_SetString(PyExc_RuntimeError, "Failed to load glfwGetCocoaWindow");
        return NULL;
    }
    void *window = glfwGetCocoaWindow(w->handle);
    if (!window) Py_RETURN_NONE;
    cocoa_minimize(window);
#else
    PyErr_SetString(PyExc_RuntimeError, "cocoa_minimize_os_window() is only supported on macOS");
    return NULL;
#endif
    Py_RETURN_NONE;
}

static PyObject *
change_os_window_state(PyObject *self UNUSED, PyObject *args) {
    int state;
    id_type wid = 0;
    if (!PyArg_ParseTuple(args, "i|K", &state, &wid)) return NULL;
    OSWindow *w = wid ? os_window_for_id(wid) : current_os_window();
    if (!w || !w->handle) Py_RETURN_NONE;
    if (state < WINDOW_NORMAL || state > WINDOW_MINIMIZED) {
        PyErr_SetString(PyExc_ValueError, "Unknown window state");
        return NULL;
    }
    change_state_for_os_window(w, state);
    Py_RETURN_NONE;
}

static PyObject *
get_os_window_geometry(PyObject *self UNUSED, PyObject *args) {
    // The geometry needed to re-create the OS Window, for fullscreen windows this is the geometry from before they were made fullscreen
    id_type wid;
    if (!PyArg_ParseTuple(args, "K", &wid)) return NULL;
    OSWindow *w = os_window_for_id(wid);
    if (!w || !w->handle || w->is_layer_shell) Py_RETURN_NONE;
    int x = 0, y = 0, width = 0, height = 0, state = WINDOW_NORMAL;
    glfwGetWindowSize(w->handle, &width, &height);
    if (!global_state.is_wayland) glfwGetWindowPos(w->handle, &x, &y);
    if (is_os_window_fullscreen(w)) {
        state = WINDOW_FULLSCREEN;
        if (w->before_fullscreen.is_set) {
            width = w->before_fullscreen.w;
            height = w->before_fullscreen.h;
            x = w->before_fullscreen.x;
            y = w->before_fullscreen.y;
        }
    } else if (glfwGetWindowAttrib(w->handle, GLFW_ICONIFIED)) state = WINDOW_MINIMIZED;
    else if (glfwGetWindowAttrib(w->handle, GLFW_MAXIMIZED)) state = WINDOW_MAXIMIZED;
    return Py_BuildValue("{si si si si si}", "x", x, "y", y, "width", width, "height", height, "state", state);
}

void
request_window_attention(id_type kitty_window_id, bool audio_bell) {
    OSWindow *w = os_window_for_kitty_window(kitty_window_id);
    if (w) {
        if (audio_bell) ring_audio_bell(w);
        if (OPT(window_alert_on_bell)) glfwRequestWindowAttention(w->handle);
#ifdef __APPLE__
        if (OPT(macos_dock_badge_on_bell)) cocoa_set_dock_badge("!");
#endif
        glfwPostEmptyEvent();
    }
}

void
set_os_window_title(OSWindow *w, const char *title) {
    if (!title) {
        if (global_state.is_wayland) glfwWaylandRedrawCSDWindowTitle(w->handle);
        return;
    }
    RAII_ALLOC(char, buf, strip_csi_dup(title));
    if (!buf) {
        log_error("Out of memory setting the OS window title");
        return;
    }
    glfwSetWindowTitle(w->handle, buf);
    // The native tab label shows what the window title shows, without escape codes
    native_ui_title_changed(w, buf);
}

void
hide_mouse(OSWindow *w) {
    glfwSetInputMode(w->handle, GLFW_CURSOR, GLFW_CURSOR_HIDDEN);
    w->mouse_activate_deadline = -1;
}

bool
is_mouse_hidden(OSWindow *w) {
    return w->handle && glfwGetInputMode(w->handle, GLFW_CURSOR) == GLFW_CURSOR_HIDDEN;
}


void
swap_window_buffers(OSWindow *os_window) {
    if (glfwAreSwapsAllowed(os_window->handle)) {
        scale_output_to_hdr_white_level(os_window);
        glfwSwapBuffers(os_window->handle);
        os_window->last_frame_swap_at = monotonic();
        os_window->keep_rendering_till_swap = 0;
    }
}

void
wakeup_main_loop(void) {
    glfwPostEmptyEvent();
}

bool
is_os_window_potentially_visible(OSWindow *w) {
    return (glfwGetWindowAttrib(w->handle, GLFW_ICONIFIED) || !glfwGetWindowAttrib(w->handle, GLFW_VISIBLE) || glfwGetWindowAttrib(w->handle, GLFW_OCCLUDED))
               ? false
               : true;
}

bool
should_os_window_be_rendered(OSWindow *w) {
    return is_os_window_potentially_visible(w) && glfwAreSwapsAllowed(w->handle);
}

static const char *display_kinds[] = {"unknown", "lcd", "oled", "eink"}, *display_colors[] = {"rgb", "gray", "mono"}, *display_gamuts[] = {"unknown", "srgb", "p3", "rec2020"};

static const char *
display_name(const char **names, size_t count, const char *val, const char *fallback) {
    for (size_t i = 0; i < count; i++) if (!strcmp(names[i], val)) return names[i];
    return fallback;
}

static bool
display_bits(const char *value, int *out) {
    if (!*value) return false;
    int bits = 0;
    for (; *value; value++) {
        if (*value < '0' || *value > '9' || bits > (INT_MAX - (*value - '0')) / 10) return false;
        bits = bits * 10 + (*value - '0');
    }
    *out = bits;
    return true;
}

// Whether a list of key=value pairs has the key
static bool
display_spec_has_key(const char *spec, const char *key) {
    const size_t n = strlen(key);
    for (const char *p = spec; p && *p;) {
        while (*p == ' ') p++;
        if (strncmp(p, key, n) == 0 && p[n] == '=') return true;
        while (*p && *p != ' ') p++;
    }
    return false;
}

static void
clear_channel_widths(DisplayInfo *d) {
    d->bits = d->red_bits = d->green_bits = d->blue_bits = d->gray_bits = 0;
    d->precision = "unknown";
}

// Applies the key=value pairs of spec, see the display_info option, labelling the precision they give with label.
// Returns false when out of memory, having applied nothing.
static bool
apply_display_spec(DisplayInfo *d, const char *spec, const char *label, bool allow_kind, bool *color_declared) {
    if (!spec || !spec[0]) return true;
    RAII_ALLOC(char, buf, strdup(spec));
    if (!buf) {
        log_error("Out of memory applying the display properties: %s", spec);
        return false;
    }
    char *saveptr = NULL;
    const char *detected_color = d->color;
    int bits = -1, red_bits = -1, green_bits = -1, blue_bits = -1, gray_bits = -1;
    for (char *tok = strtok_r(buf, " ", &saveptr); tok; tok = strtok_r(NULL, " ", &saveptr)) {
        char *val = strchr(tok, '=');
        if (!val) continue;
        *val++ = 0;
        if (!strcmp(tok, "kind")) {
            if (allow_kind) d->kind = display_name(display_kinds, arraysz(display_kinds), val, d->kind);
        } else if (!strcmp(tok, "color")) {
            const char *c = display_name(display_colors, arraysz(display_colors), val, NULL);
            if (c) {
                d->color = c;
                if (color_declared) *color_declared = true;
            }
        } else if (!strcmp(tok, "gamut")) d->gamut = display_name(display_gamuts, arraysz(display_gamuts), val, d->gamut);
        else if (!strcmp(tok, "bits")) display_bits(val, &bits);
        else if (!strcmp(tok, "red_bits")) display_bits(val, &red_bits);
        else if (!strcmp(tok, "green_bits")) display_bits(val, &green_bits);
        else if (!strcmp(tok, "blue_bits")) display_bits(val, &blue_bits);
        else if (!strcmp(tok, "gray_bits")) display_bits(val, &gray_bits);
        else if (!strcmp(tok, "headroom")) d->headroom = (float)atof(val);
        else if (!strcmp(tok, "scale")) d->scale = (float)atof(val);
        else if (!strcmp(tok, "period")) d->period_us = atoi(val);
        else if (!strcmp(tok, "ppi")) d->ppi = (float)atof(val);
    }
    // An RGB framebuffer does not establish the precision of a gray panel.
    if (d->color != detected_color) clear_channel_widths(d);
    if (d->color == display_colors[GLFW_DISPLAY_COLOR_RGB]) {
        if (bits >= 0) d->red_bits = d->green_bits = d->blue_bits = bits;
        if (red_bits >= 0) d->red_bits = red_bits;
        if (green_bits >= 0) d->green_bits = green_bits;
        if (blue_bits >= 0) d->blue_bits = blue_bits;
        d->gray_bits = 0;
        d->bits = d->red_bits == d->green_bits && d->red_bits == d->blue_bits ? d->red_bits : 0;
        if (bits >= 0 || red_bits >= 0 || green_bits >= 0 || blue_bits >= 0) d->precision = label;
    } else {
        if (bits >= 0) d->gray_bits = bits;
        if (gray_bits >= 0) d->gray_bits = gray_bits;
        if (d->color == display_colors[GLFW_DISPLAY_COLOR_MONO]) {
            // Monochrome has exactly two levels. Use color=gray for more.
            d->gray_bits = 1;
            if (d->color != detected_color) d->precision = label;
        }
        d->bits = d->gray_bits;
        d->red_bits = d->green_bits = d->blue_bits = 0;
        if (bits >= 0 || gray_bits >= 0) d->precision = label;
    }
    return true;
}

static void
display_info_from(OSWindow *w, const GLFWdisplayinfo *g, const MonitorIdentity *monitor, DisplayInfo *d) {
    *d = (DisplayInfo){.kind = display_kinds[g->kind], .color = display_colors[g->color], .gamut = display_gamuts[g->gamut],
        .bits = g->bits, .red_bits = g->red_bits, .green_bits = g->green_bits, .blue_bits = g->blue_bits, .gray_bits = g->gray_bits,
        .precision = g->bits || g->red_bits || g->green_bits || g->blue_bits || g->gray_bits ? "framebuffer" : "unknown",
        .period_us = g->period_us, .headroom = w ? effective_hdr_headroom(w) : 1.f, .scale = g->scale, .ppi = g->ppi, .output_type = "unknown",
        .appearance = appearance_name(desktop_appearance(
            glfwGetCurrentSystemColorTheme ? glfwGetCurrentSystemColorTheme(false) : GLFW_COLOR_SCHEME_NO_PREFERENCE)),
        .monitor = monitor};
    // What the surface Silkie draws into holds, as OpenGL says once the window has been drawn
    if (w && w->linear_output_checked) {
        const int r = w->output.red_bits, gr = w->output.green_bits, b = w->output.blue_bits;
        d->output_bits = r == gr && r == b ? r : 0;
        if (r > 0 && gr > 0 && b > 0) d->output_type = w->output.is_float ? "float" : "fixed";
        d->output_dither = output_dither_bits(w);
    }
    // What is known of the monitor beyond what the OS says: its EDID, the built-in table, then the monitor_info option
    bool color_declared = false;
    if (monitor) {
        if (monitor->edid_grayscale && d->color == display_colors[GLFW_DISPLAY_COLOR_RGB]) {
            d->color = display_colors[GLFW_DISPLAY_COLOR_GRAY];
            clear_channel_widths(d);
            color_declared = true;
        }
        const KnownMonitor *k = monitor->known;
        if (k) {
            d->kind = display_kinds[k->kind];
            if (k->color >= 0) {
                const char *before = d->color;
                d->color = display_colors[k->color];
                color_declared = true;
                if (d->color != before) clear_channel_widths(d);
                if (k->color != GLFW_DISPLAY_COLOR_RGB) {
                    d->gray_bits = k->color == GLFW_DISPLAY_COLOR_MONO ? 1 : k->gray_bits;
                    if (d->gray_bits) d->precision = "model";
                    d->bits = d->gray_bits;
                    d->red_bits = d->green_bits = d->blue_bits = 0;
                }
            }
        }
        for (size_t i = 0; i < OPT(monitor_info).count; i++) {
            if (monitor_matches(monitor, OPT(monitor_info).matches[i]))
                apply_display_spec(d, OPT(monitor_info).specs[i], "configured", true, &color_declared);
        }
    }
    if (OPT(eink_mode)) {
        // As before monitors were told apart, e-paper whose colors nothing declares shows gray
        d->kind = display_kinds[GLFW_DISPLAY_KIND_EINK];
        if (!color_declared && !display_spec_has_key(OPT(display_info), "color") && d->color == display_colors[GLFW_DISPLAY_COLOR_RGB]) {
            d->color = display_colors[GLFW_DISPLAY_COLOR_GRAY];
            clear_channel_widths(d);
        }
    }
    d->eink = (d->kind == display_kinds[GLFW_DISPLAY_KIND_EINK] ? EINK_REFRESH : 0) |
              (d->color != display_colors[GLFW_DISPLAY_COLOR_RGB] ? EINK_GRAY : 0);
    if (d->eink & EINK_REFRESH) {
        d->eink_scheme = resolve_eink_color_scheme(OPT(eink_color_scheme), d->appearance);
    }
    // Overrides for what the OS cannot tell programs, which change nothing else
    apply_display_spec(d, OPT(display_info), "configured", !OPT(eink_mode), NULL);
    apply_display_accessibility(d, (glfwGetDisplayAccessibility ? glfwGetDisplayAccessibility() : 0) | fallback_accessibility);
}

// The monitor the window is on, NULL when not known
static const MonitorIdentity *
window_monitor_identity(OSWindow *w) {
    GLFWmonitoridentity g;
    bool has_identity;
    if (test_monitor_identity(&g, &has_identity)) return has_identity ? intern_monitor_identity(&g) : NULL;
    if (!w || !w->handle || !glfwGetWindowMonitorIdentity(w->handle, &g)) return NULL;
    return intern_monitor_identity(&g);
}

void
os_window_display_info(OSWindow *w, DisplayInfo *d) {
    // The display the window is on, see docs/display-protocol.rst
    GLFWdisplayinfo g = {0};
    if (w && w->handle) glfwGetWindowDisplayInfo(w->handle, &g);
    display_info_from(w, &g, window_monitor_identity(w), d);
}

// Takes in what is known now of the display of the window and returns whether what Silkie does for it changed: e-paper
// behavior and black on white, see os_window_is_eink(). Like the depth of the display, a change is acted on once it
// has lasted, so a window dragged across the boundary between two displays does not flip back and forth.
// explicit is for a change the user made, such as of eink_mode, which is acted on at once.
bool
update_eink_state(OSWindow *w, const DisplayInfo *d, bool explicit, monotonic_t now, monotonic_t *wait) {
    const unsigned before = w->eink.known ? w->eink.acted : 0;
    if (explicit) w->eink.known = false;
    debounce_display_change(&w->eink, d->eink, now, wait);
    return w->eink.acted != before;
}

// For --debug-rendering and remote control: the monitor and what is done for it
void
log_window_monitor(OSWindow *w, const DisplayInfo *d) {
    if (w->logged_monitor == d->monitor) return;
    w->logged_monitor = d->monitor;
    const MonitorIdentity *m = d->monitor;
    if (!m) {
        debug_rendering("OS window %llu is on an unknown monitor\n", w->id);
        return;
    }
    char product[16] = "";
    if (m->product >= 0) snprintf(product, sizeof(product), "0x%04X", (unsigned)m->product);
#define S(x) (m->x ? m->x : "")
    debug_rendering("OS window %llu is on the monitor connector=%s make=%s model=%s mfg=%s product=%s description=%s edid=%s known=%s:"
        " kind=%s color=%s gray_bits=%d\n", w->id, S(connector), S(make), S(model), m->mfg, product, S(description),
        m->edid_source[0] ? m->edid_source : "none", m->known ? m->known->name : "no", d->kind, d->color, d->gray_bits);
#undef S
}

unsigned
os_window_refresh_period_us(OSWindow *w) {
    // The monitor the window overlaps most, the primary one when positions are unknown
    int count = 0, wx = 0, wy = 0, ww = 0, wh = 0, best_overlap = -1;
    const GLFWvidmode *best = NULL;
    GLFWmonitor **monitors = glfwGetMonitors(&count);
    if (!global_state.is_wayland) {
        glfwGetWindowPos(w->handle, &wx, &wy);
        glfwGetWindowSize(w->handle, &ww, &wh);
    }
    for (int i = 0; i < count; i++) {
        const GLFWvidmode *vm = glfwGetVideoMode(monitors[i]);
        if (!vm) continue;
        int mx, my;
        glfwGetMonitorPos(monitors[i], &mx, &my);
        int overlap = MAX(0, MIN(wx + ww, mx + vm->width) - MAX(wx, mx)) * MAX(0, MIN(wy + wh, my + vm->height) - MAX(wy, my));
        if (overlap > best_overlap) {
            best = vm;
            best_overlap = overlap;
        }
    }
    return best && best->refreshRate > 0 ? 1000000u / (unsigned)best->refreshRate : 0;
}

static PyObject *
primary_monitor_size(PYNOARG) {
    GLFWmonitor *monitor = glfwGetPrimaryMonitor();
    const GLFWvidmode *mode = glfwGetVideoMode(monitor);
    if (mode == NULL) {
        PyErr_SetString(PyExc_ValueError, "Failed to get video mode for primary monitor");
        return NULL;
    }
    return Py_BuildValue("ii", mode->width, mode->height);
}

static PyObject *
get_monitor_workarea(PYNOARG) {
    int count = 0;
    GLFWmonitor **monitors = glfwGetMonitors(&count);
    if (count <= 0 || !monitors) return PyTuple_New(0);
    RAII_PyObject(result, PyTuple_New(count));
    if (!result) return NULL;
    for (int i = 0; i < count; i++) {
        int xpos, ypos, width, height;
        glfwGetMonitorWorkarea(monitors[i], &xpos, &ypos, &width, &height);
        PyObject *monitor_workarea = Py_BuildValue("iiii", xpos, ypos, width, height);
        if (!monitor_workarea) return NULL;
        PyTuple_SET_ITEM(result, i, monitor_workarea);
    }
    return Py_NewRef(result);
}

// The monitor an OS window is on and what is known of it, for remote control, None for no such OS window
static PyObject *
os_window_monitor_info(PyObject *self UNUSED, PyObject *os_wid) {
    OSWindow *w = os_window_for_id(PyLong_AsUnsignedLongLong(os_wid));
    if (PyErr_Occurred()) return NULL;
    if (!w) Py_RETURN_NONE;
    DisplayInfo d;
    os_window_display_info(w, &d);
    RAII_PyObject(monitor, monitor_identity_as_dict(d.monitor));
    if (!monitor) return NULL;
    return Py_BuildValue("{sO ss ss si sO sO}", "monitor", monitor, "kind", d.kind, "color", d.color, "gray_bits", d.gray_bits, "eink",
        os_window_is_eink(w) ? Py_True : Py_False, "gray", os_window_is_gray(w) ? Py_True : Py_False);
}

// test only: what is reported and done for an OS window that moves between monitors, as a sequence of (milliseconds,
// identity), the identity being a dict as for set_test_monitor_identity() or None for an unknown monitor
static PyObject *
simulate_monitor_changes(PyObject *self UNUSED, PyObject *ticks) {
    RAII_PyObject(seq, PySequence_Fast(ticks, "expected a sequence of (milliseconds, identity)"));
    if (!seq) return NULL;
    RAII_ALLOC(OSWindow, w, calloc(1, sizeof(OSWindow)));
    if (!w) return PyErr_NoMemory();
    RAII_PyObject(ans, PyList_New(0));
    if (!ans) return NULL;
    RAII_PyObject(module, PyImport_ImportModule("kitty.fast_data_types"));
    if (!module) return NULL;
    RAII_PyObject(setter, PyObject_GetAttrString(module, "set_test_monitor_identity"));
    if (!setter) return NULL;
    for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
        long long ms;
        PyObject *identity;
        if (!PyArg_ParseTuple(PySequence_Fast_GET_ITEM(seq, i), "LO", &ms, &identity)) return NULL;
        RAII_PyObject(r, PyObject_CallFunctionObjArgs(setter, identity, NULL));
        if (!r) return NULL;
        GLFWdisplayinfo g = {0};
        DisplayInfo d;
        display_info_from(NULL, &g, window_monitor_identity(NULL), &d);
        const monotonic_t now = ms_to_monotonic_t(ms);
        const bool changed = update_eink_state(w, &d, false, now, NULL);
        RAII_PyObject(state, Py_BuildValue("{ss ss si sO sO sO}", "kind", d.kind, "color", d.color, "gray_bits", d.gray_bits, "eink",
            os_window_is_eink(w) ? Py_True : Py_False, "gray", os_window_is_gray(w) ? Py_True : Py_False, "changed", changed ? Py_True : Py_False));
        if (!state || PyList_Append(ans, state) != 0) return NULL;
    }
    RAII_PyObject(r, PyObject_CallFunction(setter, "Op", Py_None, 0));
    if (!r) return NULL;
    return Py_NewRef(ans);
}

static PyObject *
get_monitor_names(PYNOARG) {
    int count = 0;
    GLFWmonitor **monitors = glfwGetMonitors(&count);
    if (count <= 0 || !monitors) return PyTuple_New(0);
    RAII_PyObject(result, PyTuple_New(count));
    if (!result) return NULL;
    for (int i = 0; i < count; i++) {
        const char *name = glfwGetMonitorName(monitors[i]);
        const char *description = glfwGetMonitorDescription(monitors[i]);
        PyObject *x = Py_BuildValue("ss", name, description);
        if (!x) return NULL;
        PyTuple_SET_ITEM(result, i, x);
    }
    return Py_NewRef(result);
}


static PyObject *
primary_monitor_content_scale(PYNOARG) {
    GLFWmonitor *monitor = glfwGetPrimaryMonitor();
    float xscale = 1.0, yscale = 1.0;
    if (monitor) glfwGetMonitorContentScale(monitor, &xscale, &yscale);
    return Py_BuildValue("ff", xscale, yscale);
}

static PyObject *
x11_display(PYNOARG) {
    if (glfwGetX11Display) {
        return PyLong_FromVoidPtr(glfwGetX11Display());
    } else log_error("Failed to load glfwGetX11Display");
    Py_RETURN_NONE;
}

static PyObject *
wayland_compositor_data(PYNOARG) {
    pid_t pid = -1;
    const char *missing_capabilities = NULL;
    if (global_state.is_wayland && glfwWaylandCompositorPID) {
        pid = glfwWaylandCompositorPID();
        missing_capabilities = glfwWaylandMissingCapabilities();
    }
    return Py_BuildValue("Ls", (long long)pid, missing_capabilities);
}

static PyObject *
x11_window_id(PyObject UNUSED *self, PyObject *os_wid) {
    OSWindow *w = os_window_for_id(PyLong_AsUnsignedLongLong(os_wid));
    if (!w) {
        PyErr_SetString(PyExc_ValueError, "No OSWindow with the specified id found");
        return NULL;
    }
    if (!glfwGetX11Window) {
        PyErr_SetString(PyExc_RuntimeError, "Failed to load glfwGetX11Window");
        return NULL;
    }
    return PyLong_FromUnsignedLong(glfwGetX11Window(w->handle));
}

static PyObject *
cocoa_window_id(PyObject UNUSED *self, PyObject *os_wid) {
    OSWindow *w = os_window_for_id(PyLong_AsUnsignedLongLong(os_wid));
    if (!w) {
        PyErr_SetString(PyExc_ValueError, "No OSWindow with the specified id found");
        return NULL;
    }
    if (!glfwGetCocoaWindow) {
        PyErr_SetString(PyExc_RuntimeError, "Failed to load glfwGetCocoaWindow");
        return NULL;
    }
#ifdef __APPLE__
    return Py_BuildValue("l", (long)cocoa_window_number(glfwGetCocoaWindow(w->handle)));
#else
    PyErr_SetString(PyExc_RuntimeError, "cocoa_window_id() is only supported on Mac");
    return NULL;
#endif
}

static GLFWCursorShape
pointer_name_to_glfw_name(const char *name) {
    /* start name to glfw (auto generated by gen-key-constants.py do not edit) */
    if (strcmp(name, "arrow") == 0) return GLFW_DEFAULT_CURSOR;
    if (strcmp(name, "beam") == 0) return GLFW_TEXT_CURSOR;
    if (strcmp(name, "text") == 0) return GLFW_TEXT_CURSOR;
    if (strcmp(name, "pointer") == 0) return GLFW_POINTER_CURSOR;
    if (strcmp(name, "hand") == 0) return GLFW_POINTER_CURSOR;
    if (strcmp(name, "help") == 0) return GLFW_HELP_CURSOR;
    if (strcmp(name, "wait") == 0) return GLFW_WAIT_CURSOR;
    if (strcmp(name, "progress") == 0) return GLFW_PROGRESS_CURSOR;
    if (strcmp(name, "crosshair") == 0) return GLFW_CROSSHAIR_CURSOR;
    if (strcmp(name, "cell") == 0) return GLFW_CELL_CURSOR;
    if (strcmp(name, "vertical-text") == 0) return GLFW_VERTICAL_TEXT_CURSOR;
    if (strcmp(name, "move") == 0) return GLFW_MOVE_CURSOR;
    if (strcmp(name, "e-resize") == 0) return GLFW_E_RESIZE_CURSOR;
    if (strcmp(name, "ne-resize") == 0) return GLFW_NE_RESIZE_CURSOR;
    if (strcmp(name, "nw-resize") == 0) return GLFW_NW_RESIZE_CURSOR;
    if (strcmp(name, "n-resize") == 0) return GLFW_N_RESIZE_CURSOR;
    if (strcmp(name, "se-resize") == 0) return GLFW_SE_RESIZE_CURSOR;
    if (strcmp(name, "sw-resize") == 0) return GLFW_SW_RESIZE_CURSOR;
    if (strcmp(name, "s-resize") == 0) return GLFW_S_RESIZE_CURSOR;
    if (strcmp(name, "w-resize") == 0) return GLFW_W_RESIZE_CURSOR;
    if (strcmp(name, "ew-resize") == 0) return GLFW_EW_RESIZE_CURSOR;
    if (strcmp(name, "ns-resize") == 0) return GLFW_NS_RESIZE_CURSOR;
    if (strcmp(name, "nesw-resize") == 0) return GLFW_NESW_RESIZE_CURSOR;
    if (strcmp(name, "nwse-resize") == 0) return GLFW_NWSE_RESIZE_CURSOR;
    if (strcmp(name, "zoom-in") == 0) return GLFW_ZOOM_IN_CURSOR;
    if (strcmp(name, "zoom-out") == 0) return GLFW_ZOOM_OUT_CURSOR;
    if (strcmp(name, "alias") == 0) return GLFW_ALIAS_CURSOR;
    if (strcmp(name, "copy") == 0) return GLFW_COPY_CURSOR;
    if (strcmp(name, "not-allowed") == 0) return GLFW_NOT_ALLOWED_CURSOR;
    if (strcmp(name, "no-drop") == 0) return GLFW_NO_DROP_CURSOR;
    if (strcmp(name, "grab") == 0) return GLFW_GRAB_CURSOR;
    if (strcmp(name, "grabbing") == 0) return GLFW_GRABBING_CURSOR;
    /* end name to glfw */
    return GLFW_INVALID_CURSOR;
}

static PyObject *
is_css_pointer_name_valid(PyObject *self UNUSED, PyObject *name) {
    if (!PyUnicode_Check(name)) {
        PyErr_SetString(PyExc_TypeError, "pointer name must be a string");
        return NULL;
    }
    const char *q = PyUnicode_AsUTF8(name);
    if (strcmp(q, "default") == 0) { Py_RETURN_TRUE; }
    if (parse_pointer_image(q, &(PointerImage){0})) { Py_RETURN_TRUE; }
    if (pointer_name_to_glfw_name(q) == GLFW_INVALID_CURSOR) { Py_RETURN_FALSE; }
    Py_RETURN_TRUE;
}

static const char *
glfw_name_to_css_pointer_name(GLFWCursorShape q) {
    switch (q) {
        case GLFW_INVALID_CURSOR: return "";
        /* start glfw to css (auto generated by gen-key-constants.py do not edit) */
        case GLFW_DEFAULT_CURSOR: return "default";
        case GLFW_TEXT_CURSOR: return "text";
        case GLFW_POINTER_CURSOR: return "pointer";
        case GLFW_HELP_CURSOR: return "help";
        case GLFW_WAIT_CURSOR: return "wait";
        case GLFW_PROGRESS_CURSOR: return "progress";
        case GLFW_CROSSHAIR_CURSOR: return "crosshair";
        case GLFW_CELL_CURSOR: return "cell";
        case GLFW_VERTICAL_TEXT_CURSOR: return "vertical-text";
        case GLFW_MOVE_CURSOR: return "move";
        case GLFW_E_RESIZE_CURSOR: return "e-resize";
        case GLFW_NE_RESIZE_CURSOR: return "ne-resize";
        case GLFW_NW_RESIZE_CURSOR: return "nw-resize";
        case GLFW_N_RESIZE_CURSOR: return "n-resize";
        case GLFW_SE_RESIZE_CURSOR: return "se-resize";
        case GLFW_SW_RESIZE_CURSOR: return "sw-resize";
        case GLFW_S_RESIZE_CURSOR: return "s-resize";
        case GLFW_W_RESIZE_CURSOR: return "w-resize";
        case GLFW_EW_RESIZE_CURSOR: return "ew-resize";
        case GLFW_NS_RESIZE_CURSOR: return "ns-resize";
        case GLFW_NESW_RESIZE_CURSOR: return "nesw-resize";
        case GLFW_NWSE_RESIZE_CURSOR: return "nwse-resize";
        case GLFW_ZOOM_IN_CURSOR: return "zoom-in";
        case GLFW_ZOOM_OUT_CURSOR: return "zoom-out";
        case GLFW_ALIAS_CURSOR: return "alias";
        case GLFW_COPY_CURSOR: return "copy";
        case GLFW_NOT_ALLOWED_CURSOR: return "not-allowed";
        case GLFW_NO_DROP_CURSOR: return "no-drop";
        case GLFW_GRAB_CURSOR: return "grab";
        case GLFW_GRABBING_CURSOR:
            return "grabbing";
            /* end glfw to css */
    }
    return "";
}

static PyObject *
pointer_name_to_css_name(PyObject *self UNUSED, PyObject *name) {
    if (!PyUnicode_Check(name)) {
        PyErr_SetString(PyExc_TypeError, "pointer name must be a string");
        return NULL;
    }
    GLFWCursorShape s = pointer_name_to_glfw_name(PyUnicode_AsUTF8(name));
    return PyUnicode_FromString(glfw_name_to_css_pointer_name(s));
}

static PyObject *
set_custom_cursor(PyObject *self UNUSED, PyObject *args) {
    int x = 0, y = 0;
    Py_ssize_t sz;
    PyObject *images;
    const char *shape;
    if (!PyArg_ParseTuple(args, "sO!|ii", &shape, &PyTuple_Type, &images, &x, &y)) return NULL;
    static GLFWimage gimages[16] = {{0}};
    size_t count = MIN((size_t)PyTuple_GET_SIZE(images), arraysz(gimages));
    for (size_t i = 0; i < count; i++) {
        if (!PyArg_ParseTuple(PyTuple_GET_ITEM(images, i), "s#ii", &gimages[i].pixels, &sz, &gimages[i].width, &gimages[i].height)) return NULL;
        if ((Py_ssize_t)gimages[i].width * gimages[i].height * 4 != sz) {
            PyErr_SetString(PyExc_ValueError, "The image data size does not match its width and height");
            return NULL;
        }
    }
    GLFWCursorShape gshape = pointer_name_to_glfw_name(shape);
    if (gshape == GLFW_INVALID_CURSOR) {
        PyErr_Format(PyExc_KeyError, "Unknown pointer shape: %s", shape);
        return NULL;
    }
    GLFWcursor *c = glfwCreateCursor(gimages, x, y, count);
    if (c == NULL) {
        PyErr_SetString(PyExc_ValueError, "Failed to create custom cursor from specified images");
        return NULL;
    }
    if (cursors[gshape].initialized && cursors[gshape].is_custom && cursors[gshape].glfw) { glfwDestroyCursor(cursors[gshape].glfw); }
    cursors[gshape].initialized = true;
    cursors[gshape].is_custom = true;
    cursors[gshape].glfw = c;
    Py_RETURN_NONE;
}

#ifdef __APPLE__
void
get_cocoa_key_equivalent(uint32_t key, int mods, char *cocoa_key, size_t key_sz, int *cocoa_mods) {
    memset(cocoa_key, 0, key_sz);
    // Menu accelerators come from silkie.conf, i.e. they are named in post-remap
    // terms. Invert the remap so the menu bar displays and triggers on the
    // physical key that now produces that modifier. Leaving cocoa_key empty
    // makes the caller skip this accelerator, which is what we want whenever the
    // physical combination cannot be named: Cocoa has no flag for hyper or meta,
    // so emitting one would silently produce a key equivalent with NO modifiers
    // at all - e.g. a bare "q" that quits kitty.
    int physical_mods;
    if (!invert_modifier_remap(mods, &physical_mods)) return;
    if (physical_mods & ~(GLFW_MOD_SHIFT | GLFW_MOD_CONTROL | GLFW_MOD_ALT | GLFW_MOD_SUPER | GLFW_MOD_CAPS_LOCK)) return;
    uint32_t ans = glfwGetCocoaKeyEquivalent(key, physical_mods, cocoa_mods);
    if (ans) encode_utf8(ans, cocoa_key);
}

static void
cocoa_frame_request_callback(GLFWwindow *window) {
    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        if (global_state.os_windows[i].handle == window) {
            global_state.os_windows[i].render_state = RENDER_FRAME_READY;
            global_state.os_windows[i].last_render_frame_received_at = monotonic();
            request_tick_callback();
            break;
        }
    }
}

void
request_frame_render(OSWindow *w) {
    glfwCocoaRequestRenderFrame(w->handle, cocoa_frame_request_callback);
    w->render_state = RENDER_FRAME_REQUESTED;
}

static PyObject *
py_recreate_global_menu(PyObject *self UNUSED, PyObject *args UNUSED) {
    cocoa_recreate_global_menu();
    Py_RETURN_NONE;
}

static PyObject *
py_clear_global_shortcuts(PyObject *self UNUSED, PyObject *args UNUSED) {
    cocoa_clear_global_shortcuts();
    Py_RETURN_NONE;
}
#else

static void
wayland_frame_request_callback(id_type os_window_id) {
    for (size_t i = 0; i < global_state.num_os_windows; i++) {
        if (global_state.os_windows[i].id == os_window_id) {
            global_state.os_windows[i].render_state = RENDER_FRAME_READY;
            global_state.os_windows[i].last_render_frame_received_at = monotonic();
            request_tick_callback();
            break;
        }
    }
}

void
request_frame_render(OSWindow *w) {
    // Some Wayland compositors are too fragile to handle multiple
    // render frame requests, see https://github.com/kovidgoyal/kitty/issues/2329
    if (w->render_state != RENDER_FRAME_REQUESTED) {
        w->render_state = RENDER_FRAME_REQUESTED;
        glfwRequestWaylandFrameEvent(w->handle, w->id, wayland_frame_request_callback);
    }
}

void
dbus_notification_created_callback(unsigned long long notification_id, uint32_t new_notification_id, void *data UNUSED) {
    unsigned long new_id = new_notification_id;
    send_dbus_notification_event_to_python("created", notification_id, new_id);
}

static PyObject *
dbus_send_notification(PyObject *self UNUSED, PyObject *args, PyObject *kw) {
    int timeout = -1, urgency = 1;
    unsigned int replaces = 0;
    GLFWDBUSNotificationData d = {0};
    static const char *kwlist[] = {
        "app_name", "app_icon", "title", "body", "actions", "timeout", "urgency", "replaces", "category", "muted", "desktop_entry", NULL};
    PyObject *actions = NULL;
    if (!PyArg_ParseTupleAndKeywords(
            args,
            kw,
            "ssssO!|iiIsps",
            (char **)kwlist,
            &d.app_name,
            &d.icon,
            &d.summary,
            &d.body,
            &PyDict_Type,
            &actions,
            &timeout,
            &urgency,
            &replaces,
            &d.category,
            &d.muted,
            &d.desktop_entry))
        return NULL;
    if (!glfwDBusUserNotify) {
        PyErr_SetString(PyExc_RuntimeError, "Failed to load glfwDBusUserNotify, did you call glfw_init?");
        return NULL;
    }
    d.timeout = timeout;
    d.urgency = urgency & 3;
    d.replaces = replaces;
    RAII_ALLOC(const char *, aclist, calloc(2 * PyDict_Size(actions), sizeof(d.actions[0])));
    if (!aclist) { return PyErr_NoMemory(); }
    PyObject *key, *value;
    Py_ssize_t pos = 0;
    d.num_actions = 0;
    while (PyDict_Next(actions, &pos, &key, &value)) {
        if (!PyUnicode_Check(key) || !PyUnicode_Check(value)) {
            PyErr_SetString(PyExc_TypeError, "actions must be strings");
            return NULL;
        }
        if (PyUnicode_GET_LENGTH(key) == 0) {
            PyErr_SetString(PyExc_TypeError, "action names must be non-empty strings");
            return NULL;
        }
        aclist[d.num_actions] = PyUnicode_AsUTF8(key);
        if (!aclist[d.num_actions++]) return NULL;
        aclist[d.num_actions] = PyUnicode_AsUTF8(value);
        if (!aclist[d.num_actions++]) return NULL;
    }
    d.actions = aclist;
    unsigned long long notification_id = glfwDBusUserNotify(&d, dbus_notification_created_callback, NULL);
    return PyLong_FromUnsignedLongLong(notification_id);
}

static PyObject *
dbus_close_notification(PyObject *self UNUSED, PyObject *args) {
    unsigned int id;
    if (!PyArg_ParseTuple(args, "I", &id)) return NULL;
    GLFWDBUSNotificationData d = {.timeout = -9999, .urgency = 255};
    if (!glfwDBusUserNotify) {
        PyErr_SetString(PyExc_RuntimeError, "Failed to load glfwDBusUserNotify, did you call glfw_init?");
        return NULL;
    }
    if (glfwDBusUserNotify(&d, NULL, &id)) Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}

static PyObject *
dbus_set_launcher_entry(PyObject *self UNUSED, PyObject *args) {
    const char *app_uri;
    long long count;
    int urgent;
    if (!PyArg_ParseTuple(args, "sLp", &app_uri, &count, &urgent)) return NULL;
    // Not every build of GLFW has it, and without a session bus there is nobody to tell
    if (!glfwDBusSetLauncherEntry) Py_RETURN_FALSE;
    if (glfwDBusSetLauncherEntry(app_uri, count, urgent)) Py_RETURN_TRUE;
    Py_RETURN_FALSE;
}


#endif

static PyObject *
get_click_interval(PyObject *self UNUSED, PyObject *args UNUSED) {
    return PyFloat_FromDouble(monotonic_t_to_s_double(OPT(click_interval)));
}

static PyObject *
glfw_get_keyboard_repeat_interval(PyObject *self UNUSED, PyObject *args UNUSED) {
#define DEFAULT_KEYBOARD_REPEAT_INTERVAL_MS 30ll
    monotonic_t interval = ms_to_monotonic_t(DEFAULT_KEYBOARD_REPEAT_INTERVAL_MS);
    glfwGetKeyboardRepeatDelay(NULL, &interval);
    return PyFloat_FromDouble(monotonic_t_to_s_double(interval));
#undef DEFAULT_KEYBOARD_REPEAT_INTERVAL_MS
}

id_type
add_main_loop_timer(monotonic_t interval, bool repeats, timer_callback_fun callback, void *callback_data, timer_callback_fun free_callback) {
    return glfwAddTimer(interval, repeats, callback, callback_data, free_callback);
}

void
update_main_loop_timer(id_type timer_id, monotonic_t interval, monotonic_t tolerance, bool enabled) {
    glfwUpdateTimerWithTolerance(timer_id, interval, tolerance, enabled);
}

void
remove_main_loop_timer(id_type timer_id) {
    glfwRemoveTimer(timer_id);
}

void
run_main_loop(tick_callback_fun cb, void *cb_data) {
    glfwRunMainLoop(cb, cb_data);
}

void
stop_main_loop(void) {
    glfwStopMainLoop();
}

static PyObject *
strip_csi(PyObject *self UNUSED, PyObject *src) {
    if (!PyUnicode_Check(src)) {
        PyErr_SetString(PyExc_TypeError, "Unicode string expected");
        return NULL;
    }
    Py_ssize_t sz;
    const char *title = PyUnicode_AsUTF8AndSize(src, &sz);
    if (!title) return NULL;
    RAII_ALLOC(char, buf, malloc(sz + 1));
    if (!buf) { return PyErr_NoMemory(); }
    strip_csi_(title, buf, sz + 1);
    return PyUnicode_FromString(buf);
}

void
set_ignore_os_keyboard_processing(bool enabled) {
    glfwSetIgnoreOSKeyboardProcessing(enabled);
}

// set_options() runs before glfw is loaded at startup, and again on every config
// reload, so push the table from both places and no-op until glfw exists.
void
push_modifier_remap_to_glfw(void) {
    if (glfw_is_loaded) glfwSetModifierRemap(OPT(modifier_remap));
}

static void
decref_pyobj(void *x) {
    Py_XDECREF(x);
}

static GLFWDataChunk
get_clipboard_data(const char *mime_type, void *iter, GLFWClipboardType ct) {
    GLFWDataChunk ans = {.iter = iter, .free = decref_pyobj};
    if (global_state.boss == NULL) return ans;
    if (iter == NULL) {
        PyObject *c = PyObject_GetAttrString(global_state.boss, ct == GLFW_PRIMARY_SELECTION ? "primary_selection" : "clipboard");
        if (c == NULL) { return ans; }
        PyObject *i = PyObject_CallFunction(c, "s", mime_type);
        Py_DECREF(c);
        if (!i) { return ans; }
        ans.iter = i;
        return ans;
    }
    if (mime_type == NULL) {
        Py_XDECREF(iter);
        return ans;
    }

    PyObject *ret = PyObject_CallFunctionObjArgs(iter, NULL);
    if (ret == NULL) return ans;
    ans.data = PyBytes_AS_STRING(ret);
    ans.sz = PyBytes_GET_SIZE(ret);
    ans.free_data = ret;
    return ans;
}

static PyObject *
set_clipboard_data_types(PyObject *self UNUSED, PyObject *args) {
    PyObject *mta;
    int ctype;
    if (!PyArg_ParseTuple(args, "iO!", &ctype, &PyTuple_Type, &mta)) return NULL;
    if (glfwSetClipboardDataTypes) {
        const char **mime_types = calloc(PyTuple_GET_SIZE(mta), sizeof(char *));
        if (!mime_types) return PyErr_NoMemory();
        for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(mta); i++) mime_types[i] = PyUnicode_AsUTF8(PyTuple_GET_ITEM(mta, i));
        glfwSetClipboardDataTypes(ctype, mime_types, PyTuple_GET_SIZE(mta), get_clipboard_data);
        free(mime_types);
    } else log_error("GLFW not initialized cannot set clipboard data");
    if (PyErr_Occurred()) return NULL;
    Py_RETURN_NONE;
}

static bool
write_clipboard_data(void *callback, const char *data, size_t sz) {
    Py_ssize_t z = sz;
    if (data == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "is_self_offer");
        return false;
    }
    PyObject *ret = PyObject_CallFunction(callback, "y#", data, z);
    bool ok = false;
    if (ret != NULL) {
        ok = true;
        Py_DECREF(ret);
    }
    return ok;
}

static PyObject *
get_clipboard_mime(PyObject *self UNUSED, PyObject *args) {
    int ctype;
    const char *mime;
    PyObject *callback;
    if (!PyArg_ParseTuple(args, "izO", &ctype, &mime, &callback)) return NULL;
    glfwGetClipboard(ctype, mime, write_clipboard_data, callback);
    if (PyErr_Occurred()) return NULL;
    Py_RETURN_NONE;
}

static PyObject *
is_layer_shell_supported(PyObject *self UNUSED, PyObject *args UNUSED) {
    return Py_NewRef(glfwIsLayerShellSupported() ? Py_True : Py_False);
}

static PyObject *
toggle_os_window_visibility(PyObject *self UNUSED, PyObject *args, PyObject *kw) {
    unsigned long long wid;
    int set_visible = -1, move_to_active_screen = 0;
    static const char *kwlist[] = {"os_window_id", "visible", "move_to_active_screen", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kw, "K|pp", (char **)kwlist, &wid, &set_visible, &move_to_active_screen)) return NULL;
    OSWindow *w = os_window_for_id(wid);
    if (!w || !w->handle) Py_RETURN_FALSE;
    bool is_visible = glfwGetWindowAttrib(w->handle, GLFW_VISIBLE) != 0;
    if (set_visible == -1) set_visible = !is_visible;
    else if (set_visible == is_visible) Py_RETURN_FALSE;
    set_os_window_visibility(w, set_visible, move_to_active_screen);
    Py_RETURN_TRUE;
}

static PyObject *
layer_shell_config_for_os_window(PyObject *self UNUSED, PyObject *wid) {
    if (!PyLong_Check(wid)) {
        PyErr_SetString(PyExc_TypeError, "os_window_id must be a int");
        return NULL;
    }
    id_type id = PyLong_AsUnsignedLongLong(wid);
    OSWindow *w = os_window_for_id(id);
    if (!w || !w->handle) Py_RETURN_NONE;
    const GLFWLayerShellConfig *c = glfwGetLayerShellConfig(w->handle);
    if (!c) Py_RETURN_NONE;
    return layer_shell_config_to_python(c);
}

static PyObject *
set_layer_shell_config(PyObject *self UNUSED, PyObject *args) {
    unsigned long long wid;
    PyObject *pylsc;
    if (!PyArg_ParseTuple(args, "KO", &wid, &pylsc)) return NULL;
    OSWindow *window = os_window_for_id(wid);
    if (!window || !window->handle || !window->is_layer_shell) Py_RETURN_FALSE;
    GLFWLayerShellConfig lsc = {0};
    if (!layer_shell_config_from_python(pylsc, &lsc)) return NULL;
    return Py_NewRef(set_layer_shell_config_for(window, &lsc) ? Py_True : Py_False);
}

static PyObject *
grab_keyboard(PyObject *self UNUSED, PyObject *action) {
    return Py_NewRef(glfwGrabKeyboard(action == Py_None ? 2 : PyObject_IsTrue(action)) ? Py_True : Py_False);
}

static PyObject *
draw_single_line_of_text(PyObject *self UNUSED, PyObject *args, PyObject *kw) {
    unsigned long long os_window_id;
    const char *text;
    unsigned int fg, bg;
    int width, padding_y = 2, max_width = 0;
    static const char *kwlist[] = {"os_window_id", "text", "fg", "bg", "width", "padding_y", "max_width", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kw, "KsIIi|ip", (char **)kwlist, &os_window_id, &text, &fg, &bg, &width, &padding_y, &max_width)) return NULL;
    OSWindow *w = os_window_for_id(os_window_id);
    if (!w || !w->fonts_data) {
        PyErr_SetString(PyExc_KeyError, "OS Window with specified id does not exist or has no fonts data");
        return NULL;
    }
    double font_sz_pts = w->fonts_data->font_sz_in_pts;
    double ydpi = w->fonts_data->logical_dpi_y;
    size_t height = (size_t)w->fonts_data->fcm.cell_height + padding_y;
    size_t buf_sz = (size_t)width * height * 4;
    RAII_PyObject(ans, PyBytes_FromStringAndSize(NULL, buf_sz));
    if (!ans) return NULL;
    size_t actual_width = width;
    if (!draw_window_title(font_sz_pts, ydpi, text, fg, bg, (uint8_t *)PyBytes_AS_STRING(ans), width, height, max_width ? &actual_width : NULL)) {
        if (!PyErr_Occurred()) PyErr_SetString(PyExc_RuntimeError, "Failed to render text");
        return NULL;
    }
    if (actual_width < (size_t)width) {
        if (_PyBytes_Resize(&ans, actual_width * height * 4) < 0) return NULL;
    }
    return Py_BuildValue("Oi", ans, (int)actual_width);
}

static bool
get_thumbnail(PyObject *thumbnails, GLFWimage *thumbnail, int idx) {
    RAII_PyObject(t, PySequence_GetItem(thumbnails, idx));
    if (!PyTuple_Check(t) || PyTuple_GET_SIZE(t) != 3) {
        PyErr_SetString(PyExc_TypeError, "thumbnail must be a 3-tuple");
        return false;
    }
    thumbnail->pixels = (uint8_t *)PyBytes_AS_STRING(PyTuple_GET_ITEM(t, 0));
    thumbnail->width = PyLong_AsUnsignedLong(PyTuple_GET_ITEM(t, 1));
    thumbnail->height = PyLong_AsUnsignedLong(PyTuple_GET_ITEM(t, 2));
    return true;
}

bool
change_drag_image(int idx) {
    if (!global_state.drag_source.from_os_window) return false;
    OSWindow *w = os_window_for_id(global_state.drag_source.from_os_window);
    if (!w || !w->handle) {
        errno = EINVAL;
        return false;
    }
    if (global_state.drag_source.thumbnail_idx == idx) return true;
    GLFWimage thumbnail = {0};
    if (idx >= 0 && global_state.drag_source.thumbnails && idx < PySequence_Size(global_state.drag_source.thumbnails)) {
        if (!get_thumbnail(global_state.drag_source.thumbnails, &thumbnail, idx)) {
            errno = ENOMEM;
            PyErr_Clear();
            return NULL;
        }
        global_state.drag_source.thumbnail_idx = idx;
    } else global_state.drag_source.thumbnail_idx = -1;
    errno = glfwStartDrag(w->handle, NULL, 0, thumbnail.pixels ? &thumbnail : NULL, -2, false);
    return errno == 0;
}

static PyObject *
change_drag_thumbnail(PyObject *self UNUSED, PyObject *args) {
    unsigned long long os_window_id;
    int idx = -1;
    if (!PyArg_ParseTuple(args, "K|i", &os_window_id, &idx)) return NULL;
    if (global_state.drag_source.thumbnail_idx == idx) Py_RETURN_NONE;
    OSWindow *w = os_window_for_id(os_window_id);
    if (!w || !w->handle) {
        PyErr_SetString(PyExc_KeyError, "OS Window with specified id does not exist");
        return NULL;
    }
    GLFWimage thumbnail = {0};
    if (idx >= 0 && global_state.drag_source.thumbnails && idx < PySequence_Size(global_state.drag_source.thumbnails)) {
        if (!get_thumbnail(global_state.drag_source.thumbnails, &thumbnail, idx)) return NULL;
        global_state.drag_source.thumbnail_idx = idx;
    } else global_state.drag_source.thumbnail_idx = -1;
    global_state.drag_source.from_os_window = w->id;
    global_state.drag_source.from_window = 0;
    errno = glfwStartDrag(w->handle, NULL, 0, thumbnail.pixels ? &thumbnail : NULL, -2, false);
    if (errno != 0) {
        PyErr_SetFromErrno(PyExc_OSError);
        return NULL;
    }
    Py_RETURN_NONE;
}

int
start_window_drag(Window *w, bool in_test_mode) {
    OSWindow *osw = os_window_for_kitty_window(w->id);
    if (!osw || (!in_test_mode && !osw->handle)) return EINVAL;
    if (!in_test_mode && !(
                             // Deny the drag start if mouse is not still pressed and over the originating window
                             osw->mouse_button_pressed[GLFW_MOUSE_BUTTON_LEFT] && global_state.mouse_hover_in_window == w->id))
        return EPERM;
    RAII_ALLOC(GLFWDragSourceItem, items, calloc(w->drag_source.num_mimes, sizeof(GLFWDragSourceItem)));
    if (!items) return ENOMEM;
    for (size_t i = 0; i < w->drag_source.num_mimes; i++) {
        items[i].mime_type = w->drag_source.items[i].mime_type;
        items[i].is_remote_client = w->drag_source.is_remote_client;
        items[i].optional_data = (char *)w->drag_source.items[i].optional_data;
        items[i].data_size = w->drag_source.items[i].data_size;
#ifndef __APPLE__
        if (w->drag_source.is_remote_client && w->drag_source.items[i].is_uri_list) {
            // On platforms other than macOS we treat the request for data for
            // this MIME type as a trigger to start remote download. On macOS
            // requests for individual items from this list will come in.
            items[i].optional_data = NULL;
            items[i].data_size = 0;
        }
#endif
    }
    size_t num_images = 0;
    for (size_t i = 0; i < arraysz(w->drag_source.images); i++)
        if (w->drag_source.images[i].data) num_images++;
    RAII_PyObject(images, PyTuple_New(num_images));
    if (!images) {
        PyErr_Clear();
        return ENOMEM;
    }
    for (size_t i = 0, n = 0; i < arraysz(w->drag_source.images); i++) {
        if (w->drag_source.images[i].data) {
            PyObject *t = Py_BuildValue(
                "y#ii", w->drag_source.images[i].data, w->drag_source.images[i].sz, w->drag_source.images[i].width, w->drag_source.images[i].height);
            if (!t) {
                PyErr_Clear();
                return ENOMEM;
            }
            PyTuple_SET_ITEM(images, n, t);
            n++;
        }
    }
    GLFWimage thumbnail = {0};
    if (w->drag_source.img_idx < num_images && !get_thumbnail(images, &thumbnail, w->drag_source.img_idx)) return ENOMEM;
    free_drag_source();
    global_state.drag_source.thumbnails = Py_NewRef(images);
    global_state.drag_source.is_active = true;
    global_state.drag_source.needs_toplevel_on_wayland = true;
    global_state.drag_source.from_window = w->id;
    global_state.drag_source.from_os_window = osw->id;
    global_state.drag_source.thumbnail_idx = w->drag_source.img_idx < num_images ? (int)w->drag_source.img_idx : -1;
    global_state.tracked_drag_in_window = 0; // this is now an OS global drag
    if (in_test_mode) return 0;
    GLFWDragOperationType ops = GLFW_DRAG_OPERATION_NONE;
    if (w->drag_source.allowed_operations & 1) ops |= GLFW_DRAG_OPERATION_COPY;
    if (w->drag_source.allowed_operations & 2) ops |= GLFW_DRAG_OPERATION_MOVE;
    int ret = glfwStartDrag(osw->handle, items, w->drag_source.num_mimes, thumbnail.pixels ? &thumbnail : NULL, ops, true);
    if (ret != 0) free_drag_source();
    return ret;
}


static PyObject *
start_drag_with_data(PyObject *self UNUSED, PyObject *args, PyObject *kw) {
    static const char *kwlist[] = {"os_window_id", "data_map", "thumbnails", "operations", NULL};
    unsigned long long os_window_id;
    PyObject *data_map;
    int operations = GLFW_DRAG_OPERATION_MOVE;
    PyObject *thumbnails = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "KO!|Oi", (char **)kwlist, &os_window_id, &PyDict_Type, &data_map, &thumbnails, &operations)) return NULL;
    OSWindow *w = os_window_for_id(os_window_id);
    if (!w || !w->handle) {
        PyErr_SetString(PyExc_KeyError, "OS Window with specified id does not exist");
        return NULL;
    }
    GLFWimage thumbnail = {0};
    if (!PySequence_Check(thumbnails)) {
        PyErr_SetString(PyExc_TypeError, "thumbnails must be a sequence");
        return NULL;
    }
    if (thumbnails && PySequence_Size(thumbnails) && !get_thumbnail(thumbnails, &thumbnail, 0)) return NULL;
    RAII_ALLOC(GLFWDragSourceItem, items, calloc(PyDict_Size(data_map), sizeof(GLFWDragSourceItem)));
    if (!items) {
        PyErr_NoMemory();
        return NULL;
    }
    PyObject *key, *value;
    Py_ssize_t pos = 0;
    size_t num = 0;
    bool needs_toplevel_on_wayland = false;
    while (PyDict_Next(data_map, &pos, &key, &value)) {
        if (!PyUnicode_Check(key)) {
            PyErr_SetString(PyExc_TypeError, "data_map must have string keys");
            return NULL;
        }
        if (!PyBytes_Check(value)) {
            PyErr_SetString(PyExc_TypeError, "data_map must have bytes values");
            return NULL;
        }
        GLFWDragSourceItem *item = items + num++;
        item->mime_type = PyUnicode_AsUTF8(key);
        item->optional_data = PyBytes_AS_STRING(value);
        item->data_size = PyBytes_GET_SIZE(value);
        if (global_state.is_wayland) {
            int mime_num = is_droppable_mime(item->mime_type);
            if (mime_num == TAB_DRAG_MIME_NUMBER || mime_num == WINDOW_DRAG_MIME_NUMBER) needs_toplevel_on_wayland = true;
        }
    }
    free_drag_source();
    global_state.drag_source.is_active = true;
    global_state.drag_source.needs_toplevel_on_wayland = needs_toplevel_on_wayland;
    global_state.drag_source.drag_data = Py_NewRef(data_map);
    if (thumbnails) global_state.drag_source.thumbnails = Py_NewRef(thumbnails);
    global_state.drag_source.thumbnail_idx = thumbnail.pixels ? 0 : -1;
    errno = glfwStartDrag(w->handle, items, num, thumbnail.pixels ? &thumbnail : NULL, operations, needs_toplevel_on_wayland);
    if (errno != 0) {
        PyErr_SetFromErrno(PyExc_OSError);
        free_drag_source();
        return NULL;
    }
    Py_RETURN_NONE;
}

// Boilerplate {{{

static PyMethodDef module_methods[] = {
    METHODB(set_desktop_appearance_fallback, METH_VARARGS),
    METHODB(set_desktop_preferred_languages, METH_O),
    METHODB(set_custom_cursor, METH_VARARGS),
    METHODB(is_css_pointer_name_valid, METH_O),
    {"toggle_os_window_visibility", (PyCFunction)(void (*)(void))(toggle_os_window_visibility), METH_VARARGS | METH_KEYWORDS, NULL},
    METHODB(layer_shell_config_for_os_window, METH_O),
    METHODB(set_layer_shell_config, METH_VARARGS),
    METHODB(grab_keyboard, METH_O),
    METHODB(pointer_name_to_css_name, METH_O),
    {"create_os_window", (PyCFunction)(void (*)(void))(create_os_window), METH_VARARGS | METH_KEYWORDS, NULL},
    {"start_drag_with_data", (PyCFunction)(void (*)(void))(start_drag_with_data), METH_VARARGS | METH_KEYWORDS, NULL},
    METHODB(change_drag_thumbnail, METH_VARARGS),
    {"draw_single_line_of_text", (PyCFunction)(void (*)(void))(draw_single_line_of_text), METH_VARARGS | METH_KEYWORDS, NULL},
    METHODB(set_default_window_icon, METH_VARARGS),
    METHODB(set_os_window_icon, METH_VARARGS),
    METHODB(set_clipboard_data_types, METH_VARARGS),
    METHODB(get_clipboard_mime, METH_VARARGS),
    METHODB(toggle_secure_input, METH_NOARGS),
    METHODB(macos_cycle_through_os_windows, METH_O),
    METHODB(get_content_scale_for_window, METH_NOARGS),
    METHODB(ring_bell, METH_VARARGS),
    METHODB(request_attention, METH_VARARGS),
    METHODB(toggle_fullscreen, METH_VARARGS),
    METHODB(toggle_maximized, METH_VARARGS),
    METHODB(change_os_window_state, METH_VARARGS),
    METHODB(get_os_window_geometry, METH_VARARGS),
    METHODB(glfw_window_hint, METH_VARARGS),
    METHODB(x11_display, METH_NOARGS),
    METHODB(wayland_compositor_data, METH_NOARGS),
    METHODB(get_click_interval, METH_NOARGS),
    METHODB(glfw_get_keyboard_repeat_interval, METH_NOARGS),
    METHODB(is_layer_shell_supported, METH_NOARGS),
    METHODB(x11_window_id, METH_O),
    METHODB(strip_csi, METH_O),
#ifndef __APPLE__
    METHODB(dbus_close_notification, METH_VARARGS),
    METHODB(dbus_set_launcher_entry, METH_VARARGS),
    METHODB(dbus_set_notification_callback, METH_O),
    METHODB(dbus_monitor_session_state, METH_O),
    {"dbus_send_notification", (PyCFunction)(void (*)(void))(dbus_send_notification), METH_KEYWORDS | METH_VARARGS, NULL},
#else
    {"cocoa_recreate_global_menu", (PyCFunction)py_recreate_global_menu, METH_NOARGS, ""},
    {"cocoa_clear_global_shortcuts", (PyCFunction)py_clear_global_shortcuts, METH_NOARGS, ""},
#endif
    METHODB(cocoa_window_id, METH_O),
    METHODB(cocoa_hide_app, METH_NOARGS),
    METHODB(cocoa_hide_other_apps, METH_NOARGS),
    METHODB(cocoa_minimize_os_window, METH_VARARGS),
    {"glfw_wayland_inject_init", (PyCFunction)glfw_wayland_inject_init, METH_VARARGS, ""},
    {"glfw_wayland_inject_terminate", (PyCFunction)glfw_wayland_inject_terminate, METH_NOARGS, ""},
    {"glfw_wayland_inject_mouse_motion_absolute", (PyCFunction)glfw_wayland_inject_mouse_motion_absolute, METH_VARARGS, ""},
    {"glfw_wayland_inject_mouse_button", (PyCFunction)glfw_wayland_inject_mouse_button, METH_VARARGS, ""},
    {"glfw_wayland_inject_key", (PyCFunction)glfw_wayland_inject_key, METH_VARARGS, ""},
    {"glfw_init", (PyCFunction)glfw_init, METH_VARARGS, ""},
    {"glfw_terminate", (PyCFunction)glfw_terminate, METH_NOARGS, ""},
    {"glfw_get_physical_dpi", (PyCFunction)glfw_get_physical_dpi, METH_NOARGS, ""},
    {"glfw_get_key_name", (PyCFunction)glfw_get_key_name, METH_VARARGS, ""},
    {"eink_color_scheme_for_appearance", eink_color_scheme_for_appearance, METH_VARARGS, ""},
    {"glfw_get_system_color_theme", (PyCFunction)glfw_get_system_color_theme, METH_VARARGS, ""},
    {"glfw_primary_monitor_size", (PyCFunction)primary_monitor_size, METH_NOARGS, ""},
    {"glfw_get_monitor_workarea", (PyCFunction)get_monitor_workarea, METH_NOARGS, ""},
    {"glfw_get_monitor_names", (PyCFunction)get_monitor_names, METH_NOARGS, ""},
    {"os_window_monitor_info", (PyCFunction)os_window_monitor_info, METH_O, ""},
    {"simulate_monitor_changes", (PyCFunction)simulate_monitor_changes, METH_O, ""},
    {"glfw_primary_monitor_content_scale", (PyCFunction)primary_monitor_content_scale, METH_NOARGS, ""},
    {NULL, NULL, 0, NULL} /* Sentinel */
};

void
cleanup_glfw(void) {
    free(preferred_languages);
    preferred_languages = NULL;
    if (logo.pixels) free((void *)logo.pixels);
    logo.pixels = NULL;
    Py_CLEAR(edge_spacing_func);
#ifndef __APPLE__
    Py_CLEAR(dbus_notification_callback);
    Py_CLEAR(dbus_session_state_callback);
    release_freetype_render_context(bold_render_ctx);
    release_freetype_render_context(normal_render_ctx);
    release_freetype_render_context(csd_title_render_ctx);
    csd_title_render_ctx = NULL;
    free(csd_title_render_ctx_key.family);
    csd_title_render_ctx_key.family = NULL;
    csd_title_render_ctx_key.initialized = false;
#endif
}

bool
init_glfw(PyObject *m) {
    if (PyModule_AddFunctions(m, module_methods) != 0) return false;
    register_at_exit_cleanup_func(GLFW_CLEANUP_FUNC, cleanup_glfw);

// constants {{{
#define ADDC(n) \
    if (PyModule_AddIntConstant(m, #n, n) != 0) return false;
    ADDC(GLFW_DRAG_OPERATION_MOVE);
    ADDC(GLFW_DRAG_OPERATION_COPY);
    ADDC(GLFW_DRAG_OPERATION_GENERIC);
    ADDC(GLFW_RELEASE);
    ADDC(GLFW_PRESS);
    ADDC(GLFW_REPEAT);
    ADDC(true);
    ADDC(false);
    ADDC(GLFW_PRIMARY_SELECTION);
    ADDC(GLFW_CLIPBOARD);
    ADDC(GLFW_LAYER_SHELL_NONE);
    ADDC(GLFW_LAYER_SHELL_PANEL);
    ADDC(GLFW_LAYER_SHELL_BACKGROUND);
    ADDC(GLFW_LAYER_SHELL_TOP);
    ADDC(GLFW_LAYER_SHELL_OVERLAY);
    ADDC(GLFW_FOCUS_NOT_ALLOWED);
    ADDC(GLFW_FOCUS_EXCLUSIVE);
    ADDC(GLFW_FOCUS_ON_DEMAND);
    ADDC(GLFW_EDGE_TOP);
    ADDC(GLFW_EDGE_BOTTOM);
    ADDC(GLFW_EDGE_LEFT);
    ADDC(GLFW_EDGE_RIGHT);
    ADDC(GLFW_EDGE_CENTER);
    ADDC(GLFW_EDGE_NONE);
    ADDC(GLFW_EDGE_CENTER_SIZED);
    ADDC(GLFW_COLOR_SCHEME_NO_PREFERENCE);
    ADDC(GLFW_COLOR_SCHEME_DARK);
    ADDC(GLFW_COLOR_SCHEME_LIGHT);

    /* start glfw functional keys (auto generated by gen-key-constants.py do not edit) */
    ADDC(GLFW_FKEY_ESCAPE);
    ADDC(GLFW_FKEY_ENTER);
    ADDC(GLFW_FKEY_TAB);
    ADDC(GLFW_FKEY_BACKSPACE);
    ADDC(GLFW_FKEY_INSERT);
    ADDC(GLFW_FKEY_DELETE);
    ADDC(GLFW_FKEY_LEFT);
    ADDC(GLFW_FKEY_RIGHT);
    ADDC(GLFW_FKEY_UP);
    ADDC(GLFW_FKEY_DOWN);
    ADDC(GLFW_FKEY_PAGE_UP);
    ADDC(GLFW_FKEY_PAGE_DOWN);
    ADDC(GLFW_FKEY_HOME);
    ADDC(GLFW_FKEY_END);
    ADDC(GLFW_FKEY_CAPS_LOCK);
    ADDC(GLFW_FKEY_SCROLL_LOCK);
    ADDC(GLFW_FKEY_NUM_LOCK);
    ADDC(GLFW_FKEY_PRINT_SCREEN);
    ADDC(GLFW_FKEY_PAUSE);
    ADDC(GLFW_FKEY_MENU);
    ADDC(GLFW_FKEY_F1);
    ADDC(GLFW_FKEY_F2);
    ADDC(GLFW_FKEY_F3);
    ADDC(GLFW_FKEY_F4);
    ADDC(GLFW_FKEY_F5);
    ADDC(GLFW_FKEY_F6);
    ADDC(GLFW_FKEY_F7);
    ADDC(GLFW_FKEY_F8);
    ADDC(GLFW_FKEY_F9);
    ADDC(GLFW_FKEY_F10);
    ADDC(GLFW_FKEY_F11);
    ADDC(GLFW_FKEY_F12);
    ADDC(GLFW_FKEY_F13);
    ADDC(GLFW_FKEY_F14);
    ADDC(GLFW_FKEY_F15);
    ADDC(GLFW_FKEY_F16);
    ADDC(GLFW_FKEY_F17);
    ADDC(GLFW_FKEY_F18);
    ADDC(GLFW_FKEY_F19);
    ADDC(GLFW_FKEY_F20);
    ADDC(GLFW_FKEY_F21);
    ADDC(GLFW_FKEY_F22);
    ADDC(GLFW_FKEY_F23);
    ADDC(GLFW_FKEY_F24);
    ADDC(GLFW_FKEY_F25);
    ADDC(GLFW_FKEY_F26);
    ADDC(GLFW_FKEY_F27);
    ADDC(GLFW_FKEY_F28);
    ADDC(GLFW_FKEY_F29);
    ADDC(GLFW_FKEY_F30);
    ADDC(GLFW_FKEY_F31);
    ADDC(GLFW_FKEY_F32);
    ADDC(GLFW_FKEY_F33);
    ADDC(GLFW_FKEY_F34);
    ADDC(GLFW_FKEY_F35);
    ADDC(GLFW_FKEY_KP_0);
    ADDC(GLFW_FKEY_KP_1);
    ADDC(GLFW_FKEY_KP_2);
    ADDC(GLFW_FKEY_KP_3);
    ADDC(GLFW_FKEY_KP_4);
    ADDC(GLFW_FKEY_KP_5);
    ADDC(GLFW_FKEY_KP_6);
    ADDC(GLFW_FKEY_KP_7);
    ADDC(GLFW_FKEY_KP_8);
    ADDC(GLFW_FKEY_KP_9);
    ADDC(GLFW_FKEY_KP_DECIMAL);
    ADDC(GLFW_FKEY_KP_DIVIDE);
    ADDC(GLFW_FKEY_KP_MULTIPLY);
    ADDC(GLFW_FKEY_KP_SUBTRACT);
    ADDC(GLFW_FKEY_KP_ADD);
    ADDC(GLFW_FKEY_KP_ENTER);
    ADDC(GLFW_FKEY_KP_EQUAL);
    ADDC(GLFW_FKEY_KP_SEPARATOR);
    ADDC(GLFW_FKEY_KP_LEFT);
    ADDC(GLFW_FKEY_KP_RIGHT);
    ADDC(GLFW_FKEY_KP_UP);
    ADDC(GLFW_FKEY_KP_DOWN);
    ADDC(GLFW_FKEY_KP_PAGE_UP);
    ADDC(GLFW_FKEY_KP_PAGE_DOWN);
    ADDC(GLFW_FKEY_KP_HOME);
    ADDC(GLFW_FKEY_KP_END);
    ADDC(GLFW_FKEY_KP_INSERT);
    ADDC(GLFW_FKEY_KP_DELETE);
    ADDC(GLFW_FKEY_KP_BEGIN);
    ADDC(GLFW_FKEY_MEDIA_PLAY);
    ADDC(GLFW_FKEY_MEDIA_PAUSE);
    ADDC(GLFW_FKEY_MEDIA_PLAY_PAUSE);
    ADDC(GLFW_FKEY_MEDIA_REVERSE);
    ADDC(GLFW_FKEY_MEDIA_STOP);
    ADDC(GLFW_FKEY_MEDIA_FAST_FORWARD);
    ADDC(GLFW_FKEY_MEDIA_REWIND);
    ADDC(GLFW_FKEY_MEDIA_TRACK_NEXT);
    ADDC(GLFW_FKEY_MEDIA_TRACK_PREVIOUS);
    ADDC(GLFW_FKEY_MEDIA_RECORD);
    ADDC(GLFW_FKEY_LOWER_VOLUME);
    ADDC(GLFW_FKEY_RAISE_VOLUME);
    ADDC(GLFW_FKEY_MUTE_VOLUME);
    ADDC(GLFW_FKEY_LEFT_SHIFT);
    ADDC(GLFW_FKEY_LEFT_CONTROL);
    ADDC(GLFW_FKEY_LEFT_ALT);
    ADDC(GLFW_FKEY_LEFT_SUPER);
    ADDC(GLFW_FKEY_LEFT_HYPER);
    ADDC(GLFW_FKEY_LEFT_META);
    ADDC(GLFW_FKEY_RIGHT_SHIFT);
    ADDC(GLFW_FKEY_RIGHT_CONTROL);
    ADDC(GLFW_FKEY_RIGHT_ALT);
    ADDC(GLFW_FKEY_RIGHT_SUPER);
    ADDC(GLFW_FKEY_RIGHT_HYPER);
    ADDC(GLFW_FKEY_RIGHT_META);
    ADDC(GLFW_FKEY_ISO_LEVEL3_SHIFT);
    ADDC(GLFW_FKEY_ISO_LEVEL5_SHIFT);
    /* end glfw functional keys */
    // --- Modifiers ---------------------------------------------------------------
    ADDC(GLFW_MOD_SHIFT);
    ADDC(GLFW_MOD_CONTROL);
    ADDC(GLFW_MOD_ALT);
    ADDC(GLFW_MOD_SUPER);
    ADDC(GLFW_MOD_HYPER);
    ADDC(GLFW_MOD_META);
    ADDC(GLFW_MOD_KITTY);
    ADDC(GLFW_MOD_CAPS_LOCK);
    ADDC(GLFW_MOD_NUM_LOCK);

    // --- Mouse -------------------------------------------------------------------
    ADDC(GLFW_MOUSE_BUTTON_1);
    ADDC(GLFW_MOUSE_BUTTON_2);
    ADDC(GLFW_MOUSE_BUTTON_3);
    ADDC(GLFW_MOUSE_BUTTON_4);
    ADDC(GLFW_MOUSE_BUTTON_5);
    ADDC(GLFW_MOUSE_BUTTON_6);
    ADDC(GLFW_MOUSE_BUTTON_7);
    ADDC(GLFW_MOUSE_BUTTON_8);
    ADDC(GLFW_MOUSE_BUTTON_LAST);
    ADDC(GLFW_MOUSE_BUTTON_LEFT);
    ADDC(GLFW_MOUSE_BUTTON_RIGHT);
    ADDC(GLFW_MOUSE_BUTTON_MIDDLE);


    // --- Joystick ----------------------------------------------------------------
    ADDC(GLFW_JOYSTICK_1);
    ADDC(GLFW_JOYSTICK_2);
    ADDC(GLFW_JOYSTICK_3);
    ADDC(GLFW_JOYSTICK_4);
    ADDC(GLFW_JOYSTICK_5);
    ADDC(GLFW_JOYSTICK_6);
    ADDC(GLFW_JOYSTICK_7);
    ADDC(GLFW_JOYSTICK_8);
    ADDC(GLFW_JOYSTICK_9);
    ADDC(GLFW_JOYSTICK_10);
    ADDC(GLFW_JOYSTICK_11);
    ADDC(GLFW_JOYSTICK_12);
    ADDC(GLFW_JOYSTICK_13);
    ADDC(GLFW_JOYSTICK_14);
    ADDC(GLFW_JOYSTICK_15);
    ADDC(GLFW_JOYSTICK_16);
    ADDC(GLFW_JOYSTICK_LAST);


    // --- Error codes -------------------------------------------------------------
    ADDC(GLFW_NOT_INITIALIZED);
    ADDC(GLFW_NO_CURRENT_CONTEXT);
    ADDC(GLFW_INVALID_ENUM);
    ADDC(GLFW_INVALID_VALUE);
    ADDC(GLFW_OUT_OF_MEMORY);
    ADDC(GLFW_API_UNAVAILABLE);
    ADDC(GLFW_VERSION_UNAVAILABLE);
    ADDC(GLFW_PLATFORM_ERROR);
    ADDC(GLFW_FORMAT_UNAVAILABLE);

    // ---
    ADDC(GLFW_FOCUSED);
    ADDC(GLFW_ICONIFIED);
    ADDC(GLFW_RESIZABLE);
    ADDC(GLFW_VISIBLE);
    ADDC(GLFW_DECORATED);
    ADDC(GLFW_AUTO_ICONIFY);
    ADDC(GLFW_FLOATING);

    // ---
    ADDC(GLFW_RED_BITS);
    ADDC(GLFW_GREEN_BITS);
    ADDC(GLFW_BLUE_BITS);
    ADDC(GLFW_ALPHA_BITS);
    ADDC(GLFW_DEPTH_BITS);
    ADDC(GLFW_STENCIL_BITS);
    ADDC(GLFW_ACCUM_RED_BITS);
    ADDC(GLFW_ACCUM_GREEN_BITS);
    ADDC(GLFW_ACCUM_BLUE_BITS);
    ADDC(GLFW_ACCUM_ALPHA_BITS);
    ADDC(GLFW_AUX_BUFFERS);
    ADDC(GLFW_STEREO);
    ADDC(GLFW_SAMPLES);
    ADDC(GLFW_SRGB_CAPABLE);
    ADDC(GLFW_REFRESH_RATE);
    ADDC(GLFW_DOUBLEBUFFER);

    // ---
    ADDC(GLFW_CLIENT_API);
    ADDC(GLFW_CONTEXT_VERSION_MAJOR);
    ADDC(GLFW_CONTEXT_VERSION_MINOR);
    ADDC(GLFW_CONTEXT_REVISION);
    ADDC(GLFW_CONTEXT_ROBUSTNESS);
    ADDC(GLFW_OPENGL_FORWARD_COMPAT);
    ADDC(GLFW_CONTEXT_DEBUG);
    ADDC(GLFW_OPENGL_PROFILE);

    // ---
    ADDC(GLFW_OPENGL_API);
    ADDC(GLFW_OPENGL_ES_API);

    // ---
    ADDC(GLFW_NO_ROBUSTNESS);
    ADDC(GLFW_NO_RESET_NOTIFICATION);
    ADDC(GLFW_LOSE_CONTEXT_ON_RESET);

    // ---
    ADDC(GLFW_OPENGL_ANY_PROFILE);
    ADDC(GLFW_OPENGL_CORE_PROFILE);
    ADDC(GLFW_OPENGL_COMPAT_PROFILE);

    // ---
    ADDC(GLFW_CURSOR);
    ADDC(GLFW_STICKY_KEYS);
    ADDC(GLFW_STICKY_MOUSE_BUTTONS);

    // ---
    ADDC(GLFW_CURSOR_NORMAL);
    ADDC(GLFW_CURSOR_HIDDEN);
    ADDC(GLFW_CURSOR_DISABLED);

    // ---
    ADDC(GLFW_CONNECTED);
    ADDC(GLFW_DISCONNECTED);
#undef ADDC
    // }}}

    return true;
}
