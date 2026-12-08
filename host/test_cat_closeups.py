"""Tests for cat_closeups.py: the icons it builds from the stock art; nothing here writes the assets."""

import unittest

import cat_closeups as cc


class Closeups(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.icons = {state: cc.closeup(cc.stock_icon(state), state) for state in cc.STATES}

    def test_each_icon_fills_the_firmware_frame(self):
        for state, icon in self.icons.items():
            self.assertEqual(len(cc.argb8888(icon)), cc.SIZE * cc.SIZE * 4, state)

    def test_the_face_is_clipped_to_a_circle(self):
        # Bottom left lies outside the circle and no badge goes there.
        for state, icon in self.icons.items():
            self.assertEqual(icon.getpixel((2, cc.SIZE - 3))[3], 0, state)

    def test_the_centre_is_the_cat_not_background(self):
        for state, icon in self.icons.items():
            self.assertEqual(icon.getpixel((cc.SIZE // 2, cc.SIZE // 2))[3], 255, state)

    def test_badges_sit_inside_the_frame(self):
        for state, (box, _shape, (x, y)) in cc.CUES.items():
            self.assertLessEqual(x + box[2] - box[0], cc.SIZE, state)
            self.assertLessEqual(y + box[3] - box[1], cc.SIZE, state)

    def test_bytes_are_bgra(self):
        icon = cc.Image.new("RGBA", (1, 1), (10, 20, 30, 40))
        self.assertEqual(cc.argb8888(icon), bytes((30, 20, 10, 40)))


if __name__ == "__main__":
    unittest.main()
