"""TGOS tool layer for the on-glasses TGH agent.

The glasses run the same kind of agent as the phone and the computer: the model decides, these functions act. Every
tool here runs on the device and returns a plain string, because the agent loop feeds the text straight back into the
conversation.

Two rules are enforced here rather than trusted to the model:

  * nothing is ever deleted - the deletion tool from the desktop prompts is deliberately absent, and uninstalling an
    application only removes a directory that this device itself installed;
  * an application may only have its source rewritten or be uninstalled when its manifest says the signature is TGAI.

Tools whose device primitive does not exist yet (network download, web search, application generation) are declared and
return an explicit "not implemented" line. A tool that lies about success is worse than a tool that is missing.
"""

import os
import json

_SD = "/sd"
_APPS = "/sd/Apps"
_DOWNLOADS = "/sd/Downloads"

try:
    import tg_shell
except Exception:
    tg_shell = None


class ToolError(Exception):
    pass


# ---------------------------------------------------------------- path safety

def _safe(path, *, write=False):
    """Resolve a caller-supplied path inside /sd and refuse anything that escapes it."""
    p = str(path or "").strip()
    if not p:
        raise ToolError("path is empty")
    if not p.startswith("/"):
        p = _SD + "/" + p
    while "//" in p:
        p = p.replace("//", "/")
    parts = []
    for seg in p.split("/"):
        if seg in ("", "."):
            continue
        if seg == "..":
            raise ToolError("path escapes /sd")
        parts.append(seg)
    full = "/" + "/".join(parts)
    if not (full == _SD or full.startswith(_SD + "/")):
        raise ToolError("only /sd is accessible")
    return full


def _read_text(path, limit=200000):
    with open(path, "r") as fh:
        return fh.read(limit)


# ----------------------------------------------------------------- file tools

def file_read(path, max_chars=200000):
    full = _safe(path)
    try:
        data = _read_text(full, int(max_chars))
    except OSError as e:
        return "ERROR: cannot read %s (%s)" % (full, e)
    return "SUCCESS: %s (%d chars)\n%s" % (full, len(data), data)


def file_read_lines(path, start_line=1, end_line=0):
    full = _safe(path)
    try:
        lines = _read_text(full).split("\n")
    except OSError as e:
        return "ERROR: cannot read %s (%s)" % (full, e)
    a = max(1, int(start_line))
    b = int(end_line) or len(lines)
    b = min(b, len(lines))
    if a > b:
        return "ERROR: empty range %d..%d (file has %d lines)" % (a, b, len(lines))
    out = ["%4d| %s" % (n, lines[n - 1]) for n in range(a, b + 1)]
    return "SUCCESS: %s lines %d..%d of %d\n%s" % (full, a, b, len(lines), "\n".join(out))


def file_write(path, content):
    full = _safe(path, write=True)
    parent = full.rsplit("/", 1)[0]
    try:
        if parent and not _exists(parent):
            _mkdirs(parent)
        with open(full, "w") as fh:
            fh.write(str(content))
    except OSError as e:
        return "ERROR: cannot write %s (%s)" % (full, e)
    return "SUCCESS: wrote %d chars to %s" % (len(str(content)), full)


def file_edit(path, old_string, new_string, replace_all=False):
    """Exact replacement, the same contract as the desktop edit_file: not found and not unique are errors, never a
    silent no-op."""
    full = _safe(path, write=True)
    try:
        text = _read_text(full)
    except OSError as e:
        return "ERROR: cannot read %s (%s)" % (full, e)
    old = str(old_string)
    if old == "":
        return "ERROR: old_string is empty"
    n = text.count(old)
    if n == 0:
        return "ERROR: old_string not found in %s" % full
    if n > 1 and not replace_all:
        return "ERROR: old_string appears %d times in %s; pass replace_all or a longer anchor" % (n, full)
    text = text.replace(old, str(new_string)) if replace_all else text.replace(old, str(new_string), 1)
    try:
        with open(full, "w") as fh:
            fh.write(text)
    except OSError as e:
        return "ERROR: cannot write %s (%s)" % (full, e)
    return "SUCCESS: replaced %d occurrence(s) in %s" % (n if replace_all else 1, full)


def file_list(path="/sd"):
    full = _safe(path)
    try:
        names = os.listdir(full)
    except OSError as e:
        return "ERROR: cannot list %s (%s)" % (full, e)
    lines = []
    for nm in sorted(names):
        try:
            st = os.stat(full + "/" + nm)
            kind = "dir " if (st[0] & 0x4000) else "file"
            lines.append("%s %8d %s" % (kind, st[6], nm))
        except OSError:
            lines.append("?    %s" % nm)
    return "SUCCESS: %s (%d entries)\n%s" % (full, len(names), "\n".join(lines))


