"""Tests for cat_closeups.py: the icons it builds from the stock art; nothing here writes the assets."""

import re
import unittest

import cat_closeups as cc

ICONS_C = cc.REPO / "firmware/boards/shared/ui_status/ui_status_icons.c"


class Closeups(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.icons = {state: cc.closeup(cc.stock_icon(state), state) for state in cc.STATES}

    def test_each_icon_fills_the_firmware_frame(self):
        for state, icon in self.icons.items():
            self.assertEqual(len(cc.argb8888(icon)), cc.W * cc.H * 4, state)

    def test_the_frame_matches_the_firmware_descriptors(self):
        # A descriptor that disagrees with the blob draws garbage on the stick.
        source = ICONS_C.read_text()
        for name, value in (("CAT_ICON_W", cc.W), ("CAT_ICON_H", cc.H)):
            match = re.search(rf"#define {name} (\d+)", source)
            self.assertIsNotNone(match, name)
            self.assertEqual(int(match.group(1)), value, name)

    def test_the_committed_assets_have_the_frame_size(self):
        for state in cc.STATES:
            asset = cc.REPO / cc.ASSETS / f"cat_{state}_argb8888.bin"
            self.assertEqual(asset.stat().st_size, cc.W * cc.H * 4, state)

    def test_the_bottom_edge_fades_into_the_background(self):
        for state, icon in self.icons.items():
            self.assertEqual(max(icon.getpixel((x, cc.H - 1))[3] for x in range(cc.W)), 0, state)

    def test_the_face_centre_is_the_cat_not_background(self):
        for state, icon in self.icons.items():
            self.assertEqual(icon.getpixel((cc.W // 2, cc.FACE_Y))[3], 255, state)

    def test_badges_sit_inside_the_frame(self):
        for state, ((x0, y0, x1, y1), _shape) in cc.CUES.items():
            self.assertLessEqual(round((x1 - x0) * cc.BADGE_SCALE) + cc.BADGE_MARGIN, cc.W, state)
            self.assertLessEqual(round((y1 - y0) * cc.BADGE_SCALE) + cc.BADGE_MARGIN, cc.H, state)

    def test_bytes_are_bgra(self):
        icon = cc.Image.new("RGBA", (1, 1), (10, 20, 30, 40))
        self.assertEqual(cc.argb8888(icon), bytes((30, 20, 10, 40)))


if __name__ == "__main__":
    unittest.main()
