# Runs only while an app is open. C executes this file through pyexec_file() the
# moment the shell grants the screen to a python app, and it returns as soon as the
# app is gone - so at boot and whenever no app is open, nothing here is loaded.
#
# Leaving an app kills it: the module is dropped from sys.modules and gc runs. There
# is no background retention and no tombstone, on purpose - an app must never keep
# competing with the system for input, display or CPU.

import sys
import time

import tg_shell

# --- stall detection for MicroPython applications ---------------------------
#
# The system has exactly two kinds of application: native C ones, which the OS guarantees, and MicroPython ones,
# which can hang inside tick(). Nothing in C can tell a hang from a slow frame without guessing, and the earlier
# attempt in C revoked healthy applications for the idle gap between two of them. So the container judges for
# itself, from a thread, because a hung tick() blocks this thread entirely.
_HANG_MS = 3000
_last_frame_ms = 0
_watch_running = False
_hang_shown = False


def _draw_hang():
    try:
        import tg_display as d
        d.clear(0x0000)
        d.text(4, 8, "无响应", 0xF800, 1)
        d.text(4, 24, "可能是PY进程结束", 0xFFFF, 1)
        d.text(4, 40, "请右滑返回", 0x07E0, 1)
        d.flush()
    except Exception:
        pass


def _watchdog():
    global _hang_shown
    while _watch_running:
        time.sleep_ms(250)
        if not _last_frame_ms:
            continue
        if time.ticks_diff(time.ticks_ms(), _last_frame_ms) > _HANG_MS:
            if not _hang_shown:
                _hang_shown = True
                print("host: frame overdue, reporting a hang")
                try:
                    tg_shell.hang(True)
                except Exception:
                    pass
                _draw_hang()


def _start_watchdog():
    global _watch_running
    if _watch_running:
        return
    _watch_running = True
    try:
        import _thread
        _thread.start_new_thread(_watchdog, ())
    except Exception as e:
        print("host: no watchdog thread %r" % (e,))


def _frame_mark():
    global _last_frame_ms, _hang_shown
    _last_frame_ms = time.ticks_ms()
    if _hang_shown:
        _hang_shown = False
        try:
            tg_shell.hang(False)
        except Exception:
            pass


# Which application the module in sys.modules belongs to. Re-entering the same application reuses the
# module instead of parsing app.py again: the second or third entry used to end in a hard fault inside
# the parser (instruction access fault in mp_parse, reached through gc_alloc), so the reload itself was
# the dangerous part. Apps are written to be re-entered: their start() opens what they need and their
# finally blocks close it.
_CURRENT = None


def _load(app_id):
    global _CURRENT
    # Always load from the card.
    #
    # This used to hand back sys.modules['app'] when the same application was re-entered, which meant an updated
    # application kept running its old code: install a new version, open it again, and nothing changed until the
    # board was reset. Measured today - three installs of the same application produced byte-identical screenshots.
    # An application is a few kilobytes; parsing it on every open costs milliseconds and removes a whole class of
    # "but I installed it" confusion.
    if 'app' in sys.modules:
        del sys.modules['app']
    path = '/sd/Apps/%s' % app_id
    if path not in sys.path:
        sys.path.insert(0, path)
    mod = __import__('app')
    _CURRENT = app_id
    return mod


def _unload(app_id):
    # The module is kept for the next entry into the same application (see _load); it is dropped only
    # when a different application takes the screen. Deleting and re-parsing on every visit is what
    # crashed the interpreter on the second or third entry.
    global _CURRENT
    if _CURRENT == app_id:
        return
    for name in ('app',):
        try:
            del sys.modules[name]
        except KeyError:
            pass
    path = '/sd/apps/%s' % app_id
    try:
        sys.path.remove(path)
    except ValueError:
        pass
    import gc
    gc.collect()



# --------------------------------------------------------------------- assistant
# HTTPS over MicroPython's ssl (no CA store needed), then the DeepSeek audio and chat
# APIs. The TGAI endpoint is unreachable from this network (TCP 443 times out), so the
# LLM base URL is configurable and defaults to DeepSeek's OpenAI-compatible API.

