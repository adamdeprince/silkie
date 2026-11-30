import json
from collections import defaultdict
from math import floor
from collections.abc import Iterable, Iterator
from dataclasses import dataclass, replace
from typing import TYPE_CHECKING, NotRequired, TypedDict

if TYPE_CHECKING:
    from .fast_data_types import Line, Screen

# The row and column are relative to the viewport. The internal IDs identify
# the placement even when it has no protocol IDs or spans several placeholders.
ImageDescription = tuple[float, float, int, int, int, int, tuple[str, str, str, str] | None]

PURPOSE_LABELS = {
    'essential': 'Essential image',
    'informative': 'Informative image',
    'decorative': 'Decorative image',
    '': 'Unclassified image',
}


def image_review_text(images: Iterable[ImageDescription], include_decorative: bool = False, *, glyph_descriptions: Iterable[str] = ()) -> str:
    entries: list[str] = []
    seen: set[tuple[int, int]] = set()
    for row, column, image, placement, _, _, annotation in sorted(images, key=lambda item: item[:4]):
        key = image, placement
        if key in seen:
            continue
        seen.add(key)
        purpose, name, description, details = annotation or ('', '', '', '')
        if purpose == 'decorative' and not include_decorative:
            continue
        kind = PURPOSE_LABELS[purpose]
        position = f'{kind}, row {int(row) + 1}, column {int(column) + 1}.'
        entry = [name, position, description]
        if details:
            entry.extend(('Details', details))
        entries.append('\n'.join(part for part in entry if part))
    entries.extend(glyph_descriptions)
    if entries:
        return '\n\n'.join(entries)
    return 'No images are visible.' if include_decorative else 'No non-decorative images are visible.'


GraphicTarget = tuple[str, int, int]
GraphicRecord = tuple[int, int, str, str, GraphicTarget | None, bool]


def parse_graphic_glyphs(payload: str, width: int, height: int) -> tuple[GraphicRecord, ...]:
    """Validate the entire placement before replacing its previous glyph map."""
    def unique(pairs: list) -> dict:
        result = dict(pairs)
        if len(result) != len(pairs):
            raise ValueError('duplicate glyph field')
        return result

    records = json.loads(payload, object_pairs_hook=unique)
    if not isinstance(records, list):
        raise ValueError('expected glyph array')
    seen: set[tuple[int, int]] = set()
    result = []
    for r in records:
        if not isinstance(r, dict) or r.keys() - {'x', 'y', 'tts', 'description', 'next', 'break'}:
            raise ValueError('invalid glyph fields')
        x, y = r.get('x'), r.get('y')
        if type(x) is not int or type(y) is not int or not (0 <= x < width and 0 <= y < height) or (x, y) in seen:
            raise ValueError('invalid or duplicate glyph position')
        seen.add((x, y))
        speech, description, br = r.get('tts', ''), r.get('description', ''), r.get('break', False)
        for value in (speech, description):
            if not isinstance(value, str) or any(c < ' ' and c not in '\t\n' or '\x7f' <= c <= '\x9f' or '\ud800' <= c <= '\udfff' for c in value):
                raise ValueError('invalid glyph text')
        target = r.get('next')
        if target is not None:
            if not isinstance(target, list) or len(target) != 3:
                raise ValueError('invalid successor')
            mode, u, v = target
            if mode not in ('absolute', 'relative', 'cell', 'cell-relative') or type(u) is not int or type(v) is not int:
                raise ValueError('invalid successor coordinates')
            if mode in ('absolute', 'cell') and min(u, v) < 0:
                raise ValueError('negative absolute coordinate')
            target = mode, u, v
        if type(br) is not bool:
            raise ValueError('invalid line break')
        result.append((x, y, speech, description, target, br))
    return tuple(result)


@dataclass(frozen=True, slots=True)
class VisibleGlyph:
    cell: int
    speech: str
    description: str
    next: tuple | None
    line_break: bool
    decorative: bool


def logical_delta(flow: int, dx: int, dy: int) -> tuple[int, int]:
    """Convert a physical cell displacement to the pane's inline and line axes."""
    if flow & 4:
        dx, dy = dy, dx
    return (-dx if flow & 1 else dx), (-dy if flow & 2 else dy)


