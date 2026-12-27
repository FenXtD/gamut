# SPDX-License-Identifier: Apache-2.0
# Regenerates the heightmap fixtures (ADR-1278) with the reference encoders: tifffile and
# OpenEXR 3.5 (pip install tifffile imagecodecs OpenEXR numpy). Run from this folder.
import numpy as np, tifffile, OpenEXR
W,H=17,9
y,x=np.mgrid[0:H,0:W]
base=(10*x+3*y).astype(np.float64)
f=base+0.25
tifffile.imwrite('f32_none.tif',f.astype('<f4'))
tifffile.imwrite('f32_lzw_pred3.tif',f.astype('<f4'),compression='lzw',predictor=3)
tifffile.imwrite('u16_lzw_pred2_be.tif',base.astype('>u2'),compression='lzw',predictor=2,byteorder='>')
nd=base.astype('<i2'); nd[0,0]=-9999
tifffile.imwrite('i16_deflate_tiled_nodata.tif',nd,compression='zlib',tile=(16,16),extratags=[(42113,'s',0,'-9999',True)])
tifffile.imwrite('u8_packbits.tif',base.astype('u1'),compression='packbits')
tifffile.imwrite('f16_deflate.tif',f.astype('<f2'),compression='zlib',predictor=3)
tifffile.imwrite('f64_strips.tif',f.astype('<f8'),rowsperstrip=4)
tifffile.imwrite('u16_planar_rgb.tif',np.stack([base,base*0,base*0]).astype('<u2'),planarconfig='separate',photometric='rgb')
comps={'none':OpenEXR.NO_COMPRESSION,'rle':OpenEXR.RLE_COMPRESSION,'zips':OpenEXR.ZIPS_COMPRESSION,'zip':OpenEXR.ZIP_COMPRESSION,'piz':OpenEXR.PIZ_COMPRESSION,'pxr24':OpenEXR.PXR24_COMPRESSION}
for n,c in comps.items():
    OpenEXR.File({"compression":c,"type":OpenEXR.scanlineimage},{"Y":f.astype(np.float32)}).write(f'f32_{n}.exr')
    OpenEXR.File({"compression":c,"type":OpenEXR.scanlineimage},{"Y":f.astype(np.float16)}).write(f'f16_{n}.exr')
td=OpenEXR.TileDescription(); td.xSize=8; td.ySize=4; td.mode=OpenEXR.ONE_LEVEL
OpenEXR.File({"compression":OpenEXR.ZIP_COMPRESSION,"type":OpenEXR.tiledimage,"tiles":td},{"Y":f.astype(np.float32)}).write('f32_tiled_zip.exr')
OpenEXR.File({"compression":OpenEXR.PIZ_COMPRESSION},{"R":f.astype(np.float16),"G":np.zeros((H,W),np.float16),"B":np.zeros((H,W),np.float16)}).write('rgb_piz.exr')
OpenEXR.File({"compression":OpenEXR.B44_COMPRESSION},{"Y":f.astype(np.float16)}).write('f16_b44.exr')
# larger PIZ to exercise Huffman with many codes
big=np.random.default_rng(3).normal(100,30,(64,80)).astype(np.float32)
OpenEXR.File({"compression":OpenEXR.PIZ_COMPRESSION},{"Y":big.astype(np.float16)}).write('noise_piz_80x64.exr')
big.astype(np.float16).astype('<f4').tofile('noise_piz_80x64.f32')
OpenEXR.File({"compression":OpenEXR.PIZ_COMPRESSION},{"Y":big}).write('noise32_piz_80x64.exr')
big.astype('<f4').tofile('noise32_piz_80x64.f32')
OpenEXR.File({"compression":OpenEXR.PXR24_COMPRESSION},{"Y":big}).write('noise32_pxr24_80x64.exr')
# PFM: greyscale, little endian, bottom row first
with open('f32_ref.pfm','wb') as fh:
    fh.write(b'Pf\n17 9\n-1.0\n'); fh.write(f[::-1].astype('<f4').tobytes())
# 3x2 tile set of 5x4 tiles sharing edges: whole image 13x7 = 10x+3y
import os
os.makedirs('tiles',exist_ok=True)
Y,X=np.mgrid[0:7,0:13]; whole=(10*X+3*Y).astype('<u2')
for ty in range(2):
    for tx in range(3):
        t=whole[ty*3:ty*3+4, tx*4:tx*4+5]
        tifffile.imwrite(f'tiles/hm_x{tx}_y{ty}.tif',t)
tifffile.imwrite('tiles/other_x0_y0.tif',whole[:4,:5])
