"""Generate sorted UTF-16 keys and little-endian 16-row 1bpp masks. Requires pillow, fonttools."""
from pathlib import Path
from PIL import ImageFont,Image,ImageDraw
from fontTools.ttLib import TTFont
import argparse,struct
ap=argparse.ArgumentParser();ap.add_argument('font');ap.add_argument('--index',type=int,default=0);ap.add_argument('--size',type=int,default=16);ap.add_argument('--threshold',type=int,default=100);ap.add_argument('-o',type=Path,default=Path(__file__).resolve().parents[1]/'components/lcd_gfx/font16.bin');a=ap.parse_args()
face=TTFont(a.font,fontNumber=a.index,lazy=True);cmap=face.getBestCmap();gb={ord(bytes([x,y]).decode('gb2312')) for x in range(176,248) for y in range(161,255) if x!=215 or y<250};assert len(gb)==6763
wanted=set(range(32,127))|gb|set(range(0x4e00,0xa000))|set(range(0x3000,0x3040))|set(range(0xff01,0xfff0))|set(range(0x2000,0x2070))|set(range(0x2100,0x2200))|set(range(0xa0,0x100))|set(range(0x2500,0x2700))|{0xfffd}
keys=sorted(cp for cp in wanted if cp in cmap and cp not in range(0x200b,0x2010));assert gb.issubset(keys);assert set(map(ord,'黯噩熟巧體愛臺灣夢龍聽風樂聲')).issubset(keys)
font=ImageFont.truetype(a.font,a.size,index=a.index,layout_engine=ImageFont.Layout.BASIC);rows=bytearray();missing=[]
for cp in keys:
 ch=chr(cp);width=8 if cp<127 else 16;mask=font.getmask(ch,mode='L');im=Image.frombytes('L',mask.size,bytes(mask)) if mask.size[0]*mask.size[1] else None
 dst=Image.new('L',(16,16));box=im.getbbox() if im else None
 if box:
  if 32<=cp<=126:
   l,t,r,b=font.getbbox(ch,anchor='ls');y=max(0,min(16-im.height,13+t))
  else:y=(16-im.height)//2
  if im.width>width or im.height>16:im=im.resize((min(width,im.width),min(16,im.height)),Image.Resampling.LANCZOS)
  dst.paste(im,((width-im.width)//2,max(0,y)))
 raw=dst.point(lambda p:255 if p>=a.threshold else 0).convert('1',dither=Image.Dither.NONE).tobytes();assert len(raw)==32
 if not any(raw) and 0x4e00<=cp<=0x9fff:missing.append(ch)
 rows.extend(struct.pack('<16H',*struct.unpack('>16H',raw)))
assert not missing,missing
blob=struct.pack('<I',len(keys))+struct.pack('<%dH'%len(keys),*keys)+rows;a.o.write_bytes(blob)
print('font glyphs',len(keys),'CJK',sum(0x4e00<=cp<=0x9fff for cp in keys),'GB2312',len(gb),'bytes',len(blob))
