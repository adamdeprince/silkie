# License: GPLv3

import json
import os
import stat
import struct
import subprocess
import sys
from collections import deque
from collections.abc import Generator
from contextlib import contextmanager
from tempfile import TemporaryFile
from typing import TYPE_CHECKING, Any, BinaryIO

from .constants import kitty_exe
from .fast_data_types import Screen

if TYPE_CHECKING:
    from .boss import Boss
    from .session import Session
    from .tabs import Tab
    from .window import Window
    from .window_list import WindowGroup

# Keep readers for deployed formats. The native records are same-host only.
LEGACY_VERSION = 'silkie-live-upgrade-1'
VERSION = 'silkie-live-upgrade-2'
SCREEN_FORMATS = {LEGACY_VERSION: 1, VERSION: 2}
FD_ENV = 'SILKIE_LIVE_UPGRADE_FD'
PID_ENV = 'SILKIE_LIVE_UPGRADE_PID'
TALK_FD_ENV = 'SILKIE_LIVE_UPGRADE_TALK_FD'
LOCK_FD_ENV = 'SILKIE_LIVE_UPGRADE_LOCK_FD'


def probe_version(source_version: str = LEGACY_VERSION) -> str:
    # Version 1 senders call without an argument and expect their own version.
    if getattr(sys, 'kitty_run_data', {}).get('live_upgrade_version') != VERSION or not hasattr(Screen, 'live_upgrade_state'):
        raise RuntimeError('This build cannot restore a live upgrade')
    if source_version not in SCREEN_FORMATS:
        raise ValueError(f'Unsupported live upgrade checkpoint version: {source_version}')
    return source_version


def write_record(file: BinaryIO, data: Any) -> None:
    encoded = json.dumps(data, ensure_ascii=True).encode('ascii')
    file.write(struct.pack('!Q', len(encoded)))
    file.write(encoded)


def read_record(file: BinaryIO) -> Any:
    size, = struct.unpack('!Q', file.read(8))
    if size > os.fstat(file.fileno()).st_size - file.tell():
        raise ValueError('Truncated live upgrade checkpoint')
    return json.loads(file.read(size))


class Takeover:
    def __init__(self, file: BinaryIO) -> None:
        self.file = file
        self.data = read_record(file)
        self.screen_format = SCREEN_FORMATS[probe_version(self.data['version'])]
        for fd in self.data['fds']:
            os.set_inheritable(fd, False)

    @property
    def first_session(self) -> 'Session':
        return window_session(self.data['windows'][0])

    @property
    def talk_fd(self) -> int:
        return self.data['talk_fd']

    @property
    def listener(self) -> tuple[int, str]:
        return self.data['listen_fd'], self.data['listening_on']


@contextmanager
def incoming_takeover() -> Generator[Takeover | None, None, None]:
    os.environ.pop(TALK_FD_ENV, None)
    os.environ.pop(LOCK_FD_ENV, None)
    pid = os.environ.pop(PID_ENV, '')
    fd = os.environ.pop(FD_ENV, '')
    if pid != str(os.getpid()) or not fd:
        yield None
        return
    fd_number = int(fd)
    mode = os.fstat(fd_number)
    if fd_number < 3 or not stat.S_ISREG(mode.st_mode) or mode.st_uid != os.geteuid() or mode.st_nlink:
        raise ValueError('Invalid live upgrade checkpoint descriptor')
    os.set_inheritable(fd_number, False)
    with os.fdopen(fd_number, 'rb') as file:
        yield Takeover(file)


def save_pane(file: BinaryIO, w: 'Window', pid: int, fd: int) -> None:
    if not w.child_is_launched or w.actions_on_close or w.actions_on_focus_change or w.actions_on_removal:
        raise RuntimeError(f'Pane {w.id} has an operation in progress')
    write_record(file, {
        'id': w.id, 'pid': pid, 'fd': fd, 'argv': w.child.argv, 'cwd': w.child.cwd,
        'env': w.child.env, 'final_env': w.child.final_env, 'kitty_wrappers': w.child.kitty_wrappers,
        'override_title': w.override_title, 'child_title': w.child_title, 'title_stack': list(w.title_stack),
        'allow_remote_control': w.allow_remote_control, 'remote_control_passwords': w.remote_control_passwords,
        'user_vars': w.user_vars, 'created_at': w.created_at, 'created_in_session_name': w.created_in_session_name,
        'last_focused_at': w.last_focused_at, 'last_cmd_cmdline': w.last_cmd_cmdline,
        'last_cmd_exit_status': w.last_cmd_exit_status, 'pty_size': w.last_reported_pty_size,
        'margin': w.margin.serialize(), 'padding': w.padding.serialize(), 'minimum_contrast': w.minimum_contrast_override,
        'find_keys_to_terminal': w.find_keys_to_terminal_override, 'scrollback': w.scrollback_override,
        'program_status': [r.as_dict() for r in w.program_status],
        'overlay_type': w.overlay_type.value, 'window_custom_type': w.window_custom_type, 'show_title_bar': w.show_title_bar,
    })
    w.screen.live_upgrade_state(file, False)


