# License: GPLv3. macOS custom kitten and watcher. See README.rst in this directory.
import ctypes
import json
import platform
from datetime import datetime, timezone
from pathlib import Path

from kittens.tui.handler import result_handler
from kitty import fast_data_types as fdt
from kitty.clipboard import set_clipboard_string
from kitty.constants import config_dir, str_version

CONTEXT = """Silkie disappearing tab bar — macOS incident report

Please diagnose an intermittent bug in Silkie, a fork of kitty. The user reports that the entire
tab bar sometimes disappears after clicking between terminals in a maximized window with many
tabs open. The precise click target and whether macOS was in a full-screen Space were unknown.
Prior tests with 24 tabs kept the bar visible in both zoomed and full-screen windows.

Control+Option+Command+T sampled the running process in place. With native tabs, each tab has a separate
Silkie OS window ID and a Cocoa window number. Join the two using the cocoa_window field.
The rendered_bar_visible flag is for Silkie’s own renderer. For native tabs, inspect the
selected Cocoa group, its tab_bar_visible flag, the actual tab_bar_views and their host windows.
Full screen can put the strip in a separate toolbar window. Cross-check the window server’s
front-to-back order and visible areas. AppKit rectangles use a bottom-left origin, while
window-server bounds use a top-left origin. Event times are seconds since system startup.
The latest events are the last observation of each kind. The mouse event precedes click handling.

Compare the clicked, selected, focused and key windows. Determine whether group membership
changed, the strip was hidden or clipped, or another surface covered it. Explain what the
capture establishes and what still needs reproduction.
Source: https://github.com/adamdeprince/silkie/tree/silkie
Relevant files: kitty/native_ui_cocoa.m, glfw/cocoa_window.m, kitty/glfw.c, kitty/tabs.py.
The collector lives in tools/tab-bar-diagnostics/ on the silkie branch.
"""

def native_library():
    lib = ctypes.PyDLL(str(Path(config_dir) / 'tab_bar_diagnostics.dylib'))
    lib.silkie_tab_diagnostics_start.argtypes = []
    lib.silkie_tab_diagnostics_start.restype = None
    lib.silkie_tab_diagnostics_json.argtypes = []
    lib.silkie_tab_diagnostics_json.restype = ctypes.c_void_p
    lib.silkie_tab_diagnostics_free.argtypes = [ctypes.c_void_p]
    lib.silkie_tab_diagnostics_free.restype = None
    return lib


def on_load(boss, data):
    # Watcher modules are cached by Silkie for the life of the process.
    global observer_library
    observer_library = native_library()
    observer_library.silkie_tab_diagnostics_start()


def appkit_snapshot():
    lib = native_library()
    p = lib.silkie_tab_diagnostics_json()
    if not p:
        raise ValueError('Could not serialize the AppKit snapshot')
    try:
        return json.loads(ctypes.string_at(p))
    finally:
        lib.silkie_tab_diagnostics_free(p)


def window_snapshot(tm, focus_order):
    wid = tm.os_window_id
    tab = tm.active_tab
    central, bar, width, height, cell_width, cell_height = fdt.viewport_for_window(wid)
    geometry = fdt.get_os_window_geometry(wid)
    states = {fdt.WINDOW_NORMAL: 'normal', fdt.WINDOW_MAXIMIZED: 'maximized',
              fdt.WINDOW_FULLSCREEN: 'fullscreen', fdt.WINDOW_MINIMIZED: 'minimized'}
    return {
        'os_window': wid, 'cocoa_window': fdt.cocoa_window_id(wid), 'focus_order': focus_order.get(wid),
        'state': states.get(geometry['state'], geometry['state']) if geometry else None,
        'invisible': fdt.os_window_is_invisible(wid), 'native_tabs': tm.native_tabs,
        'rendered_bar_visible': fdt.is_tab_bar_visible(wid), 'tabs': [t.id for t in tm],
        'active_tab': tab.id if tab else None,
        'active_pane': tab.active_window.id if tab and tab.active_window else None,
        'pane_count': len(tab) if tab else 0, 'viewport_px': [width, height], 'cell_px': [cell_width, cell_height],
        'central_ltrb': [central.left, central.top, central.right, central.bottom],
        'rendered_bar_ltrb': [bar.left, bar.top, bar.right, bar.bottom],
    }


def main(args):
    pass


@result_handler(no_ui=True)
def handle_result(args, data, target_window_id, boss):
    opts = fdt.get_options()
    report = {
        'format': 1, 'utc': datetime.now(timezone.utc).isoformat(), 'silkie_version': str_version,
        'macos': platform.mac_ver()[0], 'arch': platform.machine(), 'shortcut_target_pane': target_window_id,
        'focused_os_window': fdt.current_focused_os_window_id(), 'last_focused_os_window': fdt.last_focused_os_window_id(),
        'options': {k: getattr(opts, k) for k in (
            'native_tabs', 'tab_bar_style', 'tab_bar_min_tabs', 'tab_bar_edge', 'hide_window_decorations', 'macos_traditional_fullscreen'
        )},
    }
    try:
        report['appkit'] = appkit_snapshot()
    except Exception as err:
        report['appkit_error'] = str(err)
    windows = []
    focus_order = fdt.os_window_focus_counters()
    for tm in boss.os_window_map.values():
        try:
            windows.append(window_snapshot(tm, focus_order))
        except Exception as err:
            windows.append({'os_window': tm.os_window_id, 'error': str(err)})
    report['silkie_windows'] = windows
    set_clipboard_string(CONTEXT + '\n' + json.dumps(report, ensure_ascii=False, indent=1))
