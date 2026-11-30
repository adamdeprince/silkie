#!/usr/bin/env python
# License: GPLv3 Copyright: 2026, Silkie contributors

from functools import partial
from types import SimpleNamespace
from unittest.mock import Mock

from kitty.layout.interface import Fat, Splits, Stack
from kitty.tabs import Tab
from kitty.types import WindowGeometry

from .base import BaseTest
from .layout import Window, create_layout, create_windows


class TestPaneSplit(BaseTest):
    def make_tab(self, layout, windows, enabled):
        tab = SimpleNamespace(
            current_layout=layout, windows=windows, enabled_layouts=enabled.copy(),
            _current_layout_name=layout.name, _used_layouts={}, mark_tab_bar_dirty=Mock(),
            create_layout_object=lambda name: create_layout(partial(Splits, layout_opts=name.partition(':')[2])),
        )
        tab._set_current_layout = partial(Tab._set_current_layout, tab)
        tab._split_pane = partial(Tab._split_pane, tab)
        tab.relayout = lambda: tab.current_layout(windows)

        def new_window(location, launch_request):
            tab.current_layout.add_window(windows, Window(len(windows) + 1), location=location)
            tab.relayout()

        tab.new_window = new_window
        return tab

    def test_mixed_splits_switch_layout_and_preserve_existing_tree(self):
        self.set_options({'tab_bar_style': 'hidden'})
        for enabled in (['stack'], ['stack', 'splits:split_axis=vertical', 'splits:split_axis=horizontal']):
            with self.subTest(enabled=enabled):
                layout = create_layout(Stack)
                windows = create_windows(layout, num=1)
                tab = self.make_tab(layout, windows, enabled)
                Tab.split_pane_horizontally(tab)
                root = tab.current_layout.pairs_root
                self.assertFalse(root.horizontal)
                self.ae((root.one, root.two), (windows.groups[0].id, windows.groups[1].id))
                root.bias = 0.3
                windows.set_active_group_idx(0)
                windows.set_active_group_idx(1)
                for i in range(128):
                    side_by_side = i % 2 == 0
                    action = Tab.split_pane_vertically if side_by_side else Tab.split_pane_horizontally
                    action(tab)
                    self.assertIs(tab.current_layout.pairs_root, root)
                    self.ae(root.bias, 0.3)
                    self.ae(root.one, windows.groups[0].id)
                    pair = root.pair_for_window(windows.active_group.id)
                    self.ae(pair.horizontal, side_by_side)
                    self.ae(pair.two, windows.active_group.id)
                self.ae(len(windows), 130)
                self.ae(tab.enabled_layouts.count('splits'), 1 if enabled == ['stack'] else 0)
                self.ae(tab._current_layout_name, 'splits' if enabled == ['stack'] else enabled[1])

    def test_split_preserves_existing_tiled_panes(self):
        self.set_options({'tab_bar_style': 'hidden'})
        layout = create_layout(Fat)
        windows = create_windows(layout, num=3)
        top, bottom_left, bottom_right = windows.groups
        top.set_geometry(WindowGeometry(0, 0, 1000, 400, 100, 20))
        bottom_left.set_geometry(WindowGeometry(0, 400, 500, 1000, 50, 30))
        bottom_right.set_geometry(WindowGeometry(500, 400, 1000, 1000, 50, 30))
        windows.set_active_group_idx(2)
        tab = self.make_tab(layout, windows, ['fat', 'splits'])

        Tab.split_pane_vertically(tab)
        root = tab.current_layout.pairs_root
        self.ae((root.horizontal, root.bias, root.one), (False, 0.4, top.id))
        self.ae((root.two.horizontal, root.two.bias, root.two.one), (True, 0.5, bottom_left.id))
        self.ae((root.two.two.horizontal, root.two.two.one, root.two.two.two), (True, bottom_right.id, windows.active_group.id))
