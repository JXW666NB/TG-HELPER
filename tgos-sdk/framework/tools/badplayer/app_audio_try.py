# 坏苹果 - a player, not a bundle.
#
# The media lives on the card and is never copied into the application:
#   /sd/Media/badapple.frames   u32 count, u32 w, u32 h, u8 fps, 3 reserved, then 1bpp frames
#   /sd/Media/badapple.wav      16 kHz mono 16-bit PCM (optional)
#
# The sound is played with tg_audio.play(), the blocking call the assistant already uses, one frame's
# worth of PCM at a time: that keeps the audio hardware on a path known to work, and the blocking
# write paces the pictures. The streaming API exists, but every attempt to open it while the wake
# engine owns the microphone ended in an I2S channel error and a reset.

import struct
import time

import tg_audio
import tg_display
import tg_shell

_FRAMES = '/sd/Media/badapple.frames'
_SONG = '/sd/Media/badapple.wav'
_AUDIO_SLICE_MS = 20          # play the frame's audio in slices this long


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
    else:
        # The codec has to be brought up before the first write: tg_audio.play() on a path that was
        # never initialised blocks in the I2S driver instead of returning an error.
        try:
            tg_audio.init(rate)
            tg_audio.idle()
        except Exception:
            song_f = _NoSong()

    bytes_per = ((w + 7) // 8) * h
    frame_ms = 1000 // fps
    samples_per_frame = (rate * frame_ms) // 1000
    slice_samples = (rate * _AUDIO_SLICE_MS) // 1000
    buf = bytearray(bytes_per)
    audio = bytearray(samples_per_frame * 2)

    for _ in range(count):
        if not tg_shell.app():
            break
        # the sound for this frame, in slices, blocking: it paces the picture
        if not isinstance(song_f, _NoSong):
            got = song_f.readinto(audio)
            if got:
                if got % 2:
                    got -= 1
                off = 0
                while off < got:
                    n = min(slice_samples * 2, got - off)
                    n -= n % 2
                    if n <= 0:
                        break
                    tg_audio.play(memoryview(audio)[off:off + n])
                    off += n
        if frames_f.readinto(buf) != bytes_per:
            break
        tg_display.blit_mono(0, 0, w, h, bytes(buf), 0xFFFF, 0x0000)
        tg_display.flush()
    frames_f.close()
    song_f.close()


def event(name):
    return False
