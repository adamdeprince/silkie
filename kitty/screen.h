/*
 * Copyright (C) 2017 Kovid Goyal <kovid at kovidgoyal.net>
 *
 * Distributed under terms of the GPL3 license.
 */

#pragma once

#include "vt-parser.h"
#include "graphics.h"
#include "monotonic.h"
#include "line-buf.h"
#include "history.h"
#include "search.h"

typedef enum ScrollTypes { SCROLL_LINE = -999999, SCROLL_PAGE, SCROLL_FULL } ScrollType;

typedef enum SelectionAction {
    SELECTION_ACTION_CUT = 1,
    SELECTION_ACTION_SELECT_ALL = 2,
} SelectionAction;

// x/y are physical cell displacements for relative targets, logical pane coordinates for absolute targets.
typedef struct {
    long long x, y;
    unsigned kind;
    bool line_break;
} ReadingTarget;

static inline void
cell_set_reading_target(CPUCell *cell, ReadingTarget t) {
    cell->reading_direction = t.kind;
    cell->reading_break = t.line_break;
    cell->reading_x = (uint32_t)llabs(t.x);
    cell->reading_y = (uint32_t)llabs(t.y);
    cell->reading_x_negative = t.x < 0;
    cell->reading_y_negative = t.y < 0;
}

typedef struct DnDCommand {
    char type;
    unsigned more;
    uint32_t client_id;
    size_t payload_sz;
    int32_t cell_x, cell_y, pixel_x, pixel_y;
    uint32_t operation;
} DnDCommand;

typedef enum PointerPhase { POINTER_HOVER, POINTER_DOWN, POINTER_MOVE, POINTER_UP, POINTER_CANCEL, POINTER_OUT, POINTER_FRAME } PointerPhase;
// The mode bit of a tool or a finger is its kind. A pad is kind 3 and has a bit of its own
typedef enum PointerKind { POINTER_PEN = 1, POINTER_TOUCH = 2, POINTER_PAD = 3 } PointerKind;
// The bits of the mode beyond tools and fingers, and all the bits this terminal knows
typedef enum PointerMode {
    POINTER_MODE_PADS = 4,
    POINTER_MODE_IDS = 8,
    POINTER_MODE_ACTIONS = 16,
    POINTER_MODE_ACCIDENTAL = 64,  // the fingers the system takes for accidents, which are otherwise kept from the program
    POINTER_MODES = POINTER_PEN | POINTER_TOUCH | POINTER_MODE_PADS | POINTER_MODE_IDS | POINTER_MODE_ACTIONS | POINTER_MODE_ACCIDENTAL
} PointerMode;

// A tablet pointer protocol event, see docs/tablet-protocol.rst
typedef struct PointerReport {
    uint64_t participant;
    int kind, phase, contact, x, y, mods, tool, p, tx, ty, twist, tangent, z, dist, wheel, wclicks, src, major, minor, angle, w, h;
    int rx, ry;  // where a tool is on the surface of its tablet, with bit 256 of valid
    int grip;    // how hard the barrel of a tool is held, with bit 512 of valid
    int stage;   // of the force on a touchpad, only meaningful with has_stage
    bool has_stage;
    bool conf, has_conf;  // whether the system takes a finger to be meant, only meaningful with has_conf
    bool hidden;          // in the table of contacts: a finger the program is not told of, being taken for an accident
    unsigned buttons, valid;
    uint64_t device;
    unsigned long long t;
    unsigned tu;  // microseconds past t, only meaningful with has_tu
    bool has_tu;
    uint32_t ink;  // the element the terminal made for the stroke this report begins, see docs/ink-protocol.rst, 0 for none
} PointerReport;

// Terminal-side ink, see docs/ink-protocol.rst
typedef struct InkBrush {
    uint32_t image, group;        // the vector image that is drawn on and the group of it the strokes go into, no brush when image is 0
    uint32_t next_id, remaining;  // the element ids the program set aside that are left
    unsigned tools;               // the tools that draw, bit 1 << tool
    double w0, w1, exponent;      // the width at no pressure and at full pressure, and the curve between them
    char *fill;                   // the color of the strokes, as a record writes it; malloc'd, NULL when unset
} InkBrush;

