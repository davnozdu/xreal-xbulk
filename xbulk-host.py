#!/usr/bin/env python3
"""xbulk-host.py - phone side of the xbulk tunnel, for testing from a computer.

Speaks PROTOCOL.md over pyusb and does what the rooted phone's daemon does:
  - streams the glasses open (their 127.0.0.1:8765) go to 127.0.0.1:<media_port> here;
  - connections to 127.0.0.1:<control_port> here go to the glasses' port 8764;
  - CONNECT: the glasses' internet connections leave from here;
  - DNSQ/DNSA: raw DNS queries are answered by 1.1.1.1;
  - UDPOPEN/UDP: datagrams leave from a connected UDP socket per flow.

  xbulk-host.py [media_port=8765] [control_port=18764] [glasses_port=8764]
"""
import socket
import struct
import sys
import threading
import time

import usb.backend.libusb1
import usb.core
import usb.util

T_HELLO, T_OPEN, T_CONNECT = 1, 2, 3
T_OPENED, T_DATA, T_CLOSE, T_CREDIT, T_RESET = 4, 5, 6, 7, 8
T_PAD, T_PING, T_DNSQ, T_DNSA, T_UDPOPEN, T_UDP = 9, 10, 11, 12, 13, 14
HDR = struct.Struct("<BBHI")
WINDOW = 1 << 20
CHUNK = 256 * 1024 - 64
FEATURES = 1 | 2 | 4          # DNS | UDP | internet (CONNECT)

MEDIA_PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
CONTROL_PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 18764
GLASSES_PORT = int(sys.argv[3]) if len(sys.argv) > 3 else 8764


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


be = usb.backend.libusb1.get_backend(find_library=lambda _: "/opt/homebrew/lib/libusb-1.0.dylib")
dev = next((d for p in (0x0436, 0x0438) if (d := usb.core.find(idVendor=0x3318, idProduct=p, backend=be))), None)
if not dev:
    sys.exit("glasses not found")
intf = usb.util.find_descriptor(dev.get_active_configuration(), bInterfaceClass=0xFF,
                                bInterfaceSubClass=0x58, bInterfaceProtocol=0x01)
if intf is None:
    sys.exit("no xbulk interface")
usb.util.claim_interface(dev, intf)
ep_out = usb.util.find_descriptor(intf, custom_match=lambda e: not (e.bEndpointAddress & 0x80))
ep_in = usb.util.find_descriptor(intf, custom_match=lambda e: e.bEndpointAddress & 0x80)

wlock = threading.Lock()
last_tx = [0.0]


def send(frames):
    """frames: list of (type, sid, payload) written as one transfer."""
    buf = bytearray()
    for t, sid, pay in frames:
        buf += HDR.pack(t, 0, sid, len(pay)) + pay
    if len(buf) % 512 == 0:
        buf += HDR.pack(T_PAD, 0, 0, 1) + b"\0"
    with wlock:
        ep_out.write(buf, timeout=0)
        last_tx[0] = time.monotonic()


class Stream:
    def __init__(self, sid, sock, credit):
        self.sid, self.sock = sid, sock
        self.credit = credit
        self.cv = threading.Condition()
        self.dead = False
        threading.Thread(target=self.pump, daemon=True).start()

    def pump(self):  # socket -> DATA
        try:
            while True:
                with self.cv:
                    while self.credit <= 0 and not self.dead:
                        self.cv.wait()
                    if self.dead:
                        return
                    n = min(self.credit, CHUNK)
                data = self.sock.recv(n)
                if not data:
                    send([(T_CLOSE, self.sid, b"")])
                    return
                with self.cv:
                    self.credit -= len(data)
                send([(T_DATA, self.sid, data)])
        except OSError:
            if not self.dead:
                send([(T_RESET, self.sid, b"")])
                self.kill()

    def kill(self):
        with self.cv:
            self.dead = True
            self.cv.notify_all()
        streams.pop(self.sid, None)
        try:
            self.sock.close()
        except OSError:
            pass


streams = {}
udp_flows = {}
peer_window = [256 * 1024]
linked = threading.Event()
next_sid = [0x8001]


def addr_of(pay):
    """CONNECT/UDPOPEN payload: u8 family, u8 0, u16 port (BE), addr."""
    fam, port = pay[0], struct.unpack_from(">H", pay, 2)[0]
    alen = 4 if fam == 4 else 16
    addr = socket.inet_ntop(socket.AF_INET if fam == 4 else socket.AF_INET6, pay[4:4 + alen])
    return fam, port, addr


def do_connect(sid, pay):
    fam, port, addr = addr_of(pay)
    try:
        s = socket.socket(socket.AF_INET if fam == 4 else socket.AF_INET6, socket.SOCK_STREAM)
        s.settimeout(5)
        s.connect((addr, port))
        s.settimeout(None)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    except OSError as e:
        log(f"connect {sid:04x} {addr}:{port}: {e}")
        send([(T_OPENED, sid, struct.pack("<i", e.errno or 111))])
        return
    send([(T_OPENED, sid, struct.pack("<i", 0))])
    log(f"connect {sid:04x} -> {addr}:{port}")
    streams[sid] = Stream(sid, s, peer_window[0])


