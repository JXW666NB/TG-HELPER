# beep - exercise the audio output path from Python and report what each call returns.
import tg_audio
import time

try:
    import tg_display as d
except Exception:
    d = None

_lines = []


def _log(s):
    _lines.append(str(s)[:26])
    del _lines[:-7]


def start():
    _log("init=%r" % (tg_audio.init() if hasattr(tg_audio, "init") else "no"))
    for name, call in (
        ("chime()", lambda: tg_audio.chime()),
        ("tone(880,200)", lambda: tg_audio.tone(880, 200)),
        ("play(buf)", lambda: tg_audio.play(bytes(1600))),
    ):
        try:
            _log("%s -> %r" % (name, call()))
        except Exception as e:
            _log("%s EX %s" % (name, type(e).__name__))
        time.sleep_ms(150)


def _draw():
    if d is None:
        return
    d.clear(0x0000)
    d.text(4, 2, "AUDIO TEST", 0x07E0, 1)
    y = 16
    for l in _lines[-6:]:
        d.text(4, y, str(l)[:26], 0xFFFF, 1)
        y += 10
    d.flush()


def tick():
    _draw()


def event(name):
    return False