typedef struct InkStroke {
    bool active;
    uint64_t device;
    int contact;
    GraphicsManager *grman;
    InkStrokeTarget target;
    uint32_t element, group;
    double w0, w1, exponent;
} InkStroke;

// A tool or a pad as it is described to the program before its first report
typedef struct PointerDevice {
    uint64_t participant;
    int kind, tool;
    unsigned axes, vid, pid;
    uint64_t device, serial, hwid;
    const char *name;  // UTF-8, NULL or empty when unknown
    // The tablet a tool is on or a pad belongs to, numbered from one among
    // those attached and zero when the system does not say which it is
    uint64_t tablet;
    // For a tool: the size of the active surface of its tablet in 1/256 of a
    // millimetre, zero when unknown, and whether that surface is a display,
    // which is 1 when it is, -1 when it is not and 0 when unknown
    unsigned w, h;
    int direct;
    // For a tool: its charge in percent, and the color (0xRRGGBB), the line
    // width in 1/256 of a millimetre and the line style that are stored in it.
    // Each is known only with its has_ flag, the style when it is not zero
    unsigned bat, pcolor, pwidth, pstyle;
    bool has_bat, has_pcolor, has_pwidth;
    // For a pad: what it has, the number of modes of each of its groups, and
    // the mode each group is in, which is NULL when that is not known
    unsigned num_buttons, num_rings, num_strips, num_dials, num_groups;
    const unsigned *num_modes, *modes;
    // For a pad: the group each of its buttons, rings, strips and dials is in,
    // -1 for one that is in no group. NULL when that is not known
    const int *button_groups, *ring_groups, *strip_groups, *dial_groups;
} PointerDevice;

// Something done with a tool that is not a button held down
typedef struct PointerAction {
    uint64_t participant;
    // state is 1 when the action began, 0 when it ended, 2 while it goes on
    // and -1 when it does not last
    int action, state, x, y, mods;
    int dx, dy;  // how far a tool moved through the air, reported with state 2
    uint64_t device;
    unsigned long long t;
    unsigned tu;
    bool has_tu;
} PointerAction;

typedef enum PointerPadControl { PAD_BUTTON = 1, PAD_RING, PAD_STRIP, PAD_DIAL, PAD_GROUP } PointerPadControl;

// A report of one control of a tablet pad
typedef struct PointerPad {
    uint64_t participant;
    PointerPadControl control;
    int index;  // of the button, ring, strip or dial, or for PAD_GROUP of the group
    // Whether the button is down, the angle of the ring, the position on the
    // strip, how far the dial turned, or the mode the group went into
    int value;
    bool stop, from_finger;  // of a ring or a strip
    int mods;
    uint64_t device;
    unsigned long long t;
    unsigned tu;
    bool has_tu;
} PointerPad;

typedef struct {
    bool mLNM, mIRM, mDECTCEM, mDECSCNM, mDECOM, mDECAWM, mDECCOLM, mDECARM, mDECCKM, mCOLOR_PREFERENCE_NOTIFICATION, mBRACKETED_PASTE, mFOCUS_TRACKING,
        mDECSACE, mHANDLE_TERMIOS_SIGNALS, mINBAND_RESIZE_NOTIFICATION, mPASTE_EVENTS, mVISIBILITY_REPORTS;
    MouseTrackingMode mouse_tracking_mode;
    MouseTrackingProtocol mouse_tracking_protocol;
} ScreenModes;

// A trackpad gesture in progress, see docs/gesture-protocol.rst
typedef struct GestureState {
    uint64_t participant;
    int kind, x, y, mods;
    unsigned fingers;  // zero when the system does not say
    double total;
} GestureState;

typedef struct {
    unsigned int x, y;
    bool in_left_half_of_cell;
} SelectionBoundary;

typedef enum SelectionExtendModes {
    EXTEND_CELL,
    EXTEND_WORD,
    EXTEND_LINE,
    EXTEND_LINE_FROM_BEGIN,
    EXTEND_LINE_FROM_POINT,
    EXTEND_WORD_AND_LINE_FROM_POINT
} SelectionExtendMode;

typedef struct {
    index_type x, x_limit;
} XRange;

typedef struct {
    int y, y_limit;
    XRange first, body, last;
} IterationData;