def graphic_glyphs(screen: 'Screen') -> dict[tuple, VisibleGlyph]:
    glyphs = {}
    flow = screen.flow
    # A virtual placement can have several visible source rectangles. Keep every
    # instance, and resolve a link across two rectangles of the same placement.
    siblings: dict[tuple, tuple] = {}
    for ref, (image, placement, rect, crop, records, annotation) in enumerate(screen.image_glyphs()):
        left, top, width, height = rect
        sx, sy, sw, sh = crop
        for x, y, speech, desc, target, br in records:
            # The sample identifies one pixel, including at a reversed image edge.
            a, b = (x + .5 - sx) / sw, (y + .5 - sy) / sh
            if not (0 <= a < 1 and 0 <= b < 1):
                continue
            if flow & 4:
                a, b = b, a
            col = floor(left + (1 - a if flow & 1 else a) * width)
            row = floor(top + (1 - b if flow & 2 else b) * height)
            if not (0 <= col < screen.columns and 0 <= row < screen.lines):
                continue
            dest = None
            if target:
                mode, u, v = target
                if mode == 'relative':
                    u, v = x + u, y + v
                elif mode == 'cell':
                    v += screen.scrolled_by
                elif mode == 'cell-relative':
                    dx, dy = logical_delta(flow, u, v)
                    u, v = col + dx, row + dy
                dest = (u, v) if mode.startswith('cell') else (image, placement, ref, u, v)
            key = image, placement, ref, x, y
            siblings.setdefault((image, placement, x, y), key)
            glyphs[key] = VisibleGlyph(row * screen.columns + col, speech, desc, dest, br, bool(annotation and annotation[0] == 'decorative'))
    for key, glyph in glyphs.items():
        target = glyph.next
        if target is not None and len(target) == 5 and target not in glyphs:
            image, placement, _, x, y = target
            glyphs[key] = replace(glyph, next=siblings.get((image, placement, x, y)))
    return glyphs


@dataclass(frozen=True, slots=True)
class TextAnnotation:
    start: tuple[int, int]
    end: tuple[int, int]
    role: str
    label: str
    source: tuple[tuple[str, ...], ...]


def raw_cells(line: 'Line', first: int, last: int) -> tuple[str, ...]:
    return tuple(line.accessible_cell(x) for x in range(first, last))


class TextAnnotations:
    def __init__(self) -> None:
        self.ranges: dict[int, TextAnnotation] = {}
        self.grid: tuple[int, int, int, int] | None = None

    def prune(self, screen: 'Screen') -> None:
        grid = screen.lines, screen.columns, screen.alternate_screen_entered_at, screen.alternate_screen_exited_at
        if self.grid != grid:
            self.ranges.clear()
            self.grid = grid
        for key, annotation in tuple(self.ranges.items()):
            if annotation.source != self.cells(screen, annotation.start, annotation.end):
                del self.ranges[key]

    @staticmethod
    def cells(screen: 'Screen', start: tuple[int, int], end: tuple[int, int]) -> tuple[tuple[str, ...], ...]:
        return tuple(
            raw_cells(screen.line(y), start[1] if y == start[0] else 0, end[1] if y == end[0] else screen.columns)
            for y in range(start[0], end[0] + 1)
        )

    def set(self, screen: 'Screen', key: int, start: tuple[int, int], end: tuple[int, int], role: str, label: str) -> str:
        if (not (0 <= start[0] <= end[0] < screen.lines) or
                not (0 <= start[1] < screen.columns and 0 <= end[1] <= screen.columns) or end <= start):
            return 'EINVAL'
        if start[0] < end[0] and end[1] == 0:
            end = end[0] - 1, screen.columns
        self.prune(screen)
        source = self.cells(screen, start, end)
        for other, annotation in tuple(self.ranges.items()):
            if annotation.start < end and start < annotation.end:
                del self.ranges[other]
        self.ranges[key] = TextAnnotation(start, end, role, label, source)
        return 'OK'

    def clear(self, key: int) -> str:
        return 'OK' if self.ranges.pop(key, None) is not None else 'ENOENT'


class PaneText(TypedDict):
    text: str
    rows: list[list[int]]
    cells: NotRequired[list[list[tuple[int, int]]]]
    caret: int
    selections: list[tuple[int, int]]
    roles: list[tuple[int, int, str]]


