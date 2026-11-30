# License: GPLv3

from urllib.parse import quote

from kitty.accessibility import TextAnnotations, image_review_text, pane_text
from kitty.fast_data_types import SCROLL_LINE

from .base import BaseTest, parse_bytes
from .graphics import parse_response, send_command


def annotate(screen, fields):
    screen.callbacks.clear()
    parse_bytes(screen, f'\x1b]777;a11y;{fields}\x1b\\'.encode('ascii'))
    return screen.callbacks.wtcbuf


def ack(id=1, status='OK'):
    return f'\x1b]777;a11y;v=1:op=ack:id={id}:status={status}\x1b\\'.encode('ascii')


class TestImageAccessibility(BaseTest):

    def test_magnification_reports_whole_raster_scale_up_to_three_times_base(self):
        s = self.create_screen(cell_width=9, cell_height=17)
        base, doubled, capped = (9, 17), (18, 34), (27, 51)

        def zoom(scale):
            s.pane_magnification(scale, 0.5, 0.5)
            s.update_graphics_layers()
            return s.reported_cell_size()

        put = 'a=T,f=24,i=9,p=1,s=1,v=1,c=1,r=1,C=1'
        self.ae(zoom(1.5), base)
        self.ae(parse_response(send_command(s, put, b'abc')), 'OK')
        densities = (
            (1, base), (1.001, doubled), (1.5, doubled), (2, doubled),
            (2.001, capped), (2.75, capped), (3, capped), (9, capped), (2, doubled),
        )
        for _ in range(64):
            for scale, expected in densities:
                self.ae(zoom(scale), expected)
        self.ae(zoom(9), capped)
        s.callbacks.clear()
        parse_bytes(s, b'\x1b[16t')
        self.ae(s.callbacks.wtcbuf, b'\x1b[6;51;27t')
        send_command(s, 'a=d,d=i,i=9,p=1')
        self.ae(zoom(1.5), doubled)
        self.ae(zoom(1), base)
        self.ae(zoom(1.5), base)

    def test_magnification_can_use_base_raster_density(self):
        s = self.create_screen(options={'magnify_raster_resolution': False})
        put = 'a=T,f=24,i=9,p=1,s=1,v=1,c=1,r=1,C=1'
        self.ae(parse_response(send_command(s, put, b'abc')), 'OK')
        s.pane_magnification(1.5, 0.5, 0.5)
        self.ae(len(s.update_graphics_layers()), 1)
        self.ae(s.reported_cell_size(), (10, 20))

        self.set_options({'magnify_raster_resolution': True})
        s.update_graphics_layers()
        self.ae(s.reported_cell_size(), (20, 40))
        self.set_options({'magnify_raster_resolution': False})
        s.update_graphics_layers()
        self.ae(s.reported_cell_size(), (10, 20))

    def test_image_annotations_are_per_placement(self):
        s = self.create_screen()
        svg = '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 10 10"><circle cx="5" cy="5" r="4"/></svg>'
        self.ae(parse_response(send_command(s, 'a=T,f=201,i=7,p=3,C=1', svg)), 'OK')
        s.cursor_position(2, 1)
        self.ae(parse_response(send_command(s, 'a=p,i=7,p=4,C=1')), 'OK')
        s.cursor_position(3, 1)
        self.ae(parse_response(send_command(s, 'a=p,i=7,p=5,C=1')), 'OK')

        title = 'Latency: café + throughput'
        description = 'One million requests\nThe median stayed below 20 ms.'
        details = 'https://example.com/results?mode=chart'
        body = ':'.join(f'{key}={quote(value, safe="")}' for key, value in dict(name=title, description=description, details=details).items())
        self.ae(annotate(s, f'v=1:op=set-image:i=7:p=3:purpose=essential:{body}:id=1'), ack())
        self.ae(annotate(s, 'v=1:op=set-image:i=7:p=4:purpose=decorative:name=Flourish'), b'')
        self.ae({entry[5]: entry[6] for entry in s.image_descriptions()}, {
            3: ('essential', title, description, details),
            4: ('decorative', 'Flourish', '', ''),
            5: None,
        })
        review = image_review_text(s.image_descriptions())
        self.assertIn(title + '\nEssential image, row 1, column 1.\n' + description, review)
        self.assertIn(details, review)
        self.assertIn('Unclassified image, row 3, column 1.', review)
        self.assertNotIn('Flourish', review)
        self.assertIn('Flourish', image_review_text(s.image_descriptions(), True))

    def test_image_annotation_validation_and_growth(self):
        s = self.create_screen()
        self.ae(annotate(s, 'v=1:op=clear-image:i=9:p=1:id=1'), ack(status='ENOENT'))
        self.ae(parse_response(send_command(s, 'a=T,f=24,i=9,p=1,s=1,v=1,C=1', b'abc')), 'OK')
        prefix = 'v=1:op=set-image:i=9:p=1:'
        for i in range(64):
            description = 'Chart row ' * 4096 + str(i)
            self.ae(annotate(s, f'{prefix}id={i}:purpose=informative:description={quote(description)}'), ack(i))
        original = s.image_descriptions()
        self.ae(original[0][6], ('informative', '', description, ''))
        for fields in (
            'v=2:i=9:p=1', 'v=3:i=9:p=1', 'v=4:i=9:p=1', 'v=1:p=1', 'v=1:i=9', 'v=1:i=0:p=1', 'v=1:i=9:p=0', 'v=1:i=9:p=4294967296',
            'v=1:i=9:p=1:purpose=important', 'v=1:i=9:p=1:name=x%4', 'v=1:i=9:p=1:name=x%zz', 'v=1:i=9:p=1:name=%FF',
            'v=1:i=9:p=1:name=%00', 'v=1:i=9:p=1:name=%0A', 'v=1:i=9:p=1:details=%1B', 'v=1:i=9:p=1:details=%C2%9B',
            'v=1:i=9:p=1:p=2', 'v=1:i=9:p=1:description=a:description=b',
        ):
            with self.subTest(fields=fields):
                self.ae(annotate(s, f'op=set-image:{fields}:id=1'), b'')
                self.ae(s.image_descriptions(), original)
        self.ae(annotate(s, prefix + 'name=Updated:id=1'), ack())
        self.ae(s.image_descriptions()[0][6], ('', 'Updated', '', ''))
        self.ae(annotate(s, 'v=1:op=clear-image:i=9:p=1:id=1'), ack())
        self.assertIsNone(s.image_descriptions()[0][6])

    def test_image_annotation_lifetime(self):
        s = self.create_screen(lines=3, scrollback=10)
        put = 'a=T,f=24,i=9,p=1,s=1,v=1,C=1'
        self.ae(parse_response(send_command(s, put, b'abc')), 'OK')
        annotate(s, 'v=1:op=set-image:i=9:p=1:purpose=essential:name=Chart')
        self.assertTrue(s.pause_rendering(True, 5000))
        send_command(s, 'a=d,d=i,i=9,p=1')
        self.assertIn('Chart', image_review_text(s.image_descriptions()))
        self.assertTrue(s.pause_rendering(False))
        self.ae(s.image_descriptions(), [])

        send_command(s, 'a=p,i=9,p=1,C=1')
        self.assertIsNone(s.image_descriptions()[0][6])
        annotate(s, 'v=1:op=set-image:i=9:p=1:purpose=essential:name=Chart')
        s.cursor_position(1, 2)
        send_command(s, 'a=p,i=9,p=1,C=1')
        self.assertIn('Chart\nEssential image, row 1, column 2.', image_review_text(s.image_descriptions()))
        parse_bytes(s, b'\x1b[?1049h')
        self.ae(s.image_descriptions(), [])
        self.ae(annotate(s, 'v=1:op=clear-image:i=9:p=1:id=1'), ack(status='ENOENT'))
        parse_bytes(s, b'\x1b[?1049l')
        self.assertIn('Chart', image_review_text(s.image_descriptions()))
        s.cursor_position(3, 1)
        s.index()
        self.ae(s.image_descriptions(), [])
        s.scroll(SCROLL_LINE, True)
        self.assertIn('Chart', image_review_text(s.image_descriptions()))
        s.scroll(SCROLL_LINE, False)
        send_command(s, put, b'def')
        self.assertIsNone(s.image_descriptions()[0][6])

    def test_unicode_placeholder_images_share_annotations(self):
        s = self.create_screen()
        self.ae(parse_response(send_command(s, 'a=T,f=24,i=42,p=1,s=2,v=2,c=2,r=2,U=1', b'abc' * 4)), 'OK')
        annotate(s, 'v=1:op=set-image:i=42:p=1:purpose=essential:name=Chart')
        self.ae(s.image_descriptions(), [])
        s.apply_sgr('38;5;42')
        s.apply_sgr('58;5;1')
        s.draw('\U0010eeee\u0305\U0010eeee\u0305')
        s.cursor_position(2, 1)
        s.draw('\U0010eeee\u030d\U0010eeee\u030d')
        s.update_only_line_graphics_data()
        self.assertIn('Chart\nEssential image', image_review_text(s.image_descriptions()))
        self.ae(image_review_text(s.image_descriptions()).count('Chart'), 1)