def dns_query(tag, q):
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.settimeout(2)
        s.sendto(q, ("1.1.1.1", 53))
        a = s.recv(4096)
        s.close()
    except OSError:
        a = b""
    send([(T_DNSA, tag, a)])


def udp_reader(sid, sock):
    try:
        while True:
            data = sock.recv(65535)
            send([(T_UDP, sid, data)])
    except OSError:
        pass


def do_udp_open(sid, pay):
    fam, port, addr = addr_of(pay)
    try:
        s = socket.socket(socket.AF_INET if fam == 4 else socket.AF_INET6, socket.SOCK_DGRAM)
        s.settimeout(1.0)
        s.connect((addr, port))
    except OSError as e:
        send([(T_OPENED, sid, struct.pack("<i", e.errno or 111))])
        return
    udp_flows[sid] = s
    send([(T_OPENED, sid, struct.pack("<i", 0))])
    log(f"udp {sid:04x} -> {addr}:{port}")
    threading.Thread(target=udp_reader, args=(sid, s), daemon=True).start()


def handle(t, sid, pay):
    if t == T_HELLO:
        ver, win = struct.unpack_from("<II", pay)
        peer_window[0] = win
        linked.set()
        log(f"linked: glasses protocol {ver}, window {win // 1024} KB")
        return
    if not linked.is_set():
        return
    s = streams.get(sid)
    if t == T_OPEN:
        (port,) = struct.unpack_from("<H", pay)
        try:
            c = socket.create_connection(("127.0.0.1", MEDIA_PORT), timeout=2)
            c.settimeout(None)
            c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            streams[sid] = Stream(sid, c, peer_window[0])
        except OSError as e:
            log(f"open {sid:04x} -> :{MEDIA_PORT} failed: {e}")
            send([(T_RESET, sid, b"")])
    elif t == T_CONNECT:
        do_connect(sid, pay)
    elif t == T_DNSQ:
        threading.Thread(target=dns_query, args=(sid, pay), daemon=True).start()
    elif t == T_UDPOPEN:
        do_udp_open(sid, pay)
    elif t == T_DATA and s:
        try:
            s.sock.sendall(pay)
            send([(T_CREDIT, sid, struct.pack("<I", len(pay)))])
        except OSError:
            send([(T_RESET, sid, b"")])
            s.kill()
    elif t == T_CLOSE and s:
        try:
            s.sock.shutdown(socket.SHUT_WR)
        except OSError:
            pass
    elif t == T_CREDIT and s:
        with s.cv:
            s.credit += struct.unpack_from("<I", pay)[0]
            s.cv.notify_all()
    elif t == T_RESET:
        if s:
            s.kill()
        u = udp_flows.pop(sid, None)
        if u:
            u.close()
    elif t == T_UDP:
        u = udp_flows.get(sid)
        if u:
            try:
                u.send(pay)
            except OSError:
                pass


def reader():
    buf = bytearray()
    rb = usb.util.create_buffer(256 * 1024)
    while True:
        try:
            n = ep_in.read(rb, timeout=0)
        except usb.core.USBError as e:
            log("usb read:", e)
            time.sleep(0.2)
            continue
        buf += rb[:n]
        off = 0
        while len(buf) - off >= HDR.size:
            t, _, sid, ln = HDR.unpack_from(buf, off)
            if len(buf) - off < HDR.size + ln:
                break
            handle(t, sid, bytes(buf[off + HDR.size: off + HDR.size + ln]))
            off += HDR.size + ln
        del buf[:off]


def control_listener():
    ls = socket.socket()
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", CONTROL_PORT))
    ls.listen(8)
    while True:
        c, _ = ls.accept()
        sid = next_sid[0]
        next_sid[0] = 0x8001 if sid >= 0xffff else sid + 1
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        streams[sid] = Stream.__new__(Stream)
        s = streams[sid]
        s.sid, s.sock, s.credit, s.cv, s.dead = sid, c, peer_window[0], threading.Condition(), False
        send([(T_OPEN, sid, struct.pack("<H", GLASSES_PORT))])
        threading.Thread(target=s.pump, daemon=True).start()


threading.Thread(target=reader, daemon=True).start()
send([(T_HELLO, 0, struct.pack("<III", 1, WINDOW, FEATURES))])
if not linked.wait(3):
    sys.exit("no HELLO from glasses (is xbulkd running in tunnel mode?)")
threading.Thread(target=control_listener, daemon=True).start()
log(f"glasses :8765 -> here :{MEDIA_PORT};  here :{CONTROL_PORT} -> glasses :{GLASSES_PORT}")
while True:
    time.sleep(0.5)
    if time.monotonic() - last_tx[0] >= 1:
        send([(T_PING, 0, b"")])