typedef struct {
    SelectionBoundary start, end, input_start, input_current;
    unsigned int start_scrolled_by, end_scrolled_by;
    bool rectangle_select, adjusting_start, is_hyperlink;
    IterationData last_rendered;
    int sort_y, sort_x;
    struct {
        SelectionBoundary start, end;
        unsigned int scrolled_by;
    } initial_extent;
} Selection;

typedef struct {
    Selection *items;
    size_t count, capacity, last_rendered_count;
    bool in_progress, extension_in_progress;
    SelectionExtendMode extend_mode;
} Selections;

typedef struct {
    uint8_t stack[16], count;
    PointerImage images[16]; // for IMAGE_POINTER entries
} PointerShapeStack;

#define SAVEPOINTS_SZ 256

typedef struct CharsetState {
    uint32_t *zero, *one, *current, current_num;
} CharsetState;

typedef struct {
    Cursor cursor;
    bool mDECOM, mDECAWM, mDECSCNM;
    CharsetState charset;
    bool is_valid;
} Savepoint;


typedef struct {
    PyObject *overlay_text;
    CPUCell *cpu_cells;
    GPUCell *gpu_cells;
    index_type xstart, ynum, xnum, cursor_x, text_len;
    // Position of the IME cursor inside the pre-edit text in unicode code points, negative if unknown
    int preedit_cursor;
    bool is_active;
    bool is_dirty;
    struct {
        CPUCell *cpu_cells;
        GPUCell *gpu_cells;
        Cursor cursor;
    } original_line;
    struct {
        index_type x, y;
    } last_ime_pos;
    // The cursor position last sent as the IME anchor outside of a composition, see sync_ime_position_with_cursor()
    struct {
        index_type x, y;
        bool valid;
    } last_ime_cursor;
} OverlayLine;

typedef struct ExtraCursor {
    CursorShape shape;
    index_type cell;
} ExtraCursor;

struct MonitorIdentity;
typedef struct { // see docs/display-protocol.rst
    const char *kind, *color, *gamut, *precision, *output_type, *appearance, *eink_scheme;
    int bits, red_bits, green_bits, blue_bits, gray_bits, output_bits, output_dither;
    unsigned period_us;
    float headroom, scale, ppi;
    bool high_contrast, differentiate_without_color;
    // The monitor, NULL when not known. Interned, so a different monitor is a different pointer, see monitor_info.c
    const struct MonitorIdentity *monitor;
    // What Silkie does for this display, EINK_REFRESH and EINK_GRAY, from what is known of it before the display_info
    // option, which changes only what programs are told
    unsigned eink;
} DisplayInfo;

typedef struct ExtraCursors {
    ExtraCursor *locations;
    unsigned count, capacity;
    struct {
        DynamicColor cursor, text;
    } color;
    bool dirty;
} ExtraCursors;


