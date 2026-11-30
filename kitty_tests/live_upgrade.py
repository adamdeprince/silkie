# License: GPLv3

from tempfile import TemporaryFile

from .base import BaseTest, parse_bytes


class LiveUpgrade(BaseTest):
    def test_repeated_screen_handoff(self) -> None:
        def screen():
            return self.create_screen(cols=36, lines=6, scrollback=15000)

        def checkpoint(source):
            dest = screen()
            with TemporaryFile() as file:
                source.live_upgrade_state(file, False)
                file.seek(0)
                dest.live_upgrade_state(file, True)
                self.ae(file.read(), b'')
            return dest

        source = screen()
        parse_bytes(source, b''.join(f'line {i:04}\r\n'.encode() for i in range(12000)))
        parse_bytes(source, b'\x1b]8;id=sample;https://example.com\x1b\\\x1b[1;38:0:1:65535:32768:1m' + 'e\u0301'.encode())
        parse_bytes(source, b'\x1b[?1049h\x1b[?2004h\x1b[>1uALT\r\n')
        # Each boundary leaves different parser-owned state in the checkpoint.
        for prefix, suffix in (
            (b'\x1b[38;2;21;82;', b'163mC'),
            (b'\xe7\x95', b'\x8c'),
            (b'\x1b]2;' + b'a' * (512 * 1024), b'\x1b\\D'),
        ):
            parse_bytes(source, prefix)
            dest = checkpoint(source)
            self.ae(str(dest.historybuf.line(11000)), str(source.historybuf.line(11000)))
            self.assertTrue(dest.is_using_alternate_linebuf())
            self.ae(dest.current_key_encoding_flags(), source.current_key_encoding_flags())
            parse_bytes(source, suffix)
            parse_bytes(dest, suffix)
            self.ae(str(dest.line(1)), str(source.line(1)))
            self.ae(dest.cpu_cells(0, 1), source.cpu_cells(0, 1))
            source = dest
        parse_bytes(source, b'\x1b[?1049l')
        self.assertIn('e\u0301', str(source.line(5)))
        self.ae(source.hyperlink_for_id(1), 'https://example.com')
        self.ae(source.deep_color(source.cursor.fg), (65535, 32768, 1, 1))
