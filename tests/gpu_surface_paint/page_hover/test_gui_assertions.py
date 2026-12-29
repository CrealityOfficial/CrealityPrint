"""Negative controls for the actual GUI image gate."""
import struct
import unittest
from PIL import Image, ImageDraw
from gui_assertions import visible_contour


class PixelEvidence(unittest.TestCase):
    def setUp(self):
        self.before=Image.new('RGBA',(640,32),(0,180,40,255))
        ImageDraw.Draw(self.before).rectangle((620,8,631,23),fill=(0,35,70,255))
        self.depth=struct.pack('<f',.5)*(640*32)

    def outlined(self,x):
        image=self.before.copy()
        ImageDraw.Draw(image).rectangle((x,10,x+2,21),fill='white')
        return image

    def test_actual_shading_can_be_dark(self):
        result=visible_contour(self.before,self.outlined(620),self.depth,self.depth,'blue')
        self.assertEqual(result['new_white_pixels'],36)

    def test_missing_contour_is_rejected(self):
        with self.assertRaisesRegex(AssertionError,'no visible white contour'):
            visible_contour(self.before,self.before,self.depth,self.depth,'blue')

    def test_contour_on_other_material_is_rejected(self):
        with self.assertRaisesRegex(AssertionError,'outside seeded visible material'):
            visible_contour(self.before,self.outlined(605),self.depth,self.depth,'blue')

    def test_even_one_changed_depth_pixel_is_rejected(self):
        changed=struct.pack('<f',.6)+self.depth[4:]
        with self.assertRaisesRegex(AssertionError,'changed the real scene depth'):
            visible_contour(self.before,self.outlined(620),self.depth,changed,'blue')


if __name__=='__main__':unittest.main()