typedef struct {
    PyObject_HEAD

        unsigned int columns,
        lines, margin_top, margin_bottom, scrolled_by, pixel_scroll_offset_y;
    unsigned flow, default_flow, physical_lines, physical_columns;
    ReadingTarget reading_target;
    CellPixelSize cell_size;
    PaneMagnification magnification;
    double desktop_magnification;
    unsigned reported_raster_scale;
    monotonic_t raster_resize_at;
    id_type render_font_group;
    OverlayLine overlay_line;
    id_type window_id;
    Selections selections, url_ranges;
    PyObject *application_selection;
    unsigned selection_actions;
    uint32_t application_actions;
    struct {
        unsigned int scrolled_by;
        index_type lines, columns;
        color_type cursor_bg;
        CursorRenderInfo cursor;
    } last_rendered;
    bool is_dirty, scroll_changed, reload_all_gpu_data, sgr_blink_was_used, has_translucent_cells;
    // The texture the deep color table of the text cache is drawn from, see
    // deep-colors.h, owned by the renderer
    struct {
        uint32_t texture_id;
        unsigned width, height;
    } deep_colors_gpu;
    // set once a multiline (scale > 1) char has been drawn, used to skip scanning for such chars in hot paths
    bool multiline_chars_used;
    // set when multiline chars may be cut off at the bottom of the main ([0]) or
    // alternate ([1]) screen, which only happens when scrolling down, used to
    // avoid scanning for them on every linefeed
    bool multiline_chars_cut_off_at_bottom[2];
    Cursor *cursor;
    Savepoint main_savepoint, alt_savepoint;
    PyObject *callbacks, *test_child;
    TextCache *text_cache;
    LineBuf *linebuf, *main_linebuf, *alt_linebuf;
    GraphicsManager *grman, *main_grman, *alt_grman;
    HistoryBuf *historybuf;
    bool *tabstops, *main_tabstops, *alt_tabstops;
    ScreenModes modes, saved_modes;
    unsigned scroll_reports;  // version of the scroll protocol the child asked for, 0 when off
    ColorProfile *color_profile;
    monotonic_t start_visual_bell_at;
    // Shell integration (OSC 133) command state and alternate screen
    // changes, used by custom shaders. Times are zero until the first change.
    struct {
        monotonic_t started_at, finished_at;
        bool running;
    } command_state;
    struct {
        monotonic_t entered_at, exited_at;
    } alternate_screen;
    monotonic_t start_drag_overlay_at; // 0 = inactive
    uint8_t drag_overlay_quadrant;     // 1=left 2=right 3=top 4=bottom 0=none

    uint8_t *write_buf;
    size_t write_buf_sz, write_buf_used, write_buf_start;
    pthread_mutex_t write_buf_lock;

    CursorRenderInfo cursor_render_info;
    struct {
        unsigned mode;  // the kinds of gesture the child asked for, see docs/gesture-protocol.rst, 0 when off
        GestureState *active;  // indexed by participant and kind
        size_t count, capacity;
    } gesture;

    DisableLigature disable_ligatures;
    PyObject *marker;
    // Find: the search of this screen and its matches, NULL until the first search, see search.c
    ScreenSearch *search;
    bool has_focus;
    uint8_t visibility_state; // 0 = unknown, 1 = potentially visible, 2 = not visible
    bool display_events; // display protocol mode, see docs/display-protocol.rst
    uint8_t keyboard_participant_events; // bit 0 keyboard reports, bit 1 paired mouse reports
    bool low_latency; // skip input batching for this window, see docs/latency-protocol.rst
    struct {
        bool on, pending; // frame presentation feedback, see docs/frame-protocol.rst
        unsigned seq;
    } frame_feedback;
    bool has_activity_since_last_focus;
    bool track_activity;
    // minimum_contrast as a percentage, set for this window by its profile, tab or
    // itself, see Window.set_minimum_contrast(). When not set the global options apply.
    struct {
        double value;
        bool is_set;
    } minimum_contrast;
    hyperlink_id_type active_hyperlink_id;
    HYPERLINK_POOL_HANDLE hyperlink_pool;
    ANSIBuf as_ansi_buf;
    char_type last_graphic_char;
    uint8_t main_key_encoding_flags[8], alt_key_encoding_flags[8], *key_encoding_flags;
    struct {
        monotonic_t start, duration;
    } ignore_bells;
    union {
        struct {
            unsigned int redraws_prompts_at_all : 1;
            unsigned int uses_special_keys_for_cursor_movement : 1;
            unsigned int supports_click_events : 1;
            unsigned int relative_click_events : 1;
        };
        unsigned int val;
    } prompt_settings;
    char display_window_char;
    ProgressBarState progress_state;
    uint8_t progress_percent;                   // 0-100
    monotonic_t progress_indeterminate_anim_at; // animation start time for indeterminate progress
    struct {
        char ch;
        uint8_t *canvas;
        size_t requested_height, width_px, height_px;
    } last_rendered_window_char;
    struct {
        // The row of the visited line in the coordinate system used by
        // range_line_(): 0 is the top of the live screen and negative rows are
        // in the scrollback. This is the only position that is kept up to date
        // as lines move, the scroll offset is derived from it when needed.
        int row;
        // The viewport row the line was visited at, used only as a hint for
        // where to show it when jumping back to it.
        index_type preferred_y;
        bool is_set;
    } last_visited_prompt;
    PyObject *last_reported_cwd;
    struct {
        hyperlink_id_type id;
        index_type x, y;
        bool has_detected_url;
    } current_hyperlink_under_mouse;
    PointerShapeStack main_pointer_shape_stack, alternate_pointer_shape_stack;
    Parser *vt_parser;
    struct {
        monotonic_t expires_at;
        Cursor cursor;
        ColorProfile color_profile;
        bool inverted, cell_data_updated, cursor_visible, pixel_scroll, on_main_screen;
        unsigned int scrolled_by, pixel_scroll_offset_y, history_count;
        LineBuf *linebuf;
        GraphicsManager *grman;
        Selections selections, url_ranges;
        ExtraCursors extra_cursors;
    } paused_rendering;
    CharsetState charset;
    ListOfChars *lc;
    struct {
        // Memoized text cache indices for the ('\t', diff) text written by
        // screen_tab(), keyed by diff. Entries are idx + 1 with 0 meaning
        // unset. Must be cleared when the text cache is garbage collected.
        char_type idx_plus_1[16];
    } tab_cache;
    monotonic_t parsing_at;
    // Set by the main thread on every parse: input_held when bytes are waiting out
    // input_delay, input_parsed when new input was parsed
    bool input_held, input_parsed;
    ExtraCursors extra_cursors;
    struct {
        bool active;
        DnDCommand metadata;
    } dnd_chunking;
    struct {
        unsigned mode;  // the report kinds the child asked for, see docs/tablet-protocol.rst, 0 when off
        unsigned num_contacts;
        size_t capacity;
        PointerReport *contacts;  // grows as fingers land, see pointer_contact()
        bool unframed;            // a finger report was sent that no frame report has closed yet
        // The buttons of pads that are held, as the reports of their presses
        unsigned num_pad_buttons;
        size_t pad_capacity;
        PointerPad *pad_buttons;
    } pointer;
    struct {
        bool on;
        size_t num_strokes, capacity;
        InkBrush brush;
        InkStroke *strokes; // grows with the number of tools drawing at once
    } ink;
} Screen;

