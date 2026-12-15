# 坏苹果 - picture and sound, both from the card.
#
#   /sd/Media/badapple.frames   u32 count, u32 w, u32 h, u8 fps, 3 reserved, then 1bpp frames
#   /sd/Media/badapple.wav      16 kHz mono 16-bit PCM (optional)
#
# Sound goes through the audio output manager: one stream is opened for the whole playback and fed a
# frame's worth of PCM at a time, so the pictures and the music run together. Calling tg_audio.play()
# per chunk instead would queue a round trip 48 times a second and allocate a ring each time.

import struct
import time

import tg_audio
import tg_display
import tg_shell

_FRAMES = '/sd/Media/badapple.frames'
_SONG = '/sd/Media/badapple.wav'
_AHEAD_MS = 250          # keep this much audio queued: enough to ride out a slow frame,
                         # little enough that the sound cannot run ahead of the picture
_SLICE_MS = 40           # write the audio in pieces this long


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

    stream = -1
    if not isinstance(song_f, _NoSong):
        try:
            stream = tg_audio.out_open(rate, 'badplayer')
        except Exception:
            stream = -1
        if stream is None or stream < 0:
            stream = -1
            song_f = _NoSong()

    bytes_per = ((w + 7) // 8) * h
    frame_ms = 1000 // fps
    slice_bytes = (rate * _SLICE_MS // 1000) * 2
    buf = bytearray(bytes_per)
    audio = bytearray(slice_bytes)

    # The picture is paced by the clock, not by how fast the loop can run and not by the audio queue:
    # without this the frame loop free-runs and the film plays several times too fast. Frame n is due
    # at t_start + n * frame_ms, so a slow frame is absorbed and the average rate stays 12 per second.
    t_start = time.ticks_ms()
    try:
        for i in range(count):
            if not tg_shell.app():
                break
            if stream >= 0:
                queued = 0
                try:
                    queued = tg_audio.out_queued(stream)
                except Exception:
                    queued = 0
                # top the queue up to the limit; the write blocks only if the ring is full
                while queued * 1000 // rate < _AHEAD_MS:
                    got = song_f.readinto(audio)
                    if not got:
                        break
                    if got % 2:
                        got -= 1
                    tg_audio.out_write(stream, memoryview(audio)[:got])
                    queued += got // 2
            if frames_f.readinto(buf) != bytes_per:
                break
            tg_display.blit_mono(0, 0, w, h, bytes(buf), 0xFFFF, 0x0000)
            tg_display.flush()
            due = t_start + (i + 1) * frame_ms
            wait = time.ticks_diff(due, time.ticks_ms())
            if wait > 0:
                time.sleep_ms(wait)
    finally:
        if stream >= 0:
            try:
                tg_audio.out_drain(stream)
                tg_audio.out_close(stream)
            except Exception:
                pass
        frames_f.close()
        song_f.close()


def event(name):
    return False