class TestPaneAccessibility(BaseTest):
    def test_viewport_text_and_navigation(self):
        screen = self.create_screen(cols=8, lines=2)
        screen.draw('a😀b')
        screen.carriage_return()
        screen.linefeed()
        screen.draw('cafe\u0301')
        snapshot = pane_text(screen)
        self.ae(snapshot['text'], 'a😀b\ncafe\u0301')
        self.ae(snapshot['caret'], len(snapshot['text']))
        screen.start_selection(0, 0)
        screen.update_selection(3, 0)
        snapshot = pane_text(screen)
        self.ae([snapshot['text'][first:last] for first, last in snapshot['selections']], ['a😀b'])
        screen.cursor_position(1, 4)
        self.ae(pane_text(screen)['caret'], 2)

    def test_text_annotations_and_one_shot_announcements(self):
        screen = self.create_screen(cols=18, lines=2)
        annotations = TextAnnotations()
        messages = []
        screen.callbacks.accessibility_set_text = lambda *args: annotations.set(screen, *args)
        screen.callbacks.accessibility_clear_text = annotations.clear
        screen.callbacks.accessibility_announce = lambda text, assertive: messages.append((text, assertive)) or 'OK'
        screen.draw('❯ *.txt')
        prompt = 'v=1:op=set-text:range=1:row=1:column=1:end_row=1:end_column=2:role=prompt:label=Search%3A:id=1'
        decor = 'v=1:op=set-text:range=2:row=1:column=3:end_row=1:end_column=4:role=decorative'
        success = b'\x1b]777;a11y;v=1:op=ack:id=1:status=OK\x1b\\'
        self.ae(annotate(screen, prompt), success)
        self.ae(annotate(screen, decor), b'')
        self.ae(annotate(screen, 'v=1:op=announce:text=Search%20failed:priority=assertive:id=1'), success)
        for _ in range(128):
            snapshot = pane_text(screen, annotations)
            self.ae(snapshot['text'], 'Search: .txt\n')
            self.ae(snapshot['roles'], [(0, 7, 'prompt')])
        self.ae(messages, [('Search failed', True)])
        self.ae(annotate(screen, 'v=1:op=announce:text=%00:priority=assertive:id=1'), b'')
        self.ae(annotate(screen, 'v=1:op=clear-text:range=1:id=1'), success)
        screen.cursor_position(1, 3)
        screen.draw('+')
        self.ae(pane_text(screen, annotations)['text'], '❯ +.txt\n')