def save_group(g: 'WindowGroup') -> dict[str, Any]:
    return {'windows': [w.id for w in g], 'dock': g.dock, 'docks': [save_group(d) for d in g.docks]}


def collect_windows(boss: 'Boss') -> list[dict[str, Any]]:
    from .fast_data_types import get_os_window_geometry, get_os_window_size, native_tabs_members, os_window_font_size

    answer = []
    for tm in boss.os_window_map.values():
        size = get_os_window_size(tm.os_window_id)
        if size is None or size['is_layer_shell']:
            raise RuntimeError('Live upgrade requires ordinary desktop terminal windows')
        tabs = []
        for tab in tm:
            tabs.append({
                'name': tab.name, 'layout': tab.current_layout.full_name, 'enabled_layouts': tab.enabled_layouts,
                'layout_state': tab.serialize_layout_state_for_session(), 'session': tab.created_in_session_name,
                'cwd': tab.cwd, 'minimum_contrast': tab.minimum_contrast_override,
                'find_keys_to_terminal': tab.find_keys_to_terminal_override,
                'scrollback': tab.scrollback_settings, 'active': tab.active_window and tab.active_window.id,
                'groups': [save_group(g) for g in tab.windows.groups],
                'docks': [save_group(g) for g in tab.windows.tab_docks],
                'os_docks': [save_group(g) for g in tab.windows.hosted_os_window_docks()],
            })
        answer.append({
            'id': tm.os_window_id, 'class': tm.wm_class, 'name': tm.wm_name, 'profile': tm.profile.id,
            'geometry': get_os_window_geometry(tm.os_window_id), 'font_size': os_window_font_size(tm.os_window_id),
            'tabs': tabs, 'active': tm.active_tab_idx,
            'session': tm.created_in_session_name,
            'native_group': native_tabs_members(tm.os_window_id) if tm.native_tabs else (),
        })
    return answer


def replace(boss: 'Boss', binary: str = '') -> None:
    from .fast_data_types import current_focused_os_window_id, next_window_id
    from .fonts.styles import styles
    from .remote_control import active_streams

    if boss.shutting_down or boss.os_window_death_actions or boss.background_process_death_notify_map or active_streams:
        raise RuntimeError('Silkie has a pending operation that must finish before live upgrade')
    exe = os.path.abspath(os.path.expanduser(binary or kitty_exe()))
    probe = f'from kitty.live_upgrade import probe_version; print(probe_version({VERSION!r}))'
    result = subprocess.run([exe, '+runpy', probe], capture_output=True, timeout=15)
    if result.returncode or result.stdout.strip() != probe_version(VERSION).encode('ascii'):
        error = result.stderr.decode(errors='replace').strip()
        raise RuntimeError(f'{exe} does not support this live upgrade format' + (f'\n{error}' if error else ''))

    monitor = boss.child_monitor
    monitor.pause_for_upgrade(True)
    try:
        children = monitor.upgrade_children()
        panes = tuple(boss.all_windows)
        if {w.id for w in panes} != children.keys() or not panes:
            raise RuntimeError('A pane is opening or closing, retry the upgrade')
        windows = collect_windows(boss)
        # The checkpoint is anonymous and private. Its descriptors become
        # inheritable only after the entire file has been written.
        with TemporaryFile() as file:
            fds = {fd for _, fd in children.values()}
            fds.update(fd for fd in (boss.talk_fd, boss.talk_lock_fd, boss.listen_fd, boss.atexit.fd) if fd >= 0)
            write_record(file, {
                'version': VERSION, 'windows': windows, 'focused': current_focused_os_window_id(),
                'talk_fd': boss.talk_fd, 'talk_lock_fd': boss.talk_lock_fd, 'listen_fd': boss.listen_fd, 'listening_on': boss.listening_on,
                'atexit_fd': boss.atexit.fd, 'last_window_id': next_window_id() - 1,
                'fds': sorted(fds), 'pane_count': len(panes),
                'peer_data_map': boss.peer_data_map, 'clipboard_buffers': boss.clipboard_buffers, 'styles': styles,
            })
            peer_fds = monitor.upgrade_peers(file, False)
            boss.encryption_key.live_upgrade_key(file, False)
            for w in panes:
                save_pane(file, w, *children[w.id])
            file.flush()
            file.seek(0)
            fds.update(peer_fds)
            fds.add(file.fileno())
            flags = {fd: os.get_inheritable(fd) for fd in fds}
            try:
                for fd in flags:
                    os.set_inheritable(fd, True)
                env = os.environ.copy()
                env[FD_ENV] = str(file.fileno())
                env[PID_ENV] = str(os.getpid())
                env[TALK_FD_ENV] = str(boss.talk_fd)
                env[LOCK_FD_ENV] = str(boss.talk_lock_fd)
                os.execve(exe, [exe, *sys.argv[1:]], env)
            finally:
                for fd, flag in flags.items():
                    os.set_inheritable(fd, flag)
    finally:
        monitor.pause_for_upgrade(False)


