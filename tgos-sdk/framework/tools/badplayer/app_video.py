# 坏苹果 - a player, not a bundle.
#
# The media lives on the card and is never copied into the application:
#   /sd/Media/badapple.frames   u32 count, u32 w, u32 h, u8 fps, 3 reserved, then 1bpp frames
#   /sd/Media/badapple.wav      16 kHz mono 16-bit PCM (optional: no song, still pictures)
#
# The reason is power. Writing several megabytes to this card in one go takes the supply down and
# resets the board, so the files are put there by a computer with a card reader, and the glasses only
# read them.

import struct
import time

import tg_audio
import tg_display
import tg_shell

_FRAMES = '/sd/Media/badapple.frames'
_SONG = '/sd/Media/badapple.wav'
_AHEAD_MS = 700
_AUDIO_CHUNK = 8000


class _NoSong(object):
    def readinto(self, buf):
        return 0

    def close(self):
        pass


def _wav_open(path):
    try:
        f = open(path, 'rb')
    except OSError:
        return None, 16000
    head = f.read(12)
    if len(head) < 12:
        f.close()
        return None, 16000
    if head[8:12] == b'data':
        size = struct.unpack('<I', head[4:8])[0]
        f.seek(44)
        return f, 16000
    f.seek(12)
    rate = 16000
    while True:
        hdr = f.read(8)
        if len(hdr) < 8:
            break
        cid = hdr[0:4]
        size = struct.unpack('<I', hdr[4:8])[0]
        if cid == b'fmt ':
            body = f.read(size)
            if len(body) >= 8:
                rate = struct.unpack('<I', body[4:8])[0]
        elif cid == b'data':
            return f, rate
        else:
            f.seek(size + (size & 1), 1)
    f.close()
    return None, rate


def _frames_head(f):
    f.seek(0)
    head = f.read(16)
    if len(head) < 16:
        return 0, 160, 80, 12
    count, w, h = struct.unpack('<III', head[:12])
    fps = head[12] if head[12] else 12
    return count, w, h, fps


def start():
    tg_display.init()
    tg_display.clear(0x0000)
    tg_display.text(4, 34, '坏苹果', 0xFFFF, 0x0000, 1)
    tg_display.flush()


def _hint(text, colour=0x8410):
    tg_display.init()
    tg_display.clear(0x0000)
    tg_display.text(4, 20, '坏苹果', 0xFFFF, 0x0000, 1)
    tg_display.text(4, 40, text, colour, 0x0000, 1)
    tg_display.flush()


def tick():
    try:
        frames_f = open(_FRAMES, 'rb')
    except OSError:
        _hint('缺少 /sd/Media/badapple.frames', 0xF800)
        time.sleep_ms(1500)
        return
    count, w, h, fps = _frames_head(frames_f)
    if count <= 0:
        frames_f.close()
        _hint('动画文件是空的', 0xF800)
        time.sleep_ms(1500)
        return
    frames_f.seek(16)
    song_f, rate = _wav_open(_SONG)
    if song_f is None:
        song_f = _NoSong()

    if False:
        tg_audio.stream_open(rate)
    bytes_per = ((w + 7) // 8) * h
    frame_ms = 1000 // fps
    buf = bytearray(bytes_per)
    audio = bytearray(_AUDIO_CHUNK * 2)
    audio_total = 0
    if not isinstance(song_f, _NoSong):
        audio_total = 1 << 30          # let readinto decide when it ends
    t_start = time.ticks_ms()
    for i in range(count):
        if not tg_shell.app():
            break
        while False and audio_total:
            ahead = (tg_audio.stream_queued() * 1000) // rate
            if ahead >= _AHEAD_MS:
                break
            n = song_f.readinto(audio)
            if not n:
                audio_total = 0
                break
            if n % 2:
                n -= 1
            tg_audio.stream_write(memoryview(audio)[:n])
        if frames_f.readinto(buf) != bytes_per:
            break
        tg_display.blit_mono(0, 0, w, h, bytes(buf), 0xFFFF, 0x0000)
        tg_display.flush()
        target = t_start + (i + 1) * frame_ms
        wait = time.ticks_diff(target, time.ticks_ms())
        if wait > 0:
            time.sleep_ms(wait)
    pass
    frames_f.close()
    song_f.close()


def event(name):
    return False