class TestGraphicGlyphs(BaseTest):
    def test_subcell_glyphs_and_native_links(self):
        import json
        from kitty.accessibility import graphic_glyphs
        s = self.create_screen(cols=8, lines=2)
        s.draw('A')
        put = 'a=T,f=24,i=7,p=3,s=8,v=2,C=1'
        self.ae(parse_response(send_command(s, put, b'abc' * 16)), 'OK')
        s.cursor_position(2, 1)
        s.draw('Z')
        records = [
            {'x': 4, 'y': 1, 'tts': '春', 'description': 'spring symbol', 'next': ['relative', -3, 0]},
            {'x': 1, 'y': 1, 'tts': '!', 'next': ['cell', 0, 1]},
        ]
        def send(records):
            return annotate(s, 'v=1:op=set-glyphs:i=7:p=3:id=9:glyphs=' + quote(json.dumps(records)))
        self.assertIn(b'status=OK', send(records))
        parse_bytes(s, b'\x1b]777;flow;v=1:op=link:x=0:y=0:next=absolute:next_x=1:next_y=0\x1b\\')
        snap = pane_text(s)
        self.ae(snap['text'], 'A春!Z')
        self.ae(snap['cells'][0][1], (1, 3))
        self.ae([g.description for g in graphic_glyphs(s).values() if g.description], ['spring symbol'])
        for bad in (records * 2, [{'x': 8, 'y': 0}], [{'x': True, 'y': 1}], [{'x': 0, 'y': 0, 'tts': '\x1b'}]):
            self.assertIn(b'status=EINVAL', send(bad))
            self.ae(pane_text(s)['text'], snap['text'])
        self.assertIn(b'status=OK', send([]))
        self.assertNotIn('春', pane_text(s)['text'])
        send(records)
        send_command(s, 'a=d,d=i,i=7,p=3')
        self.ae(graphic_glyphs(s), {})

    def test_long_glyph_chain_and_replacement(self):
        import json
        count = 5000
        s = self.create_screen()
        self.ae(parse_response(send_command(s, f'a=T,f=24,i=9,p=1,s={count},v=1,c=2,r=1,C=1', b'abc' * count)), 'OK')
        records = [{'x': x, 'y': 0, 'tts': 'a', 'next': ['absolute', x - 1, 0]} for x in range(count - 1, 0, -1)]
        records.append({'x': 0, 'y': 0, 'tts': '!'})
        for first in ('A', 'B'):
            records[0]['tts'] = first
            annotate(s, 'v=1:op=set-glyphs:i=9:p=1:glyphs=' + quote(json.dumps(records)))
            self.ae(pane_text(s)['text'], first + 'a' * (count - 2) + '!')


