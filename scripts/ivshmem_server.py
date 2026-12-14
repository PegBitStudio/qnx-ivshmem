#!/usr/bin/env python3
"""Minimal ivshmem-server (QEMU contrib protocol) for when the real binary is not installed.
Usage: ivshmem_server.py SOCKET_PATH [SIZE_BYTES] [VECTORS]"""
import os, selectors, socket, struct, sys

path = sys.argv[1]
size = int(sys.argv[2]) if len(sys.argv) > 2 else 1 << 20
nvec = int(sys.argv[3]) if len(sys.argv) > 3 else 1
pk = lambda v: struct.pack("<q", v)

shm = os.open("/dev/shm/ivshmem_db", os.O_CREAT | os.O_RDWR, 0o666)
os.ftruncate(shm, size)
if os.path.exists(path):
    os.unlink(path)
srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
srv.bind(path); srv.listen(8); os.chmod(path, 0o777)
sel = selectors.DefaultSelector()
sel.register(srv, selectors.EVENT_READ, None)
peers = {}  # id -> (conn, [eventfds])
next_id = 1

def send(conn, val, fd=None):
    socket.send_fds(conn, [pk(val)], [fd] if fd is not None else [])

print(f"ivshmem_server: {path} size={size} vectors={nvec}", flush=True)
while True:
    for key, _ in sel.select():
        if key.data is None:
            conn, _ = srv.accept()
            pid, next_id = next_id, next_id + 1
            efds = [os.eventfd(0) for _ in range(nvec)]
            send(conn, 0)               # protocol version
            send(conn, pid)             # your id
            send(conn, -1, shm)         # -1 + the shared-memory fd
            for oid, (_, oefds) in peers.items():
                for e in oefds: send(conn, oid, e)
            for e in efds: send(conn, pid, e)
            for oid, (oc, _) in peers.items():
                for e in efds: send(oc, pid, e)
            peers[pid] = (conn, efds)
            sel.register(conn, selectors.EVENT_READ, pid)
            print(f"peer {pid} connected", flush=True)
        else:
            pid = key.data
            conn = peers[pid][0]
            try:
                alive = conn.recv(64) != b""
            except OSError:
                alive = False
            if not alive:
                sel.unregister(conn); conn.close()
                for e in peers.pop(pid)[1]: os.close(e)
                for oid, (oc, _) in peers.items():
                    try: send(oc, pid)
                    except OSError: pass
                print(f"peer {pid} left", flush=True)
