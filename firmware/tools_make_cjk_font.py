"""Static Bold instance of Noto Sans SC, subset to GB2312 level-1 hanzi + pinyin letters, for LVGL tiny_ttf."""
import sys
from fontTools.ttLib import TTFont
from fontTools.varLib import instancer
from fontTools import subset

src, out = sys.argv[1], sys.argv[2]
font = TTFont(src)
font = instancer.instantiateVariableFont(font, {"wght": 700})

chars = set()
for hi in range(0xB0, 0xD8):            # GB2312 level 1: the 3755 most common characters
    for lo in range(0xA1, 0xFF):
        try:
            chars.add(bytes([hi, lo]).decode("gb2312"))
        except UnicodeDecodeError:
            pass
chars |= set("āáǎàēéěèīíǐìōóǒòūúǔùǖǘǚǜüĀÁǍÀĒÉĚÈĪÍǏÌŌÓǑÒŪÚǓÙ")   # pinyin
chars |= set("，。！？、：；“”‘’（）《》·…")
chars |= {chr(c) for c in range(0x20, 0x7F)}

opts = subset.Options()
opts.layout_features = []
opts.hinting = False
opts.notdef_outline = True
opts.name_IDs = [1, 2]
opts.drop_tables += ["GSUB", "GPOS", "GDEF", "BASE", "vhea", "vmtx", "VORG", "DSIG"]
sub = subset.Subsetter(opts)
sub.populate(text="".join(chars))
sub.subset(font)
font.save(out)
print("glyphs:", len(font.getGlyphOrder()), "outline:", "glyf" if "glyf" in font else "CFF")
