"""Application-owned accessible editor views. All offsets count Unicode code points."""
import json
import re
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from .window import Window

_FIELDS = {'text', 'name', 'caret', 'selection', 'rects', 'frame', 'focused', 'pixels', 'visible', 'revision'}


def integer_vector(value: Any, length: int) -> bool:
    return isinstance(value, list) and len(value) == length and all(type(n) is int for n in value)


class TextViews:
    def __init__(self) -> None:
        self.views: dict[int, dict[str, Any]] = {}
        self.screen_epoch: tuple[int, int] | None = None

    def prune(self, screen: Any) -> None:
        epoch = screen.alternate_screen_entered_at, screen.alternate_screen_exited_at
        if self.screen_epoch != epoch:
            self.views.clear()
            self.screen_epoch = epoch

    def update(self, screen: Any, key: int, payload: str | None) -> str:
        self.prune(screen)
        if payload is None:
            self.views.pop(key, None)
            return 'OK'
        try:
            delta = json.loads(payload)
        except (ValueError, RecursionError):
            return 'EINVAL'
        if not isinstance(delta, dict) or delta.keys() - (_FIELDS | {'edit'}):
            return 'EINVAL'
        if 'edit' in delta:
            old = self.views.get(key)
            edit = delta.pop('edit')
            if ('text' in delta or old is None or 'revision' not in delta or not isinstance(edit, list)
                    or len(edit) != 3 or not integer_vector(edit[:2], 2) or not isinstance(edit[2], str)):
                return 'EINVAL'
            a, b, inserted = edit
            if not 0 <= a <= b <= len(old['text']):
                return 'EINVAL'
            delta['text'] = old['text'][:a] + inserted + old['text'][b:]
        view = self.views.get(key, {}) | delta
        if not _FIELDS <= view.keys():
            return 'EINVAL'
        text, name = view['text'], view['name']
        if not isinstance(text, str) or not isinstance(name, str):
            return 'EINVAL'
        if any(re.search(r'[\x00-\x08\x0b\x0c\x0e-\x1f\x7f-\x9f\ud800-\udfff]', delta[k])
               for k in ('text', 'name') if k in delta):
            return 'EINVAL'
        if type(view['revision']) is not int or not 1 <= view['revision'] <= 0x7fffffffffffffff:
            return 'EINVAL'
        size = len(text)
        if view['caret'] is not None and (type(view['caret']) is not int or not 0 <= view['caret'] <= size):
            return 'EINVAL'
        for k in ('visible', 'selection'):
            pair = view[k]
            if k == 'selection' and pair is None:
                continue
            if not integer_vector(pair, 2) or min(pair) < 0 or max(pair) > size or (k == 'visible' and pair[0] > pair[1]):
                return 'EINVAL'
        if type(view['focused']) is not bool or type(view['pixels']) is not bool:
            return 'EINVAL'
        frame = view['frame']
        if not integer_vector(frame, 4) or min(frame) < 0 or min(frame[2:]) == 0 or max(frame) > 0xffffffff:
            return 'EINVAL'
        if not isinstance(view['rects'], list):
            return 'EINVAL'
        if {'rects', 'text', 'frame'} & delta.keys():
            for r in view['rects']:
                if not integer_vector(r, 6):
                    return 'EINVAL'
                a, b, x, y, w, h = r
                if not (0 <= a <= b <= size and min(x, y) >= 0 and min(w, h) > 0
                        and x + w <= frame[2] and y + h <= frame[3]):
                    return 'EINVAL'
        if 'text' in delta:
            rows = []
            start = 0
            for m in re.finditer(r'\r\n|[\r\n]', text):
                rows.append((start, m.start()))
                start = m.end()
            rows.append((start, size))
            view['rows'] = rows
        if view['focused']:
            for other in self.views.values():
                other['focused'] = False
        self.views[key] = view
        return 'OK'

    def snapshots(self, window: 'Window') -> list[dict[str, Any]]:
        screen = window.screen
        self.prune(screen)
        if screen.scrolled_by:
            return []
        left, top, fw, fh = window.accessibility_frame
        cw, ch = screen.reported_cell_size()
        across, down = screen.physical_columns, screen.physical_lines
        if not (fw and fh and cw and ch and across and down):
            return []
        snapshots = []
        for key, view in self.views.items():
            u, v, width, height = view['frame']
            if screen.flow & 4:
                u, v = v, u
            sx, sy = fw / across, fh / down
            if view['pixels']:
                sx, sy = sx / cw, sy / ch
            w, h = width * sx, height * sy
            x, y = u * fw / across, v * fh / down
            if screen.flow & (2 if screen.flow & 4 else 1):
                x = fw - x - w
            if screen.flow & (1 if screen.flow & 4 else 2):
                y = fh - y - h
            if x >= fw or y >= fh or x + w <= 0 or y + h <= 0:
                continue
            x1, y1 = max(0, round(x)), max(0, round(y))
            x2, y2 = min(fw, round(x + w)), min(fh, round(y + h))
            rects = []
            for a, b, rx, ry, rw, rh in view['rects']:
                gl, gt = max(x1, round(x + rx*sx)), max(y1, round(y + ry*sy))
                r, bot = min(x2, round(x + (rx+rw)*sx)), min(y2, round(y + (ry+rh)*sy))
                if r > gl and bot > gt:
                    rects.append((a, b, gl-x1, gt-y1, r-gl, bot-gt))
            selection = view['selection']
            snapshots.append(dict(id=window.id, view=key, revision=view['revision'], text=view['text'], title=view['name'] or window.title,
                                  focused=window.is_focused and view['focused'],
                                  caret=view['caret'] if view['caret'] is not None else -1,
                                  selections=[sorted(selection)] if selection and selection[0] != selection[1] else [],
                                  rows=view['rows'], visible=view['visible'], rects=rects, roles=[],
                                  frame=(left+x1, top+y1, x2-x1, y2-y1)))
        return snapshots


def view_cells(window: 'Window', views: list[dict[str, Any]]) -> set[int]:
    """Omit editor regions from the pane's remaining accessible terminal chrome."""
    screen = window.screen
    ox, oy, fw, fh = window.accessibility_frame
    cols, rows = screen.physical_columns, screen.physical_lines
    cells = set()
    for view in views:
        left, top, w, h = view['frame']
        for y in range(max(0, (top-oy)*rows//fh), min(rows, ((top-oy+h)*rows+fh-1)//fh)):
            for x in range(max(0, (left-ox)*cols//fw), min(cols, ((left-ox+w)*cols+fw-1)//fw)):
                u, v = (y, x) if screen.flow & 4 else (x, y)
                if screen.flow & 1:
                    u = screen.columns-1-u
                if screen.flow & 2:
                    v = screen.lines-1-v
                cells.add(v*screen.columns+u)
    return cells
