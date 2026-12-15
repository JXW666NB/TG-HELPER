# TGOS boot, frozen into the firmware.
#
# This is the whole reason the system starts without a filesystem. It used to live on the
# internal FAT as boot.py/main.py; when that filesystem was reformatted the device booted
# into a supervisor with nothing to supervise and no way to reach the network, because the
# only code that knew how to bring the display, the shell and the portal up had just been
# deleted. A frozen module always exists.
#
# Keep this file free of anything that can fail hard: every step is guarded, and the display
# comes up first so a failure further down still leaves a readable screen.

import sys
import time


def _step(name, fn):
    try:
        fn()
        print('TGOS: %s ok' % name)
        return True
    except Exception as exc:
        print('TGOS: %s fail %r' % (name, exc))
        return False


def _boot():
    ok_display = _step('display', lambda: __import__('tg_display').init())

    shell = __import__('tg_shell')
    _step('shell', lambda: shell.start())

    # The portal brings up the configuration AP when there are no credentials, and the
    # station connection otherwise. It needs the network interface, so the net module is
    # imported first and its bring-up is allowed to fail without stopping the shell.
    net = None
    try:
        net = __import__('tg_net')
    except Exception as exc:
        print('TGOS: net import fail %r' % exc)
    _step('portal', lambda: __import__('tg_portal').start())

    if net is not None:
        try:
            state = net.status()
            print('TGOS: net status %r' % (state,))
        except Exception as exc:
            print('TGOS: net status fail %r' % exc)

    if not ok_display:
        # A dark screen cannot be diagnosed by the wearer, so say it once more on the
        # console and keep going: the shell can still answer the HTTP control API.
        print('TGOS: display did not initialise, the panel may stay dark')
    print('TGOS: system ready')


_boot()