def window_session(window: dict[str, Any]) -> 'Session':
    from .constants import is_wayland
    from .session import Session
    from .tabs import os_window_geometry_as_session
    from .os_window_size import WindowSize, WindowSizes

    session = Session()
    session.os_window_class, session.os_window_name = window['class'], window['name']
    if g := window['geometry']:
        session.os_window_size = WindowSizes(WindowSize(g['width'], 'px'), WindowSize(g['height'], 'px'))
        if not is_wayland():
            session.os_window_position = g['x'], g['y']
        session.os_window_state = os_window_geometry_as_session(g, include_position=False)[-1].split()[-1]
    return session


def restore_pane(boss: 'Boss', tab: 'Tab', p: dict[str, Any], file: BinaryIO, screen_format: int) -> 'Window':
    from .child import Child, KittyWrapper
    from .program_status import Kind, Record, State
    from .types import OverlayType
    from .window import EdgeWidths, Window

    child = Child(p['argv'], p['cwd'], env=p['env'])
    child.forked = True
    child.pid, child.child_fd, child.terminal_ready_fd = p['pid'], p['fd'], -1
    child.final_env = p['final_env']
    child.kitty_wrappers = tuple(KittyWrapper(tuple(argv), prefix) for argv, prefix in p['kitty_wrappers'])
    w = Window(
        tab, child, boss.args, override_title=p['override_title'], allow_remote_control=p['allow_remote_control'],
        remote_control_passwords=p['remote_control_passwords'], restored_id=p['id'],
    )
    w.serialized_id = w.id
    w.child_is_launched = True
    w.child_title, w.title_stack = p['child_title'], deque(p['title_stack'], 10)
    w.margin, w.padding = EdgeWidths(p['margin']), EdgeWidths(p['padding'])
    w.overlay_type = OverlayType(p['overlay_type'])
    w.minimum_contrast_override, w.find_keys_to_terminal_override = p['minimum_contrast'], p['find_keys_to_terminal']
    w.scrollback_override = tuple(p['scrollback']) if p['scrollback'] is not None else None
    w.last_reported_pty_size = tuple(p['pty_size'])
    for attr in (
        'user_vars', 'created_at', 'created_in_session_name', 'last_focused_at', 'last_cmd_cmdline', 'last_cmd_exit_status',
        'window_custom_type', 'show_title_bar',
    ):
        setattr(w, attr, p[attr])
    for record in p['program_status']:
        record['state'] = State(record['state'])
        record['kind'] = Kind(record['kind']) if record['kind'] else None
        w.program_status.apply(Record(**record))
    w.screen.live_upgrade_state(file, True, screen_format)
    w.title_updated()
    w.update_minimum_contrast()
    boss.add_child(w)
    return w