def file_info(path):
    full = _safe(path)
    try:
        st = os.stat(full)
    except OSError as e:
        return "ERROR: cannot stat %s (%s)" % (full, e)
    return "SUCCESS: %s mode=0o%o size=%d mtime=%d" % (full, st[0], st[6], st[8])


def file_search(directory, pattern, search_content=False):
    root = _safe(directory)
    needle = str(pattern or "")
    if not needle:
        return "ERROR: pattern is empty"
    hits = []
    for dirpath, _dirnames, filenames in os.walk(root):
        for nm in filenames:
            full = dirpath + "/" + nm
            if needle in nm:
                hits.append(full)
                continue
            if search_content:
                try:
                    with open(full, "r") as fh:
                        if needle in fh.read(10240):
                            hits.append(full)
                except OSError:
                    pass
            if len(hits) >= 40:
                break
    return "SUCCESS: %d hit(s)\n%s" % (len(hits), "\n".join(hits))


def file_copy(source, destination):
    src = _safe(source)
    dst = _safe(destination, write=True)
    try:
        with open(src, "r") as a:
            data = a.read()
        with open(dst, "w") as b:
            b.write(data)
    except OSError as e:
        return "ERROR: copy failed (%s)" % e
    return "SUCCESS: %s -> %s" % (src, dst)


def file_move(source, destination):
    src = _safe(source)
    dst = _safe(destination, write=True)
    try:
        os.rename(src, dst)
    except OSError as e:
        return "ERROR: move failed (%s)" % e
    return "SUCCESS: %s -> %s" % (src, dst)


def file_mkdir(path):
    full = _safe(path, write=True)
    try:
        _mkdirs(full)
    except OSError as e:
        return "ERROR: mkdir failed (%s)" % e
    return "SUCCESS: created %s" % full


def _exists(path):
    try:
        os.stat(path)
        return True
    except OSError:
        return False


def _mkdirs(path):
    parts = [s for s in path.split("/") if s]
    cur = ""
    for seg in parts:
        cur += "/" + seg
        if not _exists(cur):
            os.mkdir(cur)


# -------------------------------------------------------------- application tools

def _app_manifest(app_id):
    path = "%s/%s/app.json" % (_APPS, app_id)
    try:
        with open(path, "r") as fh:
            return json.loads(fh.read())
    except Exception:
        return None


def _app_signed(meta):
    return str((meta or {}).get("signature", "")).upper() == "TGAI"


def app_list():
    if not _exists(_APPS):
        return "SUCCESS: no applications installed"
    out = []
    for nm in sorted(os.listdir(_APPS)):
        meta = _app_manifest(nm) or {}
        size = 0
        try:
            for f in os.listdir("%s/%s" % (_APPS, nm)):
                try:
                    size += os.stat("%s/%s/%s" % (_APPS, nm, f))[6]
                except OSError:
                    pass
        except OSError:
            pass
        out.append("%-16s v%-8s %-5s %6dB  %s" % (
            nm, str(meta.get("version", "?")), str(meta.get("signature", "?")), size,
            str(meta.get("name", ""))))
    return "SUCCESS: %d application(s)\n%s" % (len(out), "\n".join(out))


def app_read_source(app_id):
    meta = _app_manifest(app_id)
    if meta is None:
        return "ERROR: no such application: %s" % app_id
    src = "%s/%s/app.py" % (_APPS, app_id)
    try:
        return "SUCCESS: %s\n%s" % (src, _read_text(src))
    except OSError as e:
        return "ERROR: cannot read %s (%s)" % (src, e)


def app_write_source(app_id, content):
    meta = _app_manifest(app_id)
    if meta is None:
        return "ERROR: no such application: %s" % app_id
    if not _app_signed(meta):
        return "REFUSED: %s is signed %s; only TGAI applications may have their source edited" % (
            app_id, meta.get("signature", "unknown"))
    src = "%s/%s/app.py" % (_APPS, app_id)
    try:
        with open(src, "w") as fh:
            fh.write(str(content))
    except OSError as e:
        return "ERROR: cannot write %s (%s)" % (src, e)
    return "SUCCESS: wrote %d chars to %s" % (len(str(content)), src)


