# xbulk tunnel protocol, version 1

TCP connections are carried over the raw bulk channel between the phone app
(USB host) and `xbulkd` on the glasses (USB device). Several connections share
the channel; each is a *stream*.

## Framing

Both directions carry a byte stream of frames, little-endian:

    u8  type
    u8  flags      (0)
    u16 sid        stream id
    u32 len        payload length
    u8  payload[len]

A frame may span USB transfers, and one transfer may carry many frames.

**Transfer end rule.** A bulk transfer whose length is a multiple of 512 does
not end the reader's request (no zero-length packet is sent). So every sender
makes each transfer's length *not* a multiple of 512: if it is, append a PAD
frame with a 1-byte payload (9 bytes).

## Frame types

| type | name | payload |
|---|---|---|
| 1 | HELLO | u32 version = 1, u32 window |
| 2 | OPEN | u16 port: connect the new stream `sid` to 127.0.0.1:port on the peer |
| 3 | CONNECT | u8 family (4/6), u8 0, u16 port (network order), address (4/16 bytes): glasses -> phone, open a TCP connection from the phone to that internet address |
| 4 | OPENED | i32 errno (0 = connected): phone's answer to CONNECT |
| 5 | DATA | bytes of stream `sid` |
| 11 | DNSQ | glasses -> phone: raw DNS query; `sid` is a tag |
| 12 | DNSA | phone -> glasses: raw DNS answer for tag `sid` (none on failure) |
| 13 | UDPOPEN | glasses -> phone: like CONNECT, for a UDP flow; answered by OPENED |
| 14 | UDP | one datagram of flow `sid`, either direction; RESET closes a flow |
| 6 | CLOSE | none: the sender will send no more DATA on `sid` (its socket hit EOF) |
| 7 | CREDIT | u32 n: the receiver has written n more bytes of `sid` to its socket |
| 8 | RESET | none: abort `sid` in both directions (connect failed, error) |
| 9 | PAD | ignored |
| 10 | PING | none: keepalive, sent every second while linked |

## Session

1. The phone opens the interface (class 0xff, subclass 0x58, protocol 0x01),
   sends HELLO and drops everything it reads until it receives HELLO.
2. The glasses answer HELLO, reset every stream of an older session and
   create `/tmp/xbulk.app` (the launcher keeps a paused tunnel session alive
   only while it exists).
3. Either side sends PING every second. 3 s without any frame ends the
   session: all streams are reset; the glasses remove `/tmp/xbulk.app`.

## Streams

- Stream ids opened by the glasses are 1..0x7fff; by the phone 0x8001..0xffff.
- The opener may send DATA right after OPEN.
- Flow control: each side may have at most `window` (the peer's HELLO value)
  unacknowledged DATA bytes per stream. The receiver returns CREDIT as it
  writes to its socket, so one stalled consumer never blocks the channel.
- A stream ends when both sides sent CLOSE, or on RESET.

## Ports

- Glasses listen on 127.0.0.1:8765 and open streams to the phone's port 8765
  (the media HTTP server of XREAL Stream).
- The phone opens streams to the glasses' port 8764 (launcher control). The
  glasses accept OPEN only for ports in their allowlist (default 8764).

## Internet for apps on the glasses

`libxtun.so` (LD_PRELOAD, set by the launcher for apps when "Internet via Tunnel"
is on) hands TCP connects to non-local addresses to xbulkd on 127.0.0.1:1081:
a 20-byte request (u8 1, u8 family, u16 port BE, u8 addr[16]), then one byte back:
0 connected, an errno from the phone, or 255 = no tunnel session (the library then
runs the original connect, i.e. the USB network). xbulkd sends CONNECT and waits
for OPENED. DNS and UDP stay on the USB network.
Request version 2 (first byte 2) is sent for non-blocking sockets: xbulkd answers 0
at once, the app's connect returns EINPROGRESS and runs its own timeout; if the
phone cannot connect, xbulkd resets the socket (ECONNRESET).

On a rooted phone `xbulk-phone` (cast-cancel module) is the USB host side and also
serves XREAL Stream: glasses OPEN :8765 goes to the phone's 127.0.0.1:8765, and
127.0.0.1:18764 on the phone is forwarded to the glasses' :8764.

## DNS

HELLO may carry a third u32 of feature bits; bit 0 = the sender answers DNSQ (the
rooted phone's daemon does, with Android's resolver); bit 1 = the sender relays UDP
flows; bit 2 = the sender carries internet for the whole system (CONNECT, DNS and UDP).
xbulkd then creates /tmp/xbulk.inet, and xbulk-tun.sh adds the /1 routes only while it
exists: a peer without bit 2 (and without both bit 0 and bit 1) leaves the USB network
as it is instead of routing everything into a tunnel that cannot answer. Bit 0 also
creates /tmp/xbulk.dns, and libxtun points sockets
that connect to port 53 there while the file exists.

## UDP

HELLO feature bit 1 = the sender relays UDP flows. xbulkd then creates /tmp/xbulk.udp.
libxtun asks for a flow on 127.0.0.1:1081 with request version 3 (same 20 bytes); the
answer is 255 (no) or 3 bytes: status, relay port (big endian). The app's datagrams to
that destination go to 127.0.0.1:<relay port>; xbulkd sends them as UDP frames, the
phone sends them from a socket connected to the destination and returns the replies.
A flow is keyed by the app socket's local port and the destination, and is closed after
2 minutes without traffic on the glasses (3 on the phone).

## HELLO from the phone: LAN

After the feature bits the phone may add u32 IPv4 (network order) and u32 prefix length
of its Wi-Fi/Ethernet network. xbulkd writes it to `/tmp/xbulk.lan` ("192.168.0.143/24")
while the session lasts; the file manager scans that network for NFS/SMB servers.

## SOCKS5 on the glasses

xbulkd listens on 127.0.0.1:1080 (`-S`, 0 = off): SOCKS5 without authentication, CONNECT
and UDP ASSOCIATE for IPv4/IPv6 addresses (no names). UDP ASSOCIATE answers with a relay
socket on 127.0.0.1; every datagram carries the usual SOCKS5 UDP header (RSV, FRAG=0, ATYP,
address, port), each destination becomes a stream (T_UDPOPEN/T_UDP) and the first datagram
of a flow waits for OPENED instead of being lost. It is the same CONNECT/OPENED as a
libxtun request. `xbulk-tun.sh` puts hev-socks5-tunnel on `xtun0` in front of it (only while
`/tmp/xbulk.inet` exists), so the kernel (NFS/SMB mounts) and static programs reach the
network through the tunnel.