def restore_group(tab: 'Tab', state: dict[str, Any], panes: dict[int, 'Window'],
                  owner: 'WindowGroup | None' = None, os_dock: bool = False) -> None:
    from .types import DockSpec

    first, *rest = state['windows']
    dock = DockSpec(*state['dock']) if state['dock'] is not None else None
    group = tab.windows.add_window(panes[first], dock=dock, dock_owner=owner, os_window_dock=os_dock, make_active=False)
    for wid in rest:
        tab.windows.add_window(panes[wid], group_of=first, make_active=False)
    for d in state['docks']:
        restore_group(tab, d, panes, group)


def restore(boss: 'Boss', first_window_id: int, takeover: Takeover) -> None:
    import base64

    from .constants import RC_ENCRYPTION_PROTOCOL_VERSION
    from .fast_data_types import focus_os_window, native_tabs_attach, native_tabs_select, os_window_font_size, reserve_window_ids
    from .fonts.styles import TextStyle, intern
    from .profiles import profile_for_new_os_window
    from .tabs import Tab, update_tab_bar_visibility
    from .window import Window

    data, file = takeover.data, takeover.file
    for fd in boss.child_monitor.upgrade_peers(file, True):
        os.set_inheritable(fd, False)
    boss.encryption_key.live_upgrade_key(file, True)
    public = base64.b85encode(boss.encryption_key.public).decode('ascii')
    boss.encryption_public_key = f'{RC_ENCRYPTION_PROTOCOL_VERSION}:{public}'
    boss.peer_data_map = {int(k): v for k, v in data['peer_data_map'].items()}
    boss.clipboard_buffers = data['clipboard_buffers']
    reserve_window_ids(data['last_window_id'])
    for i, style in enumerate(data['styles']):
        if intern(TextStyle(*style)) != i:
            raise ValueError('Conflicting live upgrade font style ID')


    tabs_by_pane = {}
    all_tabs = []
    os_windows = {}
    for index, osw in enumerate(data['windows']):
        session = window_session(osw)
        profile = profile_for_new_os_window(osw['profile'])
        wid = boss.add_os_window(os_window_id=None if index else first_window_id, geometry_session=session, profile=profile)
        os_windows[osw['id']] = wid
        if osw['font_size'] != os_window_font_size(wid):
            os_window_font_size(wid, osw['font_size'])
        tm = boss.os_window_map[wid]
        tm.created_in_session_name = osw['session']
        for state in osw['tabs']:
            tab = Tab(tm, no_initial_window=True, session_name=state['session'])
            tm.tabs.append(tab)
            tab.enabled_layouts = state['enabled_layouts']
            tab._set_current_layout(state['layout'])
            tab.set_title(state['name'])
            tab.cwd = state['cwd']
            tab.minimum_contrast_override = state['minimum_contrast']
            tab.find_keys_to_terminal_override = state['find_keys_to_terminal']
            if state['scrollback'] is not None:
                tab.scrollback_settings = tuple(state['scrollback'])
            all_tabs.append((tab, state))
            groups = [*state['groups'], *state['docks'], *state['os_docks']]
            while groups:
                group = groups.pop()
                tabs_by_pane.update(dict.fromkeys(group['windows'], tab))
                groups.extend(group['docks'])
        if tm.tabs:
            tm._set_active_tab(osw['active'], store_in_history=False)

    with Window.set_ignore_focus_changes_for_new_windows():
        panes = {}
        for _ in range(data['pane_count']):
            state = read_record(file)
            w = restore_pane(boss, tabs_by_pane[state['id']], state, file, takeover.screen_format)
            panes[w.id] = w
        if file.read(1):
            raise ValueError('Unexpected data after live upgrade checkpoint')
        file.close()
        for tab, state in all_tabs:
            for g in state['groups'] + state['docks']:
                restore_group(tab, g, panes)
            for g in state['os_docks']:
                restore_group(tab, g, panes, os_dock=True)
            tab.unserialize_layout_state_from_session(state['layout_state'])
            if state['active'] is not None:
                tab.set_active_window(state['active'])
        for osw in data['windows']:
            group = osw['native_group']
            if group and osw['id'] == group[0]:
                for member in group[1:]:
                    if member in os_windows:
                        native_tabs_attach(os_windows[member], os_windows[group[0]])
        for tm in boss.os_window_map.values():
            update_tab_bar_visibility(lambda tm: None)(tm)
            for tab in tm:
                tab.relayout()
        if wid := os_windows.get(data['focused']):
            if boss.os_window_map[wid].native_tabs:
                native_tabs_select(wid)
            focus_os_window(wid, True)
    for w in panes.values():
        w.ignore_focus_changes = False
