# SPDX-License-Identifier: MIT
# relay.py PC-PORT PHONE-PORT [SECONDS]: joins the PC's half of the remote GPU (which listens, each time a program opens
# it) with the phone's (adb forward tcp:PHONE-PORT localabstract:mali-remote), one program after another.
import socket, sys, threading, time

def pump(a, b):
    try:
        while True:
            d = a.recv(1 << 18)
            if not d:
                break
            b.sendall(d)
    except OSError:
        pass
    for s in (a, b):
        try:
            s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

pc, phone = int(sys.argv[1]), int(sys.argv[2])
end = time.time() + float(sys.argv[3]) if len(sys.argv) > 3 else None
while end is None or time.time() < end:
    try:
        a = socket.create_connection(("127.0.0.1", pc), 2)
    except OSError:
        time.sleep(0.05)
        continue
    a.settimeout(None)
    b = socket.create_connection(("127.0.0.1", phone))
    for s in (a, b):
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    t = threading.Thread(target=pump, args=(b, a), daemon=True)
    t.start()
    pump(a, b)
    t.join()
    a.close()
    b.close()