_CONFIG = '/sd/system/config.json'


def _config():
    try:
        import json
        with open(_CONFIG) as f:
            return json.load(f)
    except Exception:
        return {}


def _http(host, path, method, body, headers, timeout=25):
    """One HTTPS request; returns (status, body_bytes). Reads Content-Length only -
    every call the assistant makes is small enough that chunked reads are not needed."""
    import socket
    import ssl
    import time

    addr = socket.getaddrinfo(host, 443)[0][-1]
    s = socket.socket()
    s.settimeout(timeout)
    s.connect(addr)
    ss = ssl.wrap_socket(s, server_hostname=host)
    try:
        hdr = '%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n' % (method, path, host)
        for k, v in headers.items():
            hdr += '%s: %s\r\n' % (k, v)
        hdr += 'Content-Length: %d\r\n\r\n' % len(body)
        ss.write(hdr.encode())
        if body:
            ss.write(body)

        buf = b''
        while b'\r\n\r\n' not in buf:
            chunk = ss.read(512)
            if not chunk:
                break
            buf += chunk
        if b'\r\n\r\n' not in buf:
            return 0, b''
        raw_hdr, rest = buf.split(b'\r\n\r\n', 1)
        status = 0
        length = None
        for line in raw_hdr.split(b'\r\n'):
            low = line.lower()
            if low.startswith(b'http/'):
                parts = line.split(b' ')
                if len(parts) > 1:
                    status = int(parts[1])
            elif low.startswith(b'content-length:'):
                length = int(line.split(b':')[1].strip())
        if length is None:
            out = b''
            while True:
                chunk = ss.read(512)
                if not chunk:
                    break
                out += chunk
        else:
            out = rest
            while len(out) < length:
                chunk = ss.read(512)
                if not chunk:
                    break
                out += chunk
            out = out[:length]
        return status, out
    finally:
        try:
            ss.close()
        except Exception:
            pass


def _asr(pcm, key):
    """Transcribe 16 kHz mono PCM. The WAV is streamed straight into the TLS socket:
    building the whole request body first doubled the memory for long recordings (a
    minute is 1.9 MB) and the upload failed. The service takes up to 120 s / 8 MiB per
    request."""
    import json
    import socket
    import ssl
    import ustruct

    boundary = 'tgosboundary'
    head = ('--%s\r\n' % boundary).encode()
    head += b'Content-Disposition: form-data; name="file"; filename="q.wav"\r\n'
    head += b'Content-Type: audio/wav\r\n\r\n'
    wav_hdr = (b'RIFF' + ustruct.pack('<I', 36 + len(pcm)) + b'WAVEfmt ' +
               ustruct.pack('<IHHIIHH', 16, 1, 1, 16000, 32000, 2, 16) +
               b'data' + ustruct.pack('<I', len(pcm)))
    tail = ('\r\n--%s--\r\n' % boundary).encode()
    total = len(head) + len(wav_hdr) + len(pcm) + len(tail)

    addr = socket.getaddrinfo('api.deepseek.com', 443)[0][-1]
    sock = socket.socket()
    sock.settimeout(60)
    sock.connect(addr)
    ss = ssl.wrap_socket(sock, server_hostname='api.deepseek.com')
    try:
        hdr = 'POST /v1/tools/asr HTTP/1.1\r\nHost: api.deepseek.com\r\n'
        hdr += 'Authorization: Bearer %s\r\n' % key
        hdr += 'Content-Type: multipart/form-data; boundary=%s\r\n' % boundary
        hdr += 'Content-Length: %d\r\nConnection: close\r\n\r\n' % total
        ss.write(hdr.encode())
        ss.write(head)
        ss.write(wav_hdr)
        for off in range(0, len(pcm), 8192):
            ss.write(pcm[off:off + 8192])
        ss.write(tail)

        buf = b''
        while b'\r\n\r\n' not in buf:
            c = ss.read(256)
            if not c:
                break
            buf += c
        head_bytes, _, body = buf.partition(b'\r\n\r\n')
        status = 0
        try:
            status = int(head_bytes.split(b' ')[1])
        except Exception:
            pass
        while True:
            c = ss.read(512)
            if not c:
                break
            body += c
        if status != 200:
            print('assistant: asr http %d' % status)
            return ''
        try:
            return json.loads(body).get('text', '')
        except Exception as e:
            print('assistant: asr json %r' % (e,))
            return ''
    finally:
        try:
            ss.close()
        except Exception:
            pass