#define live_pixel_scroll_enabled(screen) (OPT(pixel_scroll) && (screen)->linebuf == (screen)->main_linebuf)
// While rendering is paused the pixel scroll state captured at pause time is used so that pausing does not change what is rendered
#define pixel_scroll_enabled(screen) ((screen)->paused_rendering.expires_at ? (screen)->paused_rendering.pixel_scroll : live_pixel_scroll_enabled(screen))
#define rendered_pixel_scroll_offset_y(screen) \
    ((screen)->paused_rendering.expires_at ? (screen)->paused_rendering.pixel_scroll_offset_y : (screen)->pixel_scroll_offset_y)
// The scroll position and scrollback size of the frame being rendered. While
// rendering is paused these are the values captured at pause time, so that
// everything drawn over the frozen text (images, cursor, scrollbar, etc.)
// stays aligned with it even as new output changes the live values.
#define rendered_scrolled_by(screen) ((screen)->paused_rendering.expires_at ? (screen)->paused_rendering.scrolled_by : (screen)->scrolled_by)
#define rendered_history_count(screen) ((screen)->paused_rendering.expires_at ? (screen)->paused_rendering.history_count : (screen)->historybuf->count)
#define rendered_on_main_screen(screen) \
    ((screen)->paused_rendering.expires_at ? (screen)->paused_rendering.on_main_screen : (screen)->linebuf == (screen)->main_linebuf)
#define render_lines_for_screen(screen) (screen->lines + pixel_scroll_enabled(screen))

// The fraction of a line by which the rendered content is scrolled when pixel scrolling
#define scroll_offset_lines_for_screen(screen) \
    ((pixel_scroll_enabled(screen) && (screen)->cell_size.height) ? (float)(rendered_pixel_scroll_offset_y(screen) / (double)(screen)->cell_size.height) : 0.f)

