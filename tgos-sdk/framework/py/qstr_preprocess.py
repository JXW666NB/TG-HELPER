#!/usr/bin/env python3
# TGOS patch: portable replacement for the shell pipeline
#   cat A B C | sed 's/^Q(.*)/"&"/' | $CC -E <flags> - | sed 's/^"\(Q(.*)\)"/\1/' > out
# Windows cmd.exe has no sed and does not handle the quoting the same way.
import os
import subprocess

def _rsp_quote(arg):
    """Quote one argument for a GCC response file.

    GCC treats double quotes as grouping and backslash as an escape, so an
    argument like -DIDF_VER=\"v5.5.6\" must be escaped before writing or it
    swallows the tokens that follow it.
    """
    return '"' + arg.replace("\\", "\\\\").replace('"', '\\"') + '"'
import sys


def _read(path):
    with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
        return f.read()


def main():
    if len(sys.argv) != 7:
        sys.exit("usage: qstr_preprocess.py qpy qport qcollected cc flags_file out")
    qpy, qport, qcoll, cc, flags_file, out = sys.argv[1:7]

    text = _read(qpy) + _read(qport) + _read(qcoll)

    # quote Q(...) lines so the preprocessor leaves them alone
    quoted = []
    for line in text.splitlines(True):
        body = line.rstrip("\r\n")
        end = line[len(body):]
        if body.startswith("Q("):
            quoted.append('"' + body + '"' + end)
        else:
            quoted.append(line)
    payload = "".join(quoted).encode("utf-8", "surrogateescape")

    flags = [ln.strip() for ln in _read(flags_file).splitlines() if ln.strip()]

    # Pass compiler args through a GCC response file: the IDF flag list is
    # tens of kilobytes and exceeds the Windows command-line limit.
    import tempfile

    rsp_fd, rsp_path = tempfile.mkstemp(prefix="tg_pp_", suffix=".rsp")
    os.close(rsp_fd)
    with open(rsp_path, "w", encoding="utf-8", newline="\n") as rsp:
        rsp.write("-E\n")
        for flag in flags:
            rsp.write(_rsp_quote(flag) + "\n")
        rsp.write("-\n")
    try:
        proc = subprocess.run([cc, "@" + rsp_path], input=payload,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    finally:
        try:
            os.unlink(rsp_path)
        except OSError:
            pass
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr.decode("utf-8", "replace"))
        sys.exit(proc.returncode)

    # Remove the quotes again, dropping duplicate Q(...) entries.
    #
    # makeqstrdata.py normally de-duplicates, but it keys on the exact line, so
    # any formatting difference (which our pipeline can produce) lets the same
    # name through twice and the generated header then declares MP_QSTR_<x>
    # twice. De-duplicating here is cheap and makes the build deterministic.
    result = []
    seen = set()
    for line in proc.stdout.decode("utf-8", "surrogateescape").splitlines(True):
        body = line.rstrip("\r\n")
        end = line[len(body):]
        if len(body) >= 2 and body.startswith('"') and body.endswith('"') and body[1:].startswith("Q("):
            entry = body[1:-1]
            if entry in seen:
                continue
            seen.add(entry)
            result.append(entry + end)
        else:
            result.append(line)

    with open(out, "w", encoding="utf-8", errors="surrogateescape") as f:
        f.write("".join(result))


if __name__ == "__main__":
    main()