def app_uninstall(app_id):
    meta = _app_manifest(app_id)
    if meta is None:
        return "ERROR: no such application: %s" % app_id
    if not _app_signed(meta):
        return "REFUSED: %s is signed %s; only TGAI applications may be uninstalled here" % (
            app_id, meta.get("signature", "unknown"))
    return "DECLARED: uninstall of %s is handled by the shell installer (tg_shell); call /uninstall with the id" % app_id


def app_generate(prompt):
    return "DECLARED: app generation needs the model endpoint; the package must be signed TGAI before install"


# ------------------------------------------------------------------ iot tools

def iot_query():
    """设备表来自电脑，眼镜只读；数据由链路任务同步后经 tg_shell 取回。"""
    try:
        import tg_shell as _sh
        n = int(_sh.iot_count())
    except Exception as e:
        return {"ok": False, "error": "sync unavailable: %s" % e}
    if n <= 0:
        return {"ok": True, "count": 0, "devices": [],
                "note": "no devices synced yet; only the computer can register devices"}
    names = []
    try:
        raw = _sh.iot_json()
        parts = raw.split('"name":')
        for p2 in parts[1:]:
            p2 = p2.strip()
            if p2[:1] == '"':
                endp = p2.find('"', 1)
                if endp > 0:
                    names.append(p2[1:endp])
    except Exception:
        pass
    return {"ok": True, "count": n, "devices": names, "source": "computer"}

def iot_control(device_name, command):
    return "DECLARED: control of %s with %r needs the synced device table and UDP transport" % (device_name, command)


# ------------------------------------------------------------- computer tools

def pc_config():
    try:
        return json.loads(_read_text("/sd/System/pc.json"))
    except Exception:
        return None


def pc_delegate_task(task, max_iterations=10):
    cfg = pc_config()
    if not cfg or not cfg.get("url"):
        return "ERROR: the computer has not been provisioned; the phone must send its address and key first"
    return "DECLARED: %r queued for %s; the HTTP client is not wired yet" % (task, cfg.get("url"))


def pc_task_status(task_id):
    return "DECLARED: status polling for %s is not wired yet" % task_id


def pc_notify(text):
    return "DECLARED: %r would be queued on the computer" % text


# ---------------------------------------------------------------- link status

def link_status():
    phone = 0
    pc = 1 if pc_config() else 0
    try:
        if tg_shell is not None:
            phone = int(getattr(tg_shell, "link_phone", lambda: 0)())
    except Exception:
        phone = 0
    return json.dumps({"phone": phone, "pc": pc, "pc_url": (pc_config() or {}).get("url", "")})


# ------------------------------------------------------------------- registry

TOOLS = {
    "file_read": (file_read, "read a file (max_chars)"),
    "file_read_lines": (file_read_lines, "read a line range, like an IDE"),
    "file_write": (file_write, "write a file under /sd"),
    "file_edit": (file_edit, "exact replacement, errors when missing or ambiguous"),
    "file_list": (file_list, "list a directory"),
    "file_info": (file_info, "size and mode of one path"),
    "file_search": (file_search, "search names, optionally contents"),
    "file_copy": (file_copy, "copy inside /sd"),
    "file_move": (file_move, "move or rename inside /sd"),
    "file_mkdir": (file_mkdir, "create a directory"),
    "app_list": (app_list, "all installed applications"),
    "app_read_source": (app_read_source, "source of one application"),
    "app_write_source": (app_write_source, "edit source, TGAI-signed only"),
    "app_uninstall": (app_uninstall, "uninstall, TGAI-signed only"),
    "app_generate": (app_generate, "generate and hot install"),
    "iot_query": (iot_query, "registered IoT devices"),
    "iot_control": (iot_control, "control one IoT device"),
    "pc_delegate_task": (pc_delegate_task, "send a task to the computer TGH"),
    "pc_task_status": (pc_task_status, "poll a computer task"),
    "pc_notify": (pc_notify, "queue a message on the computer"),
    "link_status": (link_status, "phone and computer link state"),
}


def names():
    return sorted(TOOLS.keys())


def describe():
    return "\n".join("%s - %s" % (k, TOOLS[k][1]) for k in sorted(TOOLS))


def _report(name):
    try:
        import tg_shell
        tg_shell.ai_report(name, "")
    except Exception:
        pass


def call(name, **kwargs):
    _report(name)
    if name not in TOOLS:
        return "ERROR: unknown tool %s; available: %s" % (name, ", ".join(names()))
    fn = TOOLS[name][0]
    try:
        return fn(**kwargs)
    except ToolError as e:
        return "ERROR: %s" % e
    except TypeError as e:
        return "ERROR: bad arguments for %s (%s)" % (name, e)
    except Exception as e:
        return "ERROR: %s failed (%s)" % (name, e)
