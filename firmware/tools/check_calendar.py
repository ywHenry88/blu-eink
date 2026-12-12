"""Inspect the firmware renderer using a host build of calendar_screen.c."""
import ctypes as ct
import datetime as dt
from pathlib import Path
import sys
import numpy as np
from PIL import Image

class Options(ct.Structure):
    _fields_ = [("orientation",ct.c_uint8), ("accent",ct.c_uint8),
                ("title",ct.c_char*65), ("target",ct.c_int32)]

lib = ct.CDLL(str(Path(sys.argv[1]).resolve()))
lib.calendar_render.argtypes = (ct.c_void_p, ct.c_int64, ct.POINTER(Options))
lib.calendar_render.restype = ct.c_bool
lib.calendar_until_midnight.argtypes = (ct.c_int64,)
palette = np.array([(31,25,43),(255,255,255),(240,211,7),(196,46,33),(0,0,0),
                    (25,69,170),(54,103,63)], dtype=np.uint8)
def render(date, direction=0, title=b""):
    seconds = int(dt.datetime.fromisoformat(date+"T00:00:00+08:00").timestamp())
    assert lib.calendar_until_midnight(seconds-1)==1
    assert lib.calendar_until_midnight(seconds)==86400
    raw = np.full(172802, 0xaa, np.uint8)
    assert lib.calendar_render(raw.ctypes.data+1, seconds, ct.byref(Options(direction,3,title,20819)))
    assert raw[0]==raw[-1]==0xaa
    packed=raw[1:-1]
    pix=np.stack([packed>>4,packed&15],axis=1).reshape(480,720)
    assert set(np.unique(pix))=={0,1,2,3,5,6}
    return np.rot90(pix,[1,3,2,0][direction])

for date in ["2026-12-13","2026-12-14","2026-12-31","2027-01-01","2026-02-17",
             "2026-05-31","2026-07-01","2027-02-06","2028-02-29","2100-12-31"]:
    for direction in [0,2]:
        title=b"New Year" if direction else b""
        pix=render(date,direction,title)
        assert np.array_equal(pix,render(date,direction+1,title))
        Image.fromarray(palette[pix]).save(Path(sys.argv[1]).parent/f"board-{date}-{direction}.png")
print("Offline rollover, orientation, color and bounds checks passed")