void screen_align(Screen *);
void screen_garbage_collect_text_cache(Screen *screen);
void screen_garbage_collect_deep_colors(Screen *screen);
void screen_restore_cursor(Screen *);
void screen_save_cursor(Screen *);
void screen_restore_modes(Screen *);
void screen_restore_mode(Screen *, unsigned int);
void screen_save_modes(Screen *);
void screen_save_mode(Screen *, unsigned int);
bool write_escape_code_to_child(Screen *self, unsigned char which, const char *data);
void screen_visibility_changed(Screen *self, bool potentially_visible);
void screen_caps_query(Screen *self, const char *data, size_t sz);
void screen_keyboard_participants(Screen *self, const char *data, size_t sz);
void screen_font_protocol(Screen *self, const char *data, size_t sz);
void screen_accessibility_protocol(Screen *self, const char *data, size_t size);
void screen_flow_protocol(Screen *, const char *, size_t);
bool screen_set_flow(Screen *, unsigned);
void screen_logical_pointer(const Screen *, double *x, double *y, double unit);
void screen_speech_protocol(Screen *self, const char *data, size_t size);
void screen_selection_protocol(Screen *self, const char *data, size_t size);
void screen_application_action_protocol(Screen *self, const char *data, size_t size);
bool screen_application_action(Screen *self, const char *name, bool perform);
void screen_set_application_selection(Screen *self, PyObject *text);
bool screen_send_selection_action(Screen *self, SelectionAction action);
void screen_depth_protocol(Screen *self, const char *data, size_t sz);
void screen_reset_extension_modes(Screen *self);
void screen_display_protocol(Screen *self, const char *data, size_t sz);
void screen_display_changed(Screen *self, const DisplayInfo *d);
void screen_latency(Screen *self, const char *data, size_t sz);
void screen_frame_feedback(Screen *self, const char *data, size_t sz);
void screen_frame_presented(Screen *self, unsigned period_us, monotonic_t handed_at);
void screen_haptic(Screen *self, const char *data, size_t sz);
void screen_cursor_position(Screen *, unsigned int, unsigned int);
void screen_cursor_move(Screen *self, unsigned int count /*=1*/, int move_direction /*=-1*/, bool allow_move_to_previous_line);
void screen_erase_in_line(Screen *, unsigned int, bool);
void screen_erase_in_display(Screen *, unsigned int, bool);
void screen_draw_text(Screen *self, const uint32_t *chars, size_t num_chars);
void screen_ensure_bounds(Screen *self, bool use_margins, bool cursor_was_within_margins);
void screen_toggle_screen_buffer(Screen *self, bool, bool);
void screen_normal_keypad_mode(Screen *self);
void screen_alternate_keypad_mode(Screen *self);
void screen_change_default_color(Screen *self, unsigned int which, uint32_t col);
void screen_alignment_display(Screen *self);
void screen_reverse_index(Screen *self);
void screen_index(Screen *self);
void screen_scroll(Screen *self, unsigned int count);
void screen_reverse_scroll(Screen *self, unsigned int count);
void screen_reverse_scroll_and_fill_from_scrollback(Screen *self, unsigned int count);
void screen_reset(Screen *self);
void screen_soft_reset(Screen *self);
void screen_set_tab_stop(Screen *self);
void screen_tab(Screen *self);
void screen_backtab(Screen *self, unsigned int);
void screen_clear_tab_stop(Screen *self, unsigned int how);
void screen_reset_tab_stops(Screen *self);
void screen_set_mode(Screen *self, unsigned int mode);
void screen_scroll_protocol(Screen *self, const char *data, size_t sz);
void screen_reset_mode(Screen *self, unsigned int mode);
void screen_decsace(Screen *self, unsigned int);
void screen_xtversion(Screen *self, unsigned int);
void screen_insert_characters(Screen *self, unsigned int count);
void screen_cursor_up(Screen *self, unsigned int count /*=1*/, bool do_carriage_return /*=false*/, int move_direction /*=-1*/);
void screen_set_cursor(Screen *self, unsigned int mode, uint8_t secondary);
void screen_cursor_to_column(Screen *self, unsigned int column);
void screen_cursor_down(Screen *self, unsigned int count /*=1*/);
void screen_cursor_forward(Screen *self, unsigned int count /*=1*/);
void screen_cursor_down1(Screen *self, unsigned int count /*=1*/);
void screen_cursor_up1(Screen *self, unsigned int count /*=1*/);
void screen_cursor_to_line(Screen *screen, unsigned int line);
MouseShape screen_pointer_shape(Screen *self, PointerImage *image);
bool parse_pointer_image(const char *name, PointerImage *ans);
void screen_insert_lines(Screen *self, unsigned int count /*=1*/);
void screen_delete_lines(Screen *self, unsigned int count /*=1*/);
void screen_repeat_character(Screen *self, unsigned int count);
void screen_delete_characters(Screen *self, unsigned int count);
void screen_erase_characters(Screen *self, unsigned int count);
void screen_set_margins(Screen *self, unsigned int top, unsigned int bottom);
void screen_push_colors(Screen *, unsigned int);
void screen_pop_colors(Screen *, unsigned int);
void screen_report_color_stack(Screen *);
void screen_handle_kitty_dcs(Screen *, const char *callback_name, PyObject *cmd);
void set_title(Screen *self, PyObject *);
void osc_context(Screen *self, PyObject *ctx);
void program_status_report(Screen *self, PyObject *data);
void desktop_notify(Screen *self, unsigned int, PyObject *);
void screen_tablet_pointer(Screen *self, const char *data, size_t sz);
void screen_pointer_cancel(Screen *self, int kind);
bool screen_pointer_report(Screen *self, PointerReport *r);
void screen_ink(Screen *self, const char *data, size_t sz);
void screen_ink_report(Screen *self, PointerReport *r);
void screen_ink_off(Screen *self);
void screen_ink_reset(Screen *self);
bool screen_pointer_device(Screen *self, const PointerDevice *d);
bool screen_pointer_action(Screen *self, const PointerAction *a);
bool screen_pointer_pad(Screen *self, const PointerPad *p);
void screen_pointer_pad_release(Screen *self, uint64_t device);
void set_icon(Screen *self, PyObject *);
void set_dynamic_color(Screen *self, unsigned int code, PyObject *);
void color_control(Screen *self, unsigned int code, PyObject *);
void clipboard_control(Screen *self, int code, PyObject *);
void shell_prompt_marking(Screen *self, char *buf);
void file_transmission(Screen *self, PyObject *);
void ssh_agent_protocol(Screen *self, PyObject *);
void set_color_table_color(Screen *self, unsigned int code, PyObject *);
void process_cwd_notification(Screen *self, unsigned int code, const char *, size_t);
void screen_request_capabilities(Screen *, char, const char *);
void report_device_attributes(Screen *self, unsigned int UNUSED mode, char start_modifier);
void select_graphic_rendition(Screen *self, int *params, unsigned int count, bool is_group, Region *r);
void report_device_status(Screen *self, unsigned int which, bool UNUSED);
void report_mode_status(Screen *self, unsigned int which, bool);
void screen_apply_selection(Screen *self, void *address, size_t size);
// Find: set the match bits of the cells of the rows shown, see search.c
void screen_search_apply_highlights(Screen *self, uint8_t *data, size_t size, int extra_leading_rows, unsigned scrolled_by);
bool screen_search_render_dirty(Screen *self);
bool screen_update_graphics_layers(Screen *self);
CellPixelSize screen_reported_cell_size(const Screen *self);
bool screen_update_reported_raster_scale(Screen *self);
void screen_set_magnification(Screen *self, double scale, double x, double y);
void screen_unmagnify_point(const Screen *self, double *x, double *y, double width, double height);
void screen_magnify_point(const Screen *self, double *x, double *y, double width, double height);
void screen_pinch_magnification(Screen *self, double ratio, double old_x, double old_y, double x, double y);
void screen_scrollbar_geometry(const Screen *self, float *handle_position, float *visible_fraction);
bool screen_has_scrollbar(const Screen *self, bool is_hovering);
bool screen_is_selection_dirty(Screen *self);
bool screen_has_selection(Screen *);
bool screen_is_cell_selected(Screen *, index_type x, index_type y);
bool screen_invert_colors(Screen *self);
void screen_update_cell_data(Screen *self, void *address, FONTS_DATA_HANDLE, bool cursor_has_moved);
bool screen_has_hdr_content(Screen *self);
typedef enum GestureKind { GESTURE_PINCH = 1, GESTURE_ROTATE, GESTURE_SWIPE, GESTURE_SMART_ZOOM, GESTURE_HOLD } GestureKind;
typedef enum GesturePhase { GESTURE_BEGIN = 1, GESTURE_UPDATE, GESTURE_END, GESTURE_CANCEL } GesturePhase;
void screen_gesture_osc(Screen *self, const char *data, size_t sz);
void screen_gesture_cancel(Screen *self);
void screen_gesture_free(Screen *self);
bool screen_participant_mouse(Screen *, uint64_t participant, double px, double py, int code, bool press, unsigned buttons, int steps);
bool screen_gesture_report(
    Screen *self, int kind, int phase, monotonic_t timestamp, bool fine, int x, int y, int mods, double delta, int dx, int dy, unsigned fingers, uint64_t participant);