def pane_text(screen: 'Screen', annotations: TextAnnotations | None = None, *, exclude: set[int] | None = None) -> PaneText:
    by_row: dict[int, list[TextAnnotation]] = {}
    if annotations is not None:
        annotations.prune(screen)
        for annotation in sorted(annotations.ranges.values(), key=lambda item: item.start):
            first, last = annotation.start[0] + screen.scrolled_by, annotation.end[0] + screen.scrolled_by
            for y in range(max(0, first), min(screen.lines, last + 1)):
                by_row.setdefault(y, []).append(annotation)

    rows: list[list[int]] = []
    lines: list[str] = []
    roles: list[tuple[int, int, str]] = []
    offset = 0
    directions = {}
    for y in range(screen.lines):
        line = screen.visual_line(y)
        if hints := line.reading_directions():
            directions[y] = hints
        cells = list(raw_cells(line, 0, screen.columns))
        if exclude:
            cells = ['\0' if y * screen.columns + x in exclude else c for x, c in enumerate(cells)]
        last = len(cells)
        while last and cells[last - 1] == '\0':
            last -= 1
        tab_remaining = 0
        for i, cell in enumerate(cells):
            if cell.startswith('\t'):
                tab_remaining = ord(cell[1]) if len(cell) > 1 else 0
                cells[i] = '\t'
            elif tab_remaining and cell == ' ':
                tab_remaining -= 1
                cells[i] = ''
            else:
                tab_remaining = 0
                if cell == '\0':
                    cells[i] = ' ' if i < last else ''

        local_roles: list[tuple[int, int, str]] = []
        buffer_row = y - screen.scrolled_by
        for annotation in by_row.get(y, ()):
            first = annotation.start[1] if buffer_row == annotation.start[0] else 0
            end = annotation.end[1] if buffer_row == annotation.end[0] else len(cells)
            if annotation.label or annotation.role == 'decorative':
                cells[first:end] = [''] * (end - first)
                if annotation.role != 'decorative' and buffer_row == annotation.start[0]:
                    cells[first] = annotation.label
            if annotation.role != 'decorative':
                local_roles.append((first, end, annotation.role))

        if exclude:
            for x in range(screen.columns):
                if y * screen.columns + x in exclude:
                    cells[x] = ''
        columns = [offset]
        for cell in cells:
            offset += len(cell)
            columns.append(offset)
        for first, last, role in local_roles:
            if columns[first] < columns[last]:
                roles.append((columns[first], columns[last], role))
        rows.append(columns)
        lines.append(''.join(cells))
        offset += 1  # Row separator in the exposed text

    caret_row = screen.cursor.y + screen.scrolled_by
    caret = -1
    if screen.cursor_visible and 0 <= caret_row < len(rows):
        caret = rows[caret_row][min(screen.cursor.x, screen.columns)]
    selections: list[tuple[int, int]] = []
    for y, first, last in screen.accessible_selection():
        start, end = rows[y][first], rows[y][last]
        if start != end:
            if selections and first == 0 and selections[-1][1] + 1 == start:
                selections[-1] = selections[-1][0], end
            else:
                selections.append((start, end))
    snapshot: PaneText = {'text': '\n'.join(lines), 'rows': rows, 'caret': caret, 'selections': selections, 'roles': roles}
    glyphs = graphic_glyphs(screen)
    if exclude:
        glyphs = {k: g for k, g in glyphs.items() if g.cell not in exclude}
    if directions or screen.flow or glyphs:
        apply_reading_order(snapshot, screen, directions, glyphs)
    return snapshot