def _chat(messages, key, base, on_delta):
    """Streaming chat completion over a full message history, so follow-up questions
    keep the conversation context (each turn used to be a fresh, context-free request)."""
    import json
    import socket
    import ssl

    host_path = base.split('://', 1)[-1]
    host, _, prefix = host_path.partition('/')
    payload = json.dumps({
        'model': 'deepseek-chat',
        'messages': messages,
        'stream': True,
    }).encode()

    addr = socket.getaddrinfo(host, 443)[0][-1]
    sock = socket.socket()
    sock.settimeout(12)
    sock.connect(addr)
    ss = ssl.wrap_socket(sock, server_hostname=host)
    acc = ''
    try:
        hdr = 'POST /%s/chat/completions HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n' % (prefix, host)
        hdr += 'Authorization: Bearer %s\r\nContent-Type: application/json\r\n' % key
        hdr += 'Accept: text/event-stream\r\nContent-Length: %d\r\n\r\n' % len(payload)
        ss.write(hdr.encode())
        ss.write(payload)

        buf = b''
        while b'\r\n\r\n' not in buf:
            c = ss.read(256)
            if not c:
                break
            buf += c
        head, _, pending = buf.partition(b'\r\n\r\n')
        status = 0
        try:
            status = int(head.split(b' ')[1])
        except Exception:
            pass
        if status != 200:
            print('assistant: chat http %d' % status)
            return ''

        while True:
            if _aborted():
                break
            try:
                chunk = ss.read(512)
            except Exception:
                chunk = b''
            if not chunk:
                break
            pending += chunk
            while b'\n' in pending:
                line, _, pending = pending.partition(b'\n')
                line = line.strip()
                if not line.startswith(b'data:'):
                    continue
                data = line[5:].strip()
                if data == b'[DONE]':
                    return acc
                try:
                    piece = json.loads(data)['choices'][0].get('delta', {}).get('content') or ''
                except Exception:
                    continue
                if piece:
                    acc += piece
                    on_delta(acc)
    finally:
        try:
            ss.close()
        except Exception:
            pass
    return acc


def _tts_stream(text, key, voice, on_pcm):
    """Synthesise and play while the audio is still arriving.

    The TTS endpoint answers in chunks; waiting for the whole clip before playing added
    seconds of silence after every reply. on_pcm(bytes) is called for every slice that
    arrives, so the first sound comes out as soon as the first chunk lands."""
    import json
    import socket
    import ssl

    payload = json.dumps({'text': text, 'voice_id': voice, 'format': 'pcm'}).encode()
    addr = socket.getaddrinfo('api.deepseek.com', 443)[0][-1]
    sock = socket.socket()
    sock.settimeout(20)
    sock.connect(addr)
    ss = ssl.wrap_socket(sock, server_hostname='api.deepseek.com')
    total = 0
    try:
        hdr = 'POST /v1/tools/tts HTTP/1.1\r\nHost: api.deepseek.com\r\n'
        hdr += 'Authorization: Bearer %s\r\n' % key
        hdr += 'Content-Type: application/json\r\n'
        hdr += 'Content-Length: %d\r\nConnection: close\r\n\r\n' % len(payload)
        ss.write(hdr.encode())
        ss.write(payload)

        buf = b''
        while b'\r\n\r\n' not in buf:
            c = ss.read(256)
            if not c:
                break
            buf += c
        head, _, rest = buf.partition(b'\r\n\r\n')
        status = 0
        chunked = False
        try:
            status = int(head.split(b' ')[1])
        except Exception:
            pass
        for line in head.split(b'\r\n'):
            if line.lower().startswith(b'transfer-encoding:') and b'chunked' in line.lower():
                chunked = True
        if status != 200:
            print('assistant: tts http %d' % status)
            return 0

        buf = rest
        if chunked:
            while True:
                while b'\r\n' not in buf:
                    c = ss.read(256)
                    if not c:
                        return total
                    buf += c
                line, _, buf = buf.partition(b'\r\n')
                try:
                    size = int(line.split(b';')[0].strip(), 16)
                except Exception:
                    return total
                if size == 0:
                    return total
                while len(buf) < size + 2:
                    c = ss.read(1024)
                    if not c:
                        return total
                    buf += c
                piece = buf[:size]
                buf = buf[size + 2:]
                total += len(piece)
                if _aborted() or on_pcm(piece) is False:
                    return -total            # stop playback and drop the request
        else:
            if buf:
                total += len(buf)
                if on_pcm(buf) is False:
                    return -total
            while True:
                c = ss.read(1024)
                if not c:
                    break
                total += len(c)
                if _aborted() or on_pcm(c) is False:
                    return -total
    finally:
        try:
            ss.close()
        except Exception:
            pass
    return total


