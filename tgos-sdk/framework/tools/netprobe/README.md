# netprobe - what the interpreter really provides

An application installed over HTTP (`/install` with a `.tgp` built by `pack_tgp.py`) that reports, on the panel:

  * `socket` availability;
  * UDP: three numbered datagrams to the PC, then a wait for the reply on the same socket, so the result
    distinguishes "send returned" from "the datagram arrived and came back";
  * TCP: connects to the PC's listener and sends a line;
  * Bluetooth: whether the `bluetooth` module imports and whether `BLE().active(True)` succeeds.

Measured on the board with this build:

    socket: ok / udp sent: 3/3 / udp back: b'PC-ECHO-1' / tcp: connected
    bt module: ok / bt radio: OSError(5,)      <- the NimBLE host is not initialised yet

Files must be written without a UTF-8 BOM: a BOM at the start of app.py makes the loader fail with
"NameError: name '\ufeff' isn't defined".

Notes from using it:
  * an application can be installed while the system runs, but not while that same application is running;
  * while any application runs, /cat and /ls time out because the interpreter task is occupied.