class TestEditorViews(BaseTest):
    def test_editor_view_ranges_lifetime_and_multiple_buffers(self):
        import json
        from types import SimpleNamespace
        from kitty.text_views import TextViews

        screen = self.create_screen(cols=6, lines=4, cell_width=10, cell_height=20)
        views = TextViews()
        screen.callbacks.accessibility_update_view = lambda key, data: views.update(screen, key, data)
        window = SimpleNamespace(screen=screen, id=17, accessibility_frame=(0, 0, 60, 80), is_focused=True, title='Silkie')
        state = dict(text='A\n\nAA\n', caret=4, selection=[5, 4], visible=[0, 5], focused=True,
                     frame=[0, 0, 20, 40], pixels=True, name='first', revision=1,
                     rects=[[3, 4, 0, 20, 4, 8], [4, 5, 4, 20, 3, 8]])
        def update(key, delta):
            return annotate(screen, f'v=1:op=view:view={key}:id=1:data=' + quote(json.dumps(delta)))
        self.assertIn(b'status=OK', update(1, state))
        self.assertIn(b'status=OK', update(2, dict(state, frame=[2, 1, 20, 40], name='second')))
        a, b = views.snapshots(window)
        self.ae((a['focused'], b['focused']), (False, True))
        self.ae(a['text'], state['text'])
        self.ae(a['rows'], [(0, 1), (2, 2), (3, 5), (6, 6)])
        self.ae(b['frame'], (20, 20, 20, 40))
        self.ae(b['rects'], [(3, 4, 0, 20, 4, 8), (4, 5, 4, 20, 3, 8)])
        self.ae(b['selections'], [[4, 5]])
        self.assertIn(b'status=OK', update(2, {'caret': 3}))
        self.assertIn(b'status=EINVAL', update(2, {'caret': 20}))
        self.ae(views.snapshots(window)[1]['caret'], 3)
        self.assertIn(b'status=OK', update(2, {'edit': [3, 5, 'BB'], 'revision': 2}))
        self.ae(views.snapshots(window)[1]['text'], 'A\n\nBB\n')
        self.assertIn(b'status=OK', annotate(screen, 'v=1:op=clear-view:view=1:id=1'))
        self.ae(len(views.snapshots(window)), 1)
        parse_bytes(screen, b'\x1b[?1049h')
        self.ae(views.snapshots(window), [])