def _tts(text, key, voice):
    """DeepSeek TTS: 24 kHz 16-bit mono PCM."""
    import json

    payload = json.dumps({'text': text, 'voice_id': voice, 'format': 'pcm'}).encode()
    st, out = _http('api.deepseek.com', '/v1/tools/tts', 'POST', payload,
                    {'Authorization': 'Bearer ' + key,
                     'Content-Type': 'application/json'}, timeout=20)
    if st != 200:
        print('assistant: tts http %d' % st)
        return b''
    return out


def _aborted():
    """True when the wearer left the assistant by gesture. Checked between steps so a
    turn that is still on the network does not drag the page back."""
    try:
        return tg_shell.ai_abort()
    except Exception:
        return False


# One turn may not run longer than this: a slow network must not pin the page open
# (the wearer cannot leave it by waiting, and while it is up the wake task is paused).
TURN_BUDGET_MS = 30000

_EXIT_WORDS = ('再见', '拜拜', '好了', '退出', '不用了', '结束')


def _says_exit(text):
    for w in _EXIT_WORDS:
        if w in text:
            return True
    return False


def _play(clip):
    """Play 24 kHz TTS audio, checking for a cancel gesture between chunks."""
    import tg_audio as audio
    played = 0
    for i in range(0, len(clip), 4096):
        if _aborted():
            return -played
        played += audio.play_rate(clip[i:i + 4096], 24000)
    return played


_CTX = '/sd/system/ai_ctx.json'


def _ctx_load():
    """Conversation history lives on the card, not in RAM: it survives a reboot and
    costs no memory. Only a short window is sent with each request."""
    import json
    try:
        with open(_CTX) as f:
            data = json.loads(f.read())
        if isinstance(data, list):
            return data[-16:]
    except Exception:
        pass
    return []


def _ctx_clear():
    """Drop the stored conversation when the assistant is left: it belongs to that
    session, and the card space is better spent on other things."""
    import os
    try:
        os.remove(_CTX)
        print('assistant: context cleared')
    except OSError:
        pass
    except Exception as e:
        print('assistant: context clear failed %r' % (e,))


def _ctx_save(history):
    import json
    try:
        with open(_CTX, 'w') as f:
            f.write(json.dumps(history[-16:]))
    except Exception as e:
        print('assistant: context save failed %r' % (e,))


def _speech(audio, gate=3000, tries=3):
    """True when the wearer has started talking: over the gate in consecutive checks."""
    hits = 0
    for _ in range(tries):
        try:
            if audio.rms(20) > gate:
                hits += 1
            else:
                hits = 0
        except Exception:
            return False
    return hits >= tries