bool screen_is_cursor_visible(const Screen *self);
unsigned screen_multi_cursor_count(const Screen *self);
bool screen_selection_range_for_line(Screen *self, index_type y, index_type *start, index_type *end);
bool
screen_selection_range_for_word(Screen *self, const index_type x, const index_type y, index_type *, index_type *, index_type *start, index_type *end, bool);
void screen_start_selection(Screen *self, index_type x, index_type y, bool, bool, SelectionExtendMode);
typedef struct SelectionUpdate {
    bool ended, start_extended_selection, set_as_nearest_extend;
} SelectionUpdate;
void screen_update_selection(Screen *self, index_type x, index_type y, bool in_left_half, SelectionUpdate upd);
bool screen_history_scroll(Screen *self, int amt, bool upwards);
void screen_history_scroll_to_absolute(Screen *self, double target_scrolled_by);
bool screen_apply_pixel_scroll(Screen *self, double delta_pixels);
PyObject *as_text_history_buf(HistoryBuf *self, PyObject *args, ANSIBuf *output);
Line *screen_visual_line(Screen *self, index_type y);
void screen_mark_url(Screen *self, index_type start_x, index_type start_y, index_type end_x, index_type end_y);
void set_active_hyperlink(Screen *, char *, char *);
hyperlink_id_type screen_mark_hyperlink(Screen *, index_type, index_type);
void screen_handle_graphics_command(Screen *self, const GraphicsCommand *cmd, const uint8_t *payload);
void screen_handle_multicell_command(Screen *self, const MultiCellCommand *cmd, const uint8_t *payload);
void screen_handle_dnd_command(Screen *self, const DnDCommand *cmd, const uint8_t *payload);
bool screen_open_url(Screen *self, const char *callback);
bool screen_set_last_visited_prompt(Screen *, index_type);
bool screen_select_cmd_output(Screen *, index_type);
void screen_dirty_sprite_positions(Screen *self);
void screen_rescale_images(Screen *self);
void screen_report_size(Screen *, unsigned which, unsigned modifier);
void screen_manipulate_title_stack(Screen *, unsigned int op, unsigned int which);
bool screen_is_overlay_active(Screen *self);
index_type screen_overlay_line_start(const Screen *self);
void screen_update_overlay_text(Screen *self, const char *utf8_text, int preedit_cursor);
bool screen_ime_text_around_cursor(Screen *self, char **before, char **after);
void screen_set_key_encoding_flags(Screen *self, uint32_t val, uint32_t how);
void screen_push_key_encoding_flags(Screen *self, uint32_t val);
void screen_pop_key_encoding_flags(Screen *self, uint32_t num);
uint8_t screen_current_key_encoding_flags(Screen *self);
void screen_modify_other_keys(Screen *self, unsigned, unsigned);
void screen_report_key_encoding_flags(Screen *self);
int screen_detect_url(Screen *screen, unsigned int x, unsigned int y, bool mark);
int screen_cursor_at_a_shell_prompt(const Screen *);
bool screen_prompt_supports_click_events(const Screen *, bool *is_relative);
bool screen_fake_move_cursor_to_position(Screen *, index_type x, index_type y);
bool screen_send_signal_for_key(Screen *, char key);
bool screen_write_to_child(Screen *self, const char *data, size_t sz);
bool get_line_edge_colors(Screen *self, color_type *left, color_type *right);
bool get_line_edge_colors_at_row(Screen *self, index_type y, color_type *left, color_type *right, bool *left_is_default, bool *right_is_default);
bool parse_sgr(Screen *screen, const uint8_t *buf, unsigned int num, const char *report_name, bool is_deccara);
bool screen_pause_rendering(Screen *self, bool pause, int for_in_ms);
void screen_check_pause_rendering(Screen *self, monotonic_t now);
void screen_designate_charset(Screen *self, uint32_t which, uint32_t as);
void screen_multi_cursor(Screen *self, int queried_shape, int *params, unsigned num_params);
#define DECLARE_CH_SCREEN_HANDLER(name) void screen_##name(Screen *screen);
DECLARE_CH_SCREEN_HANDLER(bell)
DECLARE_CH_SCREEN_HANDLER(backspace)
DECLARE_CH_SCREEN_HANDLER(tab)
DECLARE_CH_SCREEN_HANDLER(linefeed)
DECLARE_CH_SCREEN_HANDLER(carriage_return)
#undef DECLARE_CH_SCREEN_HANDLER