def apply_reading_order(snapshot: PaneText, screen: 'Screen', directions: dict[int, bytes], glyphs: dict[tuple, VisibleGlyph]) -> None:
    rows, cols, flow = snapshot['rows'], screen.columns, screen.flow
    nrows = len(rows)
    text = snapshot['text']
    # Character offsets for logical cells. Continuations have zero length.
    offsets = [(row[x], row[x + 1]) for row in rows for x in range(cols)]
    owners = {}
    blank = set()
    for y in range(nrows):
        line = screen.visual_line(y)
        for x in range(cols):
            raw = line.accessible_cell(x)
            if raw == '':
                dx, dy = line.cell_tile_offset(x)
                if (dx or dy) and dx <= x and dy <= y:
                    owners[y * cols + x] = (y - dy) * cols + x - dx
            elif (directions or glyphs) and raw == '\0':
                blank.add(y * cols + x)
    at_cell: dict[int, list[int]] = defaultdict(list)
    if directions or glyphs:
        # Raster glyphs are separate nodes, even when several fit in a single cell.
        native_count = len(offsets)
        nodes = {key: native_count + n for n, key in enumerate(glyphs)}
        speech = []
        end = len(text)
        for key, glyph in glyphs.items():
            at_cell[glyph.cell].append(nodes[key])
            offsets.append((end, end + len(glyph.speech)))
            speech.append(glyph.speech)
            end += len(glyph.speech)
        text += ''.join(speech)
        breaks: set[int] = set()

        def destination(x: int, y: int) -> int | None:
            if not (0 <= x < cols and 0 <= y < nrows):
                return None
            i = y * cols + x
            if i in at_cell:
                return at_cell[i][0]
            i = owners.get(i, i)
            return i if i not in blank and offsets[i][0] != offsets[i][1] else None

        steps = ((1, 0), (-1, 0), (0, 1), (0, -1))
        following: dict[int, int | None] = {}
        for y, hints in directions.items():
            for x, flags in enumerate(hints):
                source = y * cols + x
                hint = flags & 7
                if not hint or source in at_cell or rows[y][x] == rows[y][x + 1]:
                    continue
                if hint == 5:
                    following[source] = None
                    continue
                if hint >= 6:
                    link = screen.visual_line(y).reading_link(x)
                    if link is None:
                        continue
                    u, v, _ = link
                    if hint == 7:
                        dx, dy = logical_delta(flow, u, v)
                        u, v = x + dx, y + dy
                    else:
                        v += screen.scrolled_by
                else:
                    dx, dy = logical_delta(flow, *steps[hint - 1])
                    u, v = x + dx, y + dy
                    while 0 <= u < cols and 0 <= v < nrows and owners.get(v * cols + u) == source:
                        u, v = u + dx, v + dy
                dest = destination(u, v)
                if dest is not None:
                    following[source] = dest
                    if flags & 8:
                        breaks.add(source)

        for key, glyph in glyphs.items():
            if glyph.next is None:
                continue
            if len(glyph.next) == 2:
                dest = destination(*glyph.next)
            else:
                dest = nodes.get(glyph.next)
            if dest is not None:
                following[nodes[key]] = dest
                if glyph.line_break:
                    breaks.add(nodes[key])

        # Start at heads in logical order, then at cycles without a head.
        # A directed edge back to any emitted character ends the entire read.
        incoming = set(following.values())
        visited: set[int] = set()

        def reading_order() -> Iterator[int]:
            for cycles in (False, True):
                order = (node for cell in range(native_count) for node in at_cell.get(cell, (cell,)))
                for i in order:
                    if (i < native_count and offsets[i][0] == offsets[i][1]) or i in visited or (not cycles and i in incoming):
                        continue
                    while True:
                        visited.add(i)
                        yield i
                        if i not in following:
                            break
                        target = following[i]
                        if target is None or target in visited:
                            return
                        i = target

        pieces: list[str] = []
        spoken_rows: list[list[int]] = []
        mapped = offsets.copy()
        pos = 0
        previous = -1
        new_row = True
        for i in reading_order():
            adjacent = i < native_count and i == previous + 1 and i // cols == previous // cols
            new_row |= previous in breaks or (not adjacent and following.get(previous) != i)
            start, end = offsets[i]
            if end > start:
                if new_row:
                    if pieces:
                        pieces.append('\n')
                        pos += 1
                    spoken_rows.append([pos])
                    new_row = False
                pieces.append(text[start:end])
                mapped[i] = pos, pos + end - start
                pos += end - start
                spoken_rows[-1].append(pos)
            else:
                mapped[i] = pos, pos
            previous = i
        # Empty and continuation cells point to the nearest insertion point in
        # their own line. This also preserves a caret at the wrap boundary.
        caret_row = screen.cursor.y + screen.scrolled_by
        for y in range(nrows):
            boundary = next((mapped[i][0] for i in range(y * cols, (y + 1) * cols) if i in visited), pos)
            for i in range(y * cols, (y + 1) * cols):
                if i in at_cell:
                    spans = [mapped[n] for n in at_cell[i] if n in visited]
                    mapped[i] = (min(a for a, _ in spans), max(b for _, b in spans)) if spans else (pos, pos)
                elif i not in visited:
                    if offsets[i][0] != offsets[i][1]:
                        boundary = pos  # A character beyond the end of the read
                    mapped[i] = boundary, boundary
                boundary = mapped[i][1]
            if y == caret_row and snapshot['caret'] >= 0:
                x = screen.cursor.x
                snapshot['caret'] = mapped[y * cols + x][0] if x < cols else boundary

        def remap(start: int, end: int) -> list[tuple[int, int]]:
            from bisect import bisect_left
            i = bisect_left(offsets, (start, -1))  # ranges start at cell boundaries
            parts = []
            while i < len(mapped) and offsets[i][0] < end:
                if i in at_cell:
                    parts.extend(mapped[n] for n in at_cell[i] if n in visited)
                elif i in visited:
                    parts.append(mapped[i])
                i += 1
            merged: list[tuple[int, int]] = []
            for a, b in sorted(parts):
                if merged and merged[-1][1] == a:
                    merged[-1] = merged[-1][0], b
                else:
                    merged.append((a, b))
            return merged

        snapshot['roles'] = [(a, b, role) for start, end, role in snapshot['roles'] for a, b in remap(start, end)]
        snapshot['selections'] = sorted(part for start, end in snapshot['selections'] for part in remap(start, end))
        snapshot['text'] = ''.join(pieces)
        snapshot['rows'] = spoken_rows
        offsets = mapped

    # Native accessibility APIs need physical hit rectangles even when
    # successive offsets in the spoken string are in different columns.
    cells = [[(0, 0)] * (nrows if flow & 4 else cols) for _ in range(cols if flow & 4 else nrows)]
    for y in range(nrows):
        for x in range(cols):
            u = cols - 1 - x if flow & 1 else x
            v = nrows - 1 - y if flow & 2 else y
            if flow & 4:
                u, v = v, u
            i = y * cols + x
            cells[v][u] = offsets[i if i in at_cell else owners.get(i, i)]
    snapshot['cells'] = cells