def _assistant():
    """Wake word, then a conversation.

    The panel is released as soon as the reply text is complete - the wearer asked for
    that explicitly - and the speech plays on while they look at their previous page. If
    they start talking during playback it is cut immediately (the TTS request is dropped,
    not just muted) and recording starts at once, so a second turn does not wait for the
    first answer to finish being read out."""
    import gc
    import time

    cancelled = False
    turns = 0
    try:
        cfg = _config()
        key = cfg.get('deepseek_key', '')
        base = cfg.get('llm_base', 'https://api.deepseek.com').rstrip('/')
        voice = cfg.get('voice_id', 'stella')
        if not key:
            tg_shell.ai(3, '缺少 deepseek_key')
            time.sleep_ms(2000)
            return

        # This board has 32 MB of PSRAM and almost all of it idle. Growing the heap up
        # front (8 MB) means no mid-conversation growth, and lets a recording run to the
        # service's full 120 s without fighting for memory.
        try:
            gc.collect()
            reserve = bytearray(8 * 1024 * 1024)
            del reserve
            gc.collect()
            print('assistant: heap %d free' % gc.mem_free())
        except Exception as e:
            print('assistant: heap reserve skipped %r' % (e,))

        try:
            import tg_audio as audio
            audio.chime()
            audio.idle()
        except Exception as e:
            print('assistant: chime failed %r' % (e,))

        injected = tg_shell.ask_take()
        last_ask = None
        idle_rounds = 0
        history = _ctx_load()
        print('assistant: context %d' % len(history))
        while turns < 5:
            if injected:
                ask = injected
                injected = ''
                tg_shell.ai(1, '')
            else:
                tg_shell.ai(1, '')
                time.sleep_ms(200)
                try:
                    pcm = audio.listen(120000 if turns == 0 else (60000 if idle_rounds == 0 else 8000))
                except Exception as e:
                    print('assistant: listen failed %r' % (e,))
                    break
                if len(pcm) < 4800:
                    # nothing said: keep the page and keep waiting for the next question
                    pcm = None
                    idle_rounds += 1
                    if idle_rounds > 24:
                        print('assistant: idle for a while, still leaving the page up')
                        break
                    time.sleep_ms(150)
                    continue
                idle_rounds = 0
                if _aborted():
                    cancelled = True
                    pcm = None
                    break
                tg_shell.ai(2, '')
                ask = _asr(pcm, key)
                pcm = None
                gc.collect()
                print('assistant: asr %r' % (ask[:40],))
                if not ask:
                    break
                if _says_exit(ask):
                    print('assistant: exit phrase')
                    tg_shell.ai_dismiss()
                    cancelled = True
                    break
                if last_ask is not None and ask == last_ask:
                    print('assistant: repeated transcript, stopping')
                    break

            last_ask = ask
            turns += 1
            tg_shell.ai(2, ask)
            history.append({'role': 'user', 'content': ask})
            reply = _chat(history, key, base, lambda partial: tg_shell.ai(3, partial))
            if not reply:
                reply = '（没有返回内容）'
                tg_shell.ai(3, reply)
            print('assistant: reply %d chars' % len(reply))
            history.append({'role': 'assistant', 'content': reply})
            if len(history) > 16:
                history = history[-16:]
            _ctx_save(history)

            if _aborted():
                cancelled = True
                break

            # The page stays with the answer on it: the wearer reads and listens, then
            # leaves with a gesture (or an exit phrase). Nothing here takes the screen
            # away on its own. ai_active lets a gesture cut the playback.
            tg_shell.ai(0)
            tg_shell.ai_active(1)
            gc.collect()

            interrupted = {'v': False}
            carry = {'b': b''}

            def _sink(piece):
                if _aborted():
                    interrupted['v'] = True
                    return False
                if _speech(audio):
                    interrupted['v'] = True
                    print('assistant: wearer talking, cutting playback')
                    return False
                # PCM frames are two bytes. A slice can split one, and dropping the
                # odd byte shifts every later sample - the rest of the clip plays as
                # noise. Hold the spare byte until the next slice arrives.
                data = carry['b'] + piece
                if len(data) & 1:
                    carry['b'] = data[-1:]
                    data = data[:-1]
                else:
                    carry['b'] = b''
                if data:
                    audio.play_rate(data, 24000)
                return True

            try:
                sent = _tts_stream(reply[:200], key, voice, _sink)
                print('assistant: tts %d' % sent)
            except Exception as e:
                print('assistant: tts failed %r' % (e,))
            finally:
                tg_shell.ai_active(0)
                try:
                    audio.idle()
                except Exception:
                    pass
            gc.collect()

            if interrupted['v']:
                # the wearer cut in: go straight back to listening
                continue
            # normal end of an answer: wait for the next question
        print('assistant: %d turn(s)' % turns)
        time.sleep_ms(200)
    except Exception as e:
        print('assistant: failed %r' % (e,))
    finally:
        try:
            import tg_audio as audio
            audio.idle()
        except Exception:
            pass
        tg_shell.ai(0)
        # No automatic exit: the wearer reads or listens and then leaves with a gesture
        # (or by saying one of the exit phrases). The page stays as it is - but the
        # session's context on the card and the memory it held are released here.
        _ctx_clear()
        try:
            import tg_audio as audio
            audio.release()          # give the recording buffer back
        except Exception:
            pass
        gc.collect()
        print('assistant: free %d after exit' % gc.mem_free())
        print('assistant: done (page left for the wearer)')


def _write_config():
    """Store the JSON handed over by the control API. Runs in the VM task, which is the
    only place where touching the filesystem is safe."""
    text = tg_shell.config_take()
    print('host: config %d bytes' % len(text))
    if not text:
        return
    try:
        with open('/sd/system/config.json', 'w') as f:
            f.write(text)
        tg_shell.ai(3, '配置已保存')
    except Exception as e:
        print('host: config failed %r' % (e,))
        tg_shell.ai(3, '配置写入失败')
    time.sleep_ms(1500)
    tg_shell.ai(0)
    tg_shell.page('menu')


def _run(app_id):
    if app_id == 'config':
        _write_config()
        return
    if app_id == 'assistant':
        print('host: assistant')
        try:
            _assistant()
        except Exception as e:
            print('host: assistant failed %r' % (e,))
            tg_shell.ai(0)
            tg_shell.page('menu')
        return
    try:
        app = _load(app_id)
    except Exception as e:
        print('host: load %s failed %r' % (app_id, e))
        try:
            tg_shell.note_error('load %s: %r' % (app_id, e))
        except Exception:
            pass
        tg_shell.app(False)
        return

    print('host: start %s' % app_id)
    tg_shell.app(True)                 # tells C an app is on screen now
    _frame_mark()
    _start_watchdog()
    try:
        if hasattr(app, 'start'):
            app.start()
        misses = 0
        while True:
            if not tg_shell.app():
                # One bad reading happens while the shell finishes the entrance; only
                # a sustained revoke means the wearer really left the app.
                misses += 1
                if misses >= 10:
                    print('host: %s left by the shell' % app_id)
                    break
                time.sleep_ms(20)
                continue
            misses = 0
            _frame_mark()
            ev = tg_shell.app_event()
            if ev is not None and hasattr(app, 'event'):
                try:
                    if app.event(ev):
                        break
                except Exception as e:
                    print('host: event %r raised %r' % (ev, e))
            if hasattr(app, 'tick'):
                app.tick()
            # Card requests from the console are serviced here: the supervisor loop that normally does it is not
            # reached while this container runs.
            try:
                tg_shell.pump()
            except Exception:
                pass
            time.sleep_ms(20)
    except Exception as e:
        print('host: %s crashed %r' % (app_id, e))
        try:
            tg_shell.note_error('%s crashed: %r' % (app_id, e))
        except Exception:
            pass
    finally:
        if hasattr(app, 'stop'):
            try:
                app.stop()
            except Exception:
                pass
        tg_shell.app(False)
        _unload(app_id)
        print('host: %s killed' % app_id)


# Resident container: it stays loaded and asks for work. Sleeping here is a C call
# that releases the GIL, so nothing of ours burns CPU between apps.
while True:
    req = tg_shell.take_request()
    if not req:
        time.sleep_ms(20)
        continue
    _run(req)
