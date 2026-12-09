#!/usr/bin/env python3
"""
SM-G9209 (Exynos 7420 + MDM9635) Native Mainline Linux VoLTE & SMS-over-IMS Daemon

Features:
  - Simultaneous 4G LTE Data (rmnet_data0, mux_id=1) + VoLTE/IMS IPv6 (rmnet_ims0, mux_id=2) via QMAP v1
  - QMI Proxy client (/dev/wwan0qmi0): automatic LTE attach, IMS P-CSCF PCO discovery,
    USIM EF_IMSI / EF_SMSP read, and USIM 3GPP AKA authentication (QMI UIM 0x0034 + AUTS resync)
  - Pure-Python RFC 3329 / RFC 4303 IPsec-3GPP Transport-Mode ESP (ealg=null, hmac-sha-1-96 / hmac-md5-96)
    over Linux AF_INET6 SOCK_RAW IPPROTO_ESP (50) — zero kernel XFRM dependency
  - Bidirectional VoLTE Voice Calls (outgoing + incoming, 100rel PRACK, reversed Record-Route ACK, DTMF)
    with live GStreamer RTP <-> PipeWire (WM1840 Speaker/Earpiece + DMIC Main Mic) AMR-WB / AMR-NB bridge
  - Bidirectional SMS-over-IMS (3GPP TS 24.341 + TS 23.040): GSM-7 & UCS-2 (Chinese),
    UDH multipart SMS reassembly, proper In-Reply-To RP-ACK, persistent JSONL inbox + desktop notifications
  - Unix socket JSON RPC at /run/g9209-volte.sock (controlled via g9209-volte-ctl)
"""

import base64
import hashlib
import hmac
import json
import logging
import os
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import uuid

import gi
gi.require_version("Gst", "1.0")
gi.require_version("Gio", "2.0")
from gi.repository import Gio, Gst

from g9209_mm1 import MM1Bridge, MM_CALL_REASON_REFUSED_OR_BUSY

Gst.init(None)

LOG = logging.getLogger("g9209-volte")
logging.basicConfig(
    level=logging.INFO,
    format="[%(asctime)s] %(levelname)s: %(message)s",
    datefmt="%H:%M:%S",
)

CTRL_SOCK_PATH = "/run/g9209-volte.sock"
SMS_LOG_PATH = "/var/log/g9209-sms.jsonl"
QMI_DEV = "/dev/wwan0qmi0"
DATA_IFACE = "mhi_hwip0"
RMNET_DATA = "rmnet_data0"
RMNET_IMS = "rmnet_ims0"
MUX_DATA = 1
MUX_IMS = 2
PCIE_EP_TYPE = 3
PCIE_IFACE_ID = 4

# =============================================================================
# 1. QMI Proxy Client (over abstract Unix socket \0qmi-proxy)
# =============================================================================

class QmiProxy:
    def __init__(self, dev=QMI_DEV):
        self.dev = dev
        self.sock = None
        self.txid = 1
        self.ctl_txid = 1
        self.cids = {}
        self.lock = threading.Lock()

    def connect(self):
        self.close()
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(10.0)
        try:
            s.connect("\x00qmi-proxy")
        except (ConnectionRefusedError, FileNotFoundError):
            LOG.info("Starting /usr/libexec/qmi-proxy...")
            subprocess.Popen(
                ["/usr/libexec/qmi-proxy"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
            for _ in range(20):
                time.sleep(0.15)
                try:
                    s.connect("\x00qmi-proxy")
                    break
                except OSError:
                    pass
            else:
                raise
        self.sock = s
        dev_b = self.dev.encode()
        r = self._send_ctl(0xFF00, struct.pack("<BH", 0x01, len(dev_b)) + dev_b)
        if r.get(0x02, b"\x01\x00")[:2] != b"\x00\x00":
            raise RuntimeError(f"qmi-proxy open failed: {r}")

    def close(self):
        if self.sock:
            try:
                for svc, cid in list(self.cids.values()):
                    try:
                        self._send_ctl(0x0023, struct.pack("<BHBB", 0x01, 2, svc, cid))
                    except Exception:
                        pass
            finally:
                try:
                    self.sock.close()
                except Exception:
                    pass
                self.sock = None
                self.cids.clear()

    def _recv_qmux(self):
        hdr = b""
        while len(hdr) < 3:
            chunk = self.sock.recv(3 - len(hdr))
            if not chunk:
                raise ConnectionError("qmi-proxy EOF")
            hdr += chunk
        _, length = struct.unpack("<BH", hdr)
        body = b""
        while len(body) < length - 2:
            chunk = self.sock.recv(length - 2 - len(body))
            if not chunk:
                raise ConnectionError("qmi-proxy EOF")
            body += chunk
        return hdr + body

    def _send_ctl(self, msgid, tlvs):
        tid = self.ctl_txid
        self.ctl_txid = (self.ctl_txid % 250) + 1
        sdu = struct.pack("<BBHH", 0x00, tid, msgid, len(tlvs)) + tlvs
        qmux = struct.pack("<BHBBB", 0x01, 5 + len(sdu), 0x00, 0x00, 0x00)
        self.sock.sendall(qmux + sdu)
        deadline = time.time() + 10.0
        while time.time() < deadline:
            pkt = self._recv_qmux()
            if pkt[4] == 0x00:
                _, r_txid, r_mid, _ = struct.unpack_from("<BBHH", pkt, 6)
                if r_txid == tid and r_mid == msgid:
                    return self._parse_tlvs(pkt, 12)
        raise TimeoutError(f"QMI CTL 0x{msgid:04x} timeout")

    @staticmethod
    def _parse_tlvs(pkt, pos):
        out = {}
        while pos + 3 <= len(pkt):
            t, l = struct.unpack_from("<BH", pkt, pos)
            out[t] = pkt[pos + 3 : pos + 3 + l]
            pos += 3 + l
        return out

    def alloc_cid(self, svc, key=None):
        with self.lock:
            r = self._send_ctl(0x0022, struct.pack("<BHB", 0x01, 1, svc))
            if 0x01 not in r:
                raise RuntimeError(f"QMI alloc CID svc 0x{svc:02x} failed: {r}")
            cid = r[0x01][1]
            self.cids[key or svc] = (svc, cid)
            return cid

    def release_cid(self, svc, cid, key=None):
        with self.lock:
            try:
                self._send_ctl(0x0023, struct.pack("<BHBB", 0x01, 2, svc, cid))
            except Exception:
                pass
            self.cids.pop(key or svc, None)

    def req(self, svc, cid, msgid, tlvs=b"", timeout=10.0):
        with self.lock:
            tid = self.txid
            self.txid = (self.txid % 65000) + 1
            sdu = struct.pack("<BHHH", 0x00, tid, msgid, len(tlvs)) + tlvs
            qmux = struct.pack("<BHBBB", 0x01, 5 + len(sdu), 0x00, svc, cid)
            self.sock.settimeout(timeout)
            self.sock.sendall(qmux + sdu)
            deadline = time.time() + timeout
            while time.time() < deadline:
                pkt = self._recv_qmux()
                if pkt[4] == svc and pkt[5] == cid:
                    r_flags, r_txid, r_mid, _ = struct.unpack_from("<BHHH", pkt, 6)
                    if (r_flags & 0x02) and r_txid == tid and r_mid == msgid:
                        return self._parse_tlvs(pkt, 13)
            raise TimeoutError(f"QMI svc=0x{svc:02x} msg=0x{msgid:04x} timeout")

# =============================================================================
# 2. 3GPP SMS PDU Encoder/Decoder (GSM-7 & UCS-2 + UDH Multipart)
# =============================================================================

GSM7_BASIC = (
    "@£$¥èéùìòÇ\nØø\rÅåΔ_ΦΓΛΩΠΨΣΘΞ\x1bÆæßÉ !\"#¤%&'()*+,-./0123456789:;<=>?"
    "¡ABCDEFGHIJKLMNOPQRSTUVWXYZÄÖÑÜ§¿abcdefghijklmnopqrstuvwxyzäöñüà"
)

def bcd_decode(b):
    out = []
    for x in b:
        lo, hi = x & 0x0F, (x >> 4) & 0x0F
        if lo < 10:
            out.append(str(lo))
        if hi < 10:
            out.append(str(hi))
    return "".join(out)

def bcd_encode(digits):
    if len(digits) % 2:
        digits += "F"
    out = bytearray()
    for i in range(0, len(digits), 2):
        out.append((int(digits[i + 1], 16) << 4) | int(digits[i], 16))
    return bytes(out)

def decode_gsm7(data, n_septets, skip_septets=0):
    bits = 0
    nbits = 0
    septets = []
    for byte in data:
        bits |= byte << nbits
        nbits += 8
        while nbits >= 7 and len(septets) < n_septets:
            septets.append(bits & 0x7F)
            bits >>= 7
            nbits -= 7
    septets = septets[skip_septets:]
    chars = []
    for s in septets:
        chars.append(GSM7_BASIC[s] if s < len(GSM7_BASIC) else "?")
    return "".join(chars)

def encode_gsm7(text):
    septets = []
    for ch in text:
        idx = GSM7_BASIC.find(ch)
        if idx < 0:
            return None
        septets.append(idx)
    out = bytearray()
    for i, s in enumerate(septets):
        shift = i % 8
        if shift == 0:
            out.append(s)
        else:
            out[-1] |= (s << (8 - shift)) & 0xFF
            if shift < 7:
                out.append(s >> shift)
    return len(septets), bytes(out)

def build_rp_sms_submit_pdus(smsc, dest, text, mr_base=1):
    """Build one or more 3GPP TS 24.011 RP-DATA MO payloads (GSM-7 or UCS-2)."""
    if dest.startswith("+"):
        da_ton, da_num = 0x91, dest[1:]
    else:
        da_ton, da_num = 0x81, dest
    da_bcd = bcd_encode(da_num)
    sc_num = smsc.lstrip("+")
    sc_bcd = bytes([0x91]) + bcd_encode(sc_num)

    # Check if pure ASCII/GSM-7 fits in single SMS
    g7 = encode_gsm7(text) if len(text) <= 160 else None
    pdus = []
    if g7 is not None:
        udl, ud = g7
        mr = mr_base & 0xFF
        tpdu = bytes([0x11, mr, len(da_num), da_ton]) + da_bcd + bytes([0x00, 0x00, 0xA7, udl]) + ud
        rp = bytes([0x00, mr, 0x00, len(sc_bcd)]) + sc_bcd + bytes([len(tpdu)]) + tpdu
        pdus.append((mr, rp))
    else:
        # UCS-2 (UTF-16BE), split into 67-char chunks with UDH if > 70 chars
        if len(text) <= 70:
            u16 = text.encode("utf-16-be")
            mr = mr_base & 0xFF
            tpdu = bytes([0x11, mr, len(da_num), da_ton]) + da_bcd + bytes([0x00, 0x08, 0xA7, len(u16)]) + u16
            rp = bytes([0x00, mr, 0x00, len(sc_bcd)]) + sc_bcd + bytes([len(tpdu)]) + tpdu
            pdus.append((mr, rp))
        else:
            chunks = [text[i : i + 67] for i in range(0, len(text), 67)]
            ref = int(time.time()) & 0xFF
            total = len(chunks)
            for idx, ch in enumerate(chunks, 1):
                mr = (mr_base + idx - 1) & 0xFF
                udh = bytes([0x05, 0x00, 0x03, ref, total, idx])
                u16 = ch.encode("utf-16-be")
                ud = udh + u16
                # 0x51 = SMS-SUBMIT + VPF=relative + UDHI=1
                tpdu = bytes([0x51, mr, len(da_num), da_ton]) + da_bcd + bytes([0x00, 0x08, 0xA7, len(ud)]) + ud
                rp = bytes([0x00, mr, 0x00, len(sc_bcd)]) + sc_bcd + bytes([len(tpdu)]) + tpdu
                pdus.append((mr, rp))
    return pdus

def parse_rp_data_mt(body):
    """Parse 3GPP TS 24.011 RP-DATA (MT, type=0x01) or RP-ACK (type=0x03)."""
    if len(body) < 2:
        return None
    rp_type = body[0]
    rp_mr = body[1]
    if rp_type == 0x03:
        return {"type": "rp_ack", "mr": rp_mr}
    if rp_type == 0x05:
        return {"type": "rp_error", "mr": rp_mr, "raw": body.hex()}
    if rp_type != 0x01:
        return {"type": f"rp_0x{rp_type:02x}", "mr": rp_mr, "raw": body.hex()}
    if len(body) < 6:
        return None

    p = 2
    oa_len = body[p]; p += 1 + oa_len
    da_len = body[p]; p += 1 + da_len
    if p >= len(body):
        return {"type": "rp_data_empty", "mr": rp_mr}
    ud_len = body[p]; p += 1
    tpdu = body[p : p + ud_len]
    if len(tpdu) < 10:
        return {"type": "tpdu_short", "mr": rp_mr, "raw": tpdu.hex()}

    fo = tpdu[0]
    udhi = bool(fo & 0x40)
    oa_digits_len = tpdu[1]
    oa_ton = tpdu[2]
    oa_bytes = (oa_digits_len + 1) // 2
    oa_raw = tpdu[3 : 3 + oa_bytes]
    if (oa_ton & 0x70) == 0x50:
        sender = decode_gsm7(oa_raw, (oa_bytes * 8) // 7)
    else:
        sender = ("+" if (oa_ton & 0x70) == 0x10 else "") + bcd_decode(oa_raw)[:oa_digits_len]
    q = 3 + oa_bytes
    pid = tpdu[q]; dcs = tpdu[q + 1]
    scts = tpdu[q + 2 : q + 9]
    tp_udl = tpdu[q + 9]
    tp_ud = tpdu[q + 10 :]

    concat = None
    udh_bytes = 0
    if udhi and len(tp_ud) >= 1:
        udhl = tp_ud[0]
        udh_bytes = 1 + udhl
        udh_data = tp_ud[1 : 1 + udhl]
        u = 0
        while u + 2 <= len(udh_data):
            iei, iel = udh_data[u], udh_data[u + 1]
            iev = udh_data[u + 2 : u + 2 + iel]
            if iei == 0x00 and iel == 3:
                concat = (iev[0], iev[1], iev[2])  # (ref, total, seq)
            elif iei == 0x08 and iel == 4:
                concat = ((iev[0] << 8) | iev[1], iev[2], iev[3])
            u += 2 + iel

    coding = (dcs >> 2) & 0x03 if (dcs & 0xC0) == 0 else 0
    if coding == 2:  # UCS-2
        text = tp_ud[udh_bytes:].decode("utf-16-be", errors="replace")
    elif coding == 1:  # 8-bit binary
        text = tp_ud[udh_bytes:].decode("utf-8", errors="replace")
    else:  # GSM-7
        skip_sep = (udh_bytes * 8 + 6) // 7 if udh_bytes else 0
        text = decode_gsm7(tp_ud, tp_udl, skip_septets=skip_sep)

    return {
        "type": "sms_deliver",
        "mr": rp_mr,
        "sender": sender,
        "text": text,
        "concat": concat,
        "dcs": dcs,
    }

# =============================================================================
# 3. IPsec-3GPP Transport-Mode ESP (RFC 4303 / RFC 2404)
# =============================================================================

def ipv6_udp_packet(src_ip6, dst_ip6, sport, dport, payload):
    udp_len = 8 + len(payload)
    udp_hdr = struct.pack("!HHHH", sport, dport, udp_len, 0)
    pseudo = (
        socket.inet_pton(socket.AF_INET6, src_ip6)
        + socket.inet_pton(socket.AF_INET6, dst_ip6)
        + struct.pack("!I3xB", udp_len, 17)
    )
    buf = pseudo + udp_hdr + payload
    if len(buf) % 2:
        buf += b"\x00"
    s = sum(struct.unpack(f"!{len(buf)//2}H", buf))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    csum = (~s) & 0xFFFF
    if csum == 0:
        csum = 0xFFFF
    return struct.pack("!HHHH", sport, dport, udp_len, csum) + payload

def esp_wrap(spi, seq, inner_udp, ik16, alg="hmac-sha-1-96"):
    rem = (len(inner_udp) + 2) % 4
    pad_len = (4 - rem) % 4
    pad = bytes(range(1, pad_len + 1))
    pre = struct.pack("!II", spi, seq) + inner_udp + pad + struct.pack("!BB", pad_len, 17)
    if "md5" in alg:
        icv = hmac.new(ik16, pre, hashlib.md5).digest()[:12]
    else:
        icv = hmac.new(ik16 + b"\x00\x00\x00\x00", pre, hashlib.sha1).digest()[:12]
    return pre + icv

def esp_unwrap(pkt, ik16, alg="hmac-sha-1-96"):
    if len(pkt) < 24:
        return None
    spi, seq = struct.unpack_from("!II", pkt, 0)
    pre, icv = pkt[:-12], pkt[-12:]
    if "md5" in alg:
        exp = hmac.new(ik16, pre, hashlib.md5).digest()[:12]
    else:
        exp = hmac.new(ik16 + b"\x00\x00\x00\x00", pre, hashlib.sha1).digest()[:12]
    if icv != exp:
        return None
    pad_len, nh = pre[-2], pre[-1]
    end = len(pre) - 2 - pad_len
    if end < 8:
        return None
    inner = pre[8:end]
    if nh == 17 and len(inner) >= 8:
        sp, dp, ulen, _ = struct.unpack_from("!HHHH", inner, 0)
        return (spi, seq, sp, dp, inner[8:ulen])
    return None

# =============================================================================
# 4. GStreamer Bidirectional RTP <-> PipeWire Voice Bridge (AMR-WB / AMR / G.711)
#    Includes bit-exact RFC 4867 Bandwidth-Efficient (oa=0) <-> Octet-Aligned (oa=1)
# =============================================================================

AMR_WB_BITS = {0: 132, 1: 177, 2: 253, 3: 285, 4: 317, 5: 365, 6: 397, 7: 461, 8: 477, 9: 40, 14: 0, 15: 0}
AMR_NB_BITS = {0: 95, 1: 103, 2: 118, 3: 134, 4: 148, 5: 159, 6: 204, 7: 244, 8: 39, 15: 0}

def _rtp_hdr_len(pkt):
    if len(pkt) < 12:
        return None
    off = 12 + 4 * (pkt[0] & 0x0F)
    if pkt[0] & 0x10:
        if len(pkt) < off + 4:
            return None
        off += 4 + 4 * ((pkt[off + 2] << 8) | pkt[off + 3])
    return off if off <= len(pkt) else None

def amr_rtp_oa_to_be(pkt, is_wb):
    """Convert RFC 4867 Octet-Aligned (oa=1) AMR/AMR-WB RTP packet -> Bandwidth-Efficient (oa=0)."""
    off = _rtp_hdr_len(pkt)
    if off is None or off + 2 > len(pkt):
        return pkt
    pay = pkt[off:]
    btab = AMR_WB_BITS if is_wb else AMR_NB_BITS
    cmr = (pay[0] >> 4) & 0x0F
    tocs = []
    pos = 1
    while pos < len(pay):
        b = pay[pos]; pos += 1
        f = (b >> 7) & 1
        ft = (b >> 3) & 0x0F
        q = (b >> 2) & 1
        tocs.append((f, ft, q))
        if f == 0:
            break
    acc = cmr
    nbits = 4
    for f, ft, q in tocs:
        acc = (acc << 6) | (f << 5) | (ft << 1) | q
        nbits += 6
    for _, ft, _ in tocs:
        k = btab.get(ft, 0)
        if k == 0:
            continue
        nbytes = (k + 7) // 8
        if pos + nbytes > len(pay):
            return pkt
        chunk = int.from_bytes(pay[pos : pos + nbytes], "big") >> (nbytes * 8 - k)
        pos += nbytes
        acc = (acc << k) | chunk
        nbits += k
    pad = (8 - (nbits % 8)) % 8
    acc <<= pad
    return pkt[:off] + acc.to_bytes((nbits + pad) // 8, "big")

def amr_rtp_be_to_oa(pkt, is_wb):
    """Convert RFC 4867 Bandwidth-Efficient (oa=0) AMR/AMR-WB RTP packet -> Octet-Aligned (oa=1)."""
    off = _rtp_hdr_len(pkt)
    if off is None or off + 2 > len(pkt):
        return pkt
    pay = pkt[off:]
    btab = AMR_WB_BITS if is_wb else AMR_NB_BITS
    total_bits = len(pay) * 8
    val = int.from_bytes(pay, "big")
    bitpos = 0
    def take(n):
        nonlocal bitpos
        if bitpos + n > total_bits:
            return None
        shift = total_bits - bitpos - n
        bitpos += n
        return (val >> shift) & ((1 << n) - 1)
    cmr = take(4)
    if cmr is None:
        return pkt
    tocs = []
    while True:
        hdr6 = take(6)
        if hdr6 is None:
            return pkt
        f = (hdr6 >> 5) & 1
        ft = (hdr6 >> 1) & 0x0F
        q = hdr6 & 1
        tocs.append((f, ft, q))
        if f == 0:
            break
    out = bytearray([cmr << 4])
    for f, ft, q in tocs:
        out.append((f << 7) | (ft << 3) | (q << 2))
    for _, ft, _ in tocs:
        k = btab.get(ft, 0)
        if k == 0:
            continue
        bits = take(k)
        if bits is None:
            return pkt
        nbytes = (k + 7) // 8
        out.extend((bits << (nbytes * 8 - k)).to_bytes(nbytes, "big"))
    return pkt[:off] + bytes(out)

class GstVoiceBridge:
    def __init__(self):
        self.rx_pipe = None
        self.tx_pipe = None
        self.gsock = None
        self.relay_stop = None
        self.relay_thread = None
        self.relay_socks = []
        self.lock = threading.Lock()
        self.active_info = None

    def start(self, local_ip6, local_port, remote_ip6, remote_port, codec="AMR", pt=96, octet_align=1):
        with self.lock:
            self._stop_locked()
            os.environ["XDG_RUNTIME_DIR"] = "/run/user/0"
            cname = codec.upper()
            is_wb = cname == "AMR-WB"
            is_amr = cname in ("AMR-WB", "AMR")
            need_be_relay = is_amr and (octet_align == 0)

            if cname == "PCMA":
                rate = 8000
                rx_caps = f"application/x-rtp,media=(string)audio,clock-rate=(int)8000,encoding-name=(string)PCMA,payload=(int){pt}"
                rx_chain = "rtppcmadepay ! alawdec"
                tx_chain = f"alawenc ! rtppcmapay pt={pt}"
            elif cname == "PCMU":
                rate = 8000
                rx_caps = f"application/x-rtp,media=(string)audio,clock-rate=(int)8000,encoding-name=(string)PCMU,payload=(int){pt}"
                rx_chain = "rtppcmudepay ! mulawdec"
                tx_chain = f"mulawenc ! rtppcmupay pt={pt}"
            else:
                rate = 16000 if is_wb else 8000
                dec_elem = "amrwbdec" if is_wb else "amrnbdec"
                enc_elem = "voamrwbenc" if is_wb else "amrnbenc"
                enc_props = "band-mode=8" if is_wb else "band-mode=7"
                # GStreamer rtpamrdepay/rtpamrpay always speak octet-align=(string)1;
                # if carrier negotiated oa=0, our RFC 4867 relay translates transparently!
                rx_caps = (
                    f"application/x-rtp,media=(string)audio,clock-rate=(int){rate},"
                    f"encoding-name=(string){cname},payload=(int){pt},octet-align=(string)1"
                )
                rx_chain = f"rtpamrdepay ! {dec_elem}"
                tx_chain = f"{enc_elem} {enc_props} ! rtpamrpay pt={pt}"

            if need_be_relay:
                # Localhost IPv6 relay: net_sock(local_ip6:local_port, oa=0) <-> gst_sock(::1:port+4, oa=1)
                relay_port = local_port + 2
                gst_port = local_port + 4
                net_sock = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
                net_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                net_sock.bind((local_ip6, local_port))
                net_sock.setblocking(False)
                rel_sock = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
                rel_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                rel_sock.bind(("::1", relay_port))
                rel_sock.setblocking(False)
                self.relay_socks = [net_sock, rel_sock]
                self.relay_stop = threading.Event()

                gsock = Gio.Socket.new(Gio.SocketFamily.IPV6, Gio.SocketType.DATAGRAM, Gio.SocketProtocol.UDP)
                gsock.bind(Gio.InetSocketAddress.new(Gio.InetAddress.new_from_string("::1"), gst_port), True)
                self.gsock = gsock
                gst_dst_host, gst_dst_port = "::1", relay_port
            else:
                gsock = Gio.Socket.new(Gio.SocketFamily.IPV6, Gio.SocketType.DATAGRAM, Gio.SocketProtocol.UDP)
                gsock.bind(Gio.InetSocketAddress.new(Gio.InetAddress.new_from_string(local_ip6), local_port), True)
                self.gsock = gsock
                gst_dst_host, gst_dst_port = remote_ip6, remote_port

            rx_desc = (
                f'udpsrc name=rtprx close-socket=false caps="{rx_caps}" '
                f"! rtpjitterbuffer latency=60 drop-on-latency=true "
                f"! {rx_chain} ! audioconvert ! audioresample "
                f"! pipewiresink sync=false"
            )
            tx_desc = (
                f"pulsesrc ! audioconvert ! audioresample "
                f"! audio/x-raw,rate={rate},channels=1,format=S16LE "
                f"! {tx_chain} "
                f'! udpsink name=rtptx close-socket=false host="{gst_dst_host}" port={gst_dst_port} '
                f"sync=false async=false"
            )

            LOG.info("Starting GStreamer VoLTE audio (%s PT=%d oa=%d%s) [%s]:%d <-> [%s]:%d",
                     cname, pt, octet_align, " via RFC4867-relay" if need_be_relay else "",
                     local_ip6, local_port, remote_ip6, remote_port)
            try:
                self.rx_pipe = Gst.parse_launch(rx_desc)
                self.tx_pipe = Gst.parse_launch(tx_desc)
                rtprx = self.rx_pipe.get_by_name("rtprx")
                rtptx = self.tx_pipe.get_by_name("rtptx")
                rtprx.set_property("socket", gsock)
                rtptx.set_property("socket", gsock)
                stats = {"rx_pkts": 0, "rx_bytes": 0, "tx_pkts": 0, "tx_bytes": 0}
                def _on_rx(_pad, info):
                    b = info.get_buffer()
                    stats["rx_pkts"] += 1
                    if b:
                        stats["rx_bytes"] += b.get_size()
                    return Gst.PadProbeReturn.OK
                def _on_tx(_pad, info):
                    b = info.get_buffer()
                    stats["tx_pkts"] += 1
                    if b:
                        stats["tx_bytes"] += b.get_size()
                    return Gst.PadProbeReturn.OK
                rtprx.get_static_pad("src").add_probe(Gst.PadProbeType.BUFFER, _on_rx)
                rtptx.get_static_pad("sink").add_probe(Gst.PadProbeType.BUFFER, _on_tx)

                if need_be_relay:
                    stop_ev = self.relay_stop
                    def _relay_loop():
                        while not stop_ev.is_set():
                            try:
                                rdy, _, _ = select.select([net_sock, rel_sock], [], [], 0.2)
                            except Exception:
                                break
                            if net_sock in rdy:
                                try:
                                    pkt, _ = net_sock.recvfrom(2048)
                                    if len(pkt) >= 12 and (pkt[1] & 0x7F) == pt:
                                        pkt = amr_rtp_be_to_oa(pkt, is_wb)
                                    rel_sock.sendto(pkt, ("::1", gst_port))
                                except Exception:
                                    pass
                            if rel_sock in rdy:
                                try:
                                    pkt, _ = rel_sock.recvfrom(2048)
                                    if len(pkt) >= 12 and (pkt[1] & 0x7F) == pt:
                                        pkt = amr_rtp_oa_to_be(pkt, is_wb)
                                    net_sock.sendto(pkt, (remote_ip6, remote_port))
                                except Exception:
                                    pass
                    self.relay_thread = threading.Thread(target=_relay_loop, daemon=True)
                    self.relay_thread.start()

                r1 = self.rx_pipe.set_state(Gst.State.PLAYING)
                r2 = self.tx_pipe.set_state(Gst.State.PLAYING)
                LOG.info("GStreamer pipelines state change: rx=%s tx=%s", r1.value_nick, r2.value_nick)
                self.active_info = {
                    "codec": cname, "pt": pt, "oa": octet_align, "rate": rate,
                    "local": f"[{local_ip6}]:{local_port}",
                    "remote": f"[{remote_ip6}]:{remote_port}",
                    "stats": stats,
                }
            except Exception as e:
                LOG.error("GStreamer start failed: %s", e)
                self._stop_locked()

    def _drain_bus(self):
        for tag, p in (("rx", self.rx_pipe), ("tx", self.tx_pipe)):
            if not p:
                continue
            bus = p.get_bus()
            while bus:
                msg = bus.pop_filtered(Gst.MessageType.ERROR | Gst.MessageType.WARNING | Gst.MessageType.EOS)
                if not msg:
                    break
                if msg.type == Gst.MessageType.ERROR:
                    err, dbg = msg.parse_error()
                    LOG.error("GStreamer %s ERROR: %s (%s)", tag, err, dbg)
                elif msg.type == Gst.MessageType.WARNING:
                    err, dbg = msg.parse_warning()
                    LOG.warning("GStreamer %s WARN: %s (%s)", tag, err, dbg)
                elif msg.type == Gst.MessageType.EOS:
                    LOG.info("GStreamer %s EOS", tag)

    def _stop_locked(self):
        self._drain_bus()
        if self.active_info and "stats" in self.active_info:
            LOG.info("GStreamer VoLTE RTP summary: %s", self.active_info["stats"])
        if self.relay_stop:
            self.relay_stop.set()
        if self.relay_thread and self.relay_thread.is_alive():
            self.relay_thread.join(timeout=0.6)
        for s in self.relay_socks:
            try:
                s.close()
            except Exception:
                pass
        self.relay_socks = []
        self.relay_stop = None
        self.relay_thread = None
        for p in (self.tx_pipe, self.rx_pipe):
            if p:
                try:
                    p.set_state(Gst.State.NULL)
                except Exception:
                    pass
        if self.gsock:
            try:
                self.gsock.close()
            except Exception:
                pass
        self.tx_pipe = None
        self.rx_pipe = None
        self.gsock = None
        self.active_info = None

    def stop(self):
        with self.lock:
            self._stop_locked()

# =============================================================================
# 5. Main VoLTE & SMS-over-IMS Daemon
# =============================================================================

def parse_hdr(msg, name):
    m = re.search(rf"^{name}:\s*(.+)$", msg, re.I | re.M)
    return m.group(1).strip() if m else ""

def parse_all_hdrs(msg, name):
    return [m.group(1).strip() for m in re.finditer(rf"^{name}:\s*(.+)$", msg, re.I | re.M)]

def parse_kv(hdr):
    return {
        m.group(1).lower(): m.group(2).strip('"')
        for m in re.finditer(r'([a-zA-Z0-9_-]+)=("[^"]*"|[^,;\s]+)', hdr)
    }

def split_route_list(rr_lines):
    uris = []
    for line in rr_lines:
        # Split comma-separated <sip:...> entries safely
        for m in re.finditer(r"<[^>]+>", line):
            uris.append(m.group(0))
    return uris

def parse_remote_sdp(msg):
    """Extract (remote_ip6, remote_port, codec_name, pt, octet_align) from SIP SDP."""
    m_all = re.search(r"m=audio\s+(\d+)\s+RTP/AVPF?\s+([^\r\n]+)", msg)
    if not m_all:
        return None
    rport = int(m_all.group(1))
    pts = [int(x) for x in m_all.group(2).split() if x.isdigit()]
    # Prefer media-level c=IN IP6 inside the m=audio section over session-level c=
    audio_sec = msg[m_all.start():]
    next_m = re.search(r"\r?\nm=", audio_sec[1:])
    if next_m:
        audio_sec = audio_sec[:1 + next_m.start()]
    cm = re.search(r"c=IN IP6 ([^\r\n]+)", audio_sec) or re.search(r"c=IN IP6 ([^\r\n]+)", msg)
    if not cm:
        return None
    rip = cm.group(1).strip().split()[0]
    rtpmap = {}
    for m in re.finditer(r"a=rtpmap:(\d+)\s+([A-Za-z0-9_-]+)/(\d+)", audio_sec, re.I):
        rtpmap[int(m.group(1))] = (m.group(2).upper(), int(m.group(3)))
    fmtp = {}
    for m in re.finditer(r"a=fmtp:(\d+)\s+([^\r\n]+)", audio_sec, re.I):
        fmtp[int(m.group(1))] = m.group(2).lower()
    # Priority: AMR-WB (oa=1 > oa=0) > AMR (oa=1 > oa=0) > PCMA (8) > PCMU (0)
    cands = []
    for idx, pt in enumerate(pts):
        name, _ = rtpmap.get(pt, ("PCMA", 8000) if pt == 8 else ("PCMU", 8000) if pt == 0 else ("", 0))
        if name == "AMR-WB":
            oa = 1 if "octet-align=1" in fmtp.get(pt, "") else 0
            cands.append((4 if oa else 3, -idx, name, pt, oa))
        elif name == "AMR":
            oa = 1 if "octet-align=1" in fmtp.get(pt, "") else 0
            cands.append((2 if oa else 1, -idx, name, pt, oa))
        elif name in ("PCMA", "PCMU"):
            cands.append((0, -idx, name, pt, 1))
    if cands:
        cands.sort(reverse=True)
        _, _, name, pt, oa = cands[0]
        return (rip, rport, name, pt, oa)
    return (rip, rport, "AMR", pts[0] if pts else 96, 1)


def summarize_sdp(sdp_text):
    """Short one-line summary of SDP for diagnostic logging."""
    if "v=0" not in sdp_text:
        return ""
    lines = []
    for ln in sdp_text.splitlines():
        s = ln.strip()
        if s.startswith(("c=", "m=", "a=rtpmap:", "a=fmtp:", "a=curr:", "a=des:", "a=conf:", "a=send", "a=recv", "a=inactive")):
            lines.append(s)
    return " | ".join(lines[:12])

class VolteDaemon:
    def __init__(self):
        self.running = True
        self.qmi = QmiProxy(QMI_DEV)
        self.wda_cid = None
        self.wds_data_cid = None
        self.wds_ims_cid = None
        self.uim_cid = None
        self.nas_cid = None
        self.data_hdl = None
        self.ims_hdl = None

        self.imsi = ""
        self.smsc = "+316540942002"
        self.domain = "ims.mnc011.mcc460.3gppnetwork.org"
        self.pani = "3GPP-E-UTRAN-FDD; utran-cell-id-3gpp=46011ca040c9e95f9"

        self.ctnet_ip4 = None
        self.ue_ip6 = None
        self.ue_pfx = 64
        self.pcscf = None
        self.pcscf_list = []

        self.registered = False
        self.my_uri = ""
        self.service_route = ""
        self.reg_expires = 3600
        self.reg_at = 0.0
        self.reg_call_id = ""
        self.reg_tag = ""
        self.reg_cseq = 0
        self.sec_cli = ""
        self.sec_srv_raw = ""
        self.ik = None
        self.alg = "hmac-sha-1-96"
        self.spi_c_ue = 0x10003001
        self.spi_s_ue = 0x10003002
        self.port_c_ue = 5062
        self.port_s_ue = 5064
        self.spi_c_srv = 0
        self.spi_s_srv = 0
        self.port_c_srv = 0
        self.port_s_srv = 0
        self.esp_seq = 0
        self.esp_sock = None
        self.esp_lock = threading.Lock()

        # Active voice call state
        self.call = None
        self.call_lock = threading.Lock()
        self.voice = GstVoiceBridge()
        self.rtp_port = 50004

        # SMS tracking
        self.sms_mr = 1
        self.sms_pending = {}      # call_id -> threading.Event + result
        self.sms_multipart = {}    # (sender, ref) -> {total, parts: {seq: text}, ts}
        self.sms_seen_cids = []    # deduplicate retransmitted MT SIP MESSAGE
        self.sms_lock = threading.Lock()
        self.signal_pct = 92
        self.mm1 = MM1Bridge(self)

    # ------------------------------------------------------------------
    # QMI + QMAP Multi-PDN Setup
    # ------------------------------------------------------------------
    def _ensure_lte_registered(self):
        for attempt in range(30):
            if not self.running:
                return False
            ss = self.qmi.req(0x03, self.nas_cid, 0x0024)
            if 0x01 in ss and ss[0x01][0] == 1:
                # Extract cell/PLMN if available
                if 0x12 in ss and len(ss[0x12]) >= 4:
                    mcc, mnc = struct.unpack_from("<HH", ss[0x12], 0)
                    LOG.info("LTE registered on PLMN %03d%02d", mcc, mnc)
                return True
            if attempt == 2:
                LOG.info("Triggering LTE mode preference + ctnet initial bearer...")
                subprocess.run("qmicli -p -d /dev/wwan0qmi0 --nas-set-system-selection-preference=lte", shell=True, check=False)
                subprocess.run('mmcli -m any --3gpp-set-initial-eps-bearer-settings="apn=ctnet,ip-type=ipv4"', shell=True, check=False)
            time.sleep(1.5)
        return False

    def _read_usim_info(self):
        # EF_IMSI (6F07)
        path = b"\x00\x3F\xFF\x7F"
        tlvs = (
            struct.pack("<BHBB", 0x01, 2, 0, 0)
            + struct.pack("<BHHB", 0x02, 3 + len(path), 0x6F07, len(path)) + path
            + struct.pack("<BHHH", 0x03, 4, 0, 0)
        )
        r = self.qmi.req(0x0B, self.uim_cid, 0x0020, tlvs)
        raw = r.get(0x11, b"")
        if len(raw) >= 11:
            imsi_b = raw[3:11]
            digits = []
            digits.append(str((imsi_b[0] >> 4) & 0x0F))
            for b in imsi_b[1:]:
                lo, hi = b & 0x0F, (b >> 4) & 0x0F
                if lo < 10: digits.append(str(lo))
                if hi < 10: digits.append(str(hi))
            self.imsi = "".join(digits)[:15]
            mcc, mnc = self.imsi[:3], self.imsi[3:5]
            self.domain = f"ims.mnc0{mnc}.mcc{mcc}.3gppnetwork.org"
            LOG.info("USIM IMSI=%s domain=%s", self.imsi, self.domain)

        # EF_SMSP (6F42)
        tlvs2 = (
            struct.pack("<BHBB", 0x01, 2, 0, 0)
            + struct.pack("<BHHB", 0x02, 3 + len(path), 0x6F42, len(path)) + path
            + struct.pack("<BHHH", 0x03, 4, 1, 0)
        )
        r2 = self.qmi.req(0x0B, self.uim_cid, 0x0021, tlvs2)
        if 0x11 in r2 and len(r2[0x11]) >= 30:
            tail = r2[0x11][2:][-28:]
            sc_len = tail[13]
            if 2 <= sc_len <= 11:
                sc_ton = tail[14]
                sc_digits = bcd_decode(tail[15 : 15 + sc_len - 1])
                self.smsc = ("+" if (sc_ton & 0x70) == 0x10 else "") + sc_digits
                LOG.info("USIM SMSC=%s", self.smsc)

    def _ensure_ims_profile(self):
        # Ensure 3GPP profile 2 is apn=ims, pdp=IPV4V6, PCO=1, DHCP=1, IMCN=1, enabled
        p_check = self.qmi.req(0x01, self.wds_ims_cid, 0x002B, struct.pack("<BHBB", 0x01, 2, 0, 2))
        if p_check.get(0x02, b"\x01\x00")[:2] != b"\x00\x00":
            subprocess.run(
                'qmicli -p -d /dev/wwan0qmi0 --wds-create-profile="3gpp,name=ims,apn=ims,pdp-type=IPV4V6,auth=NONE"',
                shell=True, check=False,
            )
        tlvs = (
            struct.pack("<BHBB", 0x01, 2, 0, 2)
            + struct.pack("<BH", 0x14, 3) + b"ims"
            + struct.pack("<BHB", 0x11, 1, 3)   # IPV4V6
            + struct.pack("<BHB", 0x1F, 1, 1)   # PCSCF via PCO
            + struct.pack("<BHB", 0x21, 1, 1)   # PCSCF via DHCP
            + struct.pack("<BHB", 0x22, 1, 1)   # IMCN flag
            + struct.pack("<BHB", 0x2F, 1, 0)   # APN enabled
        )
        self.qmi.req(0x01, self.wds_ims_cid, 0x0028, tlvs)

    def setup_pdns(self):
        # Disconnect any NM single-PDN connection so it doesn't fight QMAP
        subprocess.run("nmcli con down g9209-ctnet 2>/dev/null || true", shell=True)
        subprocess.run("modprobe rmnet 2>/dev/null || true", shell=True)

        self.qmi.connect()
        self.wda_cid = self.qmi.alloc_cid(0x1A, "wda")
        self.wds_data_cid = self.qmi.alloc_cid(0x01, "wds_data")
        self.wds_ims_cid = self.qmi.alloc_cid(0x01, "wds_ims")
        self.uim_cid = self.qmi.alloc_cid(0x0B, "uim")
        self.nas_cid = self.qmi.alloc_cid(0x03, "nas")

        if not self._ensure_lte_registered():
            raise RuntimeError("LTE did not register in time")
        self._read_usim_info()
        self._ensure_ims_profile()

        # Enable QMAP v1 on PCIe EP (3, 4), then immediately release single-instance WDA CID
        tlvs_qmap = (
            struct.pack("<BHI", 0x11, 4, 2)
            + struct.pack("<BHI", 0x12, 4, 5)
            + struct.pack("<BHI", 0x13, 4, 5)
            + struct.pack("<BHI", 0x15, 4, 1)
            + struct.pack("<BHI", 0x16, 4, 4096)
            + struct.pack("<BHII", 0x17, 8, PCIE_EP_TYPE, PCIE_IFACE_ID)
        )
        r_wda = self.qmi.req(0x1A, self.wda_cid, 0x0020, tlvs_qmap)
        self.qmi.release_cid(0x1A, self.wda_cid, "wda")
        self.wda_cid = None
        if r_wda.get(0x02, b"\x01\x00")[:2] != b"\x00\x00":
            raise RuntimeError(f"WDA QMAP setup failed: {r_wda}")

        def bind_mux(cid, mux_id):
            t = (
                struct.pack("<BHII", 0x10, 8, PCIE_EP_TYPE, PCIE_IFACE_ID)
                + struct.pack("<BHB", 0x11, 1, mux_id)
                + struct.pack("<BHI", 0x13, 4, 1)
            )
            r = self.qmi.req(0x01, cid, 0x00A2, t)
            if r.get(0x02, b"\x01\x00")[:2] != b"\x00\x00":
                raise RuntimeError(f"WDS bind mux {mux_id} failed: {r}")

        bind_mux(self.wds_data_cid, MUX_DATA)
        bind_mux(self.wds_ims_cid, MUX_IMS)

        # Create rmnet_data0 & rmnet_ims0
        subprocess.run(f"ip link set {DATA_IFACE} up", shell=True, check=True)
        for ifn in (RMNET_DATA, RMNET_IMS):
            subprocess.run(f"ip link del {ifn} 2>/dev/null || true", shell=True)
        subprocess.run(f"ip link add link {DATA_IFACE} name {RMNET_DATA} type rmnet mux_id {MUX_DATA}", shell=True, check=True)
        subprocess.run(f"ip link add link {DATA_IFACE} name {RMNET_IMS} type rmnet mux_id {MUX_IMS}", shell=True, check=True)

        # Start ctnet IPv4 (mux 1) — non-fatal if fails, VoLTE still works!
        try:
            self.qmi.req(0x01, self.wds_data_cid, 0x004D, struct.pack("<BHB", 0x01, 1, 4))
            r1 = self.qmi.req(0x01, self.wds_data_cid, 0x0020, struct.pack("<BHB", 0x31, 1, 1))
            if 0x01 in r1:
                self.data_hdl = struct.unpack("<I", r1[0x01])[0]
                cs1 = self.qmi.req(0x01, self.wds_data_cid, 0x002D, struct.pack("<BHI", 0x10, 4, 0x0003FFFF))
                self.ctnet_ip4 = socket.inet_ntop(socket.AF_INET, cs1[0x1E][::-1])
                mask_int = struct.unpack("<I", cs1[0x21])[0] if 0x21 in cs1 and len(cs1[0x21]) == 4 else 0xFFFFFFF8
                pfx4 = bin(mask_int).count("1")
                gw4 = socket.inet_ntop(socket.AF_INET, cs1[0x20][::-1]) if 0x20 in cs1 and len(cs1[0x20]) == 4 else None
                subprocess.run(f"ip addr replace {self.ctnet_ip4}/{pfx4} dev {RMNET_DATA} && ip link set {RMNET_DATA} up", shell=True, check=True)
                if gw4:
                    subprocess.run(f"ip route replace default via {gw4} dev {RMNET_DATA} metric 800", shell=True, check=False)
                LOG.info("4G Data PDN UP: %s (%s/%d gw=%s metric=800)", RMNET_DATA, self.ctnet_ip4, pfx4, gw4)
        except Exception as e:
            LOG.warning("ctnet data PDN setup skipped/failed: %s", e)

        # Start IMS IPv6 (mux 2)
        self.qmi.req(0x01, self.wds_ims_cid, 0x004D, struct.pack("<BHB", 0x01, 1, 6))
        r2 = self.qmi.req(0x01, self.wds_ims_cid, 0x0020, struct.pack("<BHB", 0x31, 1, 2))
        if 0x01 not in r2:
            raise RuntimeError(f"IMS IPv6 PDN start failed: {r2}")
        self.ims_hdl = struct.unpack("<I", r2[0x01])[0]
        cs2 = self.qmi.req(0x01, self.wds_ims_cid, 0x002D, struct.pack("<BHI", 0x10, 4, 0x0003FFFF))
        self.ue_ip6 = socket.inet_ntop(socket.AF_INET6, cs2[0x25][:16])
        self.ue_pfx = cs2[0x25][16]
        v_pcscf = cs2.get(0x2E, b"")
        self.pcscf_list = []
        if len(v_pcscf) >= 17:
            for i in range(v_pcscf[0]):
                if 1 + (i + 1) * 16 <= len(v_pcscf):
                    self.pcscf_list.append(socket.inet_ntop(socket.AF_INET6, v_pcscf[1 + i * 16 : 1 + (i + 1) * 16]))
        if not self.pcscf_list:
            raise RuntimeError("No P-CSCF IPv6 address returned by network!")
        self.pcscf = self.pcscf_list[0]

        subprocess.run(f"ip -6 addr replace {self.ue_ip6}/{self.ue_pfx} dev {RMNET_IMS} nodad && ip link set {RMNET_IMS} up", shell=True, check=True)
        subprocess.run(f"ip -6 route replace 240e::/16 dev {RMNET_IMS} src {self.ue_ip6} metric 50", shell=True, check=False)
        for p in self.pcscf_list:
            subprocess.run(f"ip -6 route replace {p}/128 dev {RMNET_IMS} src {self.ue_ip6}", shell=True, check=True)
        LOG.info("IMS IPv6 PDN UP: %s UE=[%s]/%d P-CSCF=%s", RMNET_IMS, self.ue_ip6, self.ue_pfx, self.pcscf_list)

    def teardown_pdns(self):
        self.voice.stop()
        if self.esp_sock:
            try:
                self.esp_sock.close()
            except Exception:
                pass
            self.esp_sock = None
        for ifn in (RMNET_DATA, RMNET_IMS):
            subprocess.run(f"ip link del {ifn} 2>/dev/null || true", shell=True)
        try:
            if self.data_hdl and self.wds_data_cid:
                self.qmi.req(0x01, self.wds_data_cid, 0x0021, struct.pack("<BHI", 0x01, 4, self.data_hdl))
            if self.ims_hdl and self.wds_ims_cid:
                self.qmi.req(0x01, self.wds_ims_cid, 0x0021, struct.pack("<BHI", 0x01, 4, self.ims_hdl))
            if self.wda_cid:
                tlvs_raw = struct.pack("<BHI", 0x11, 4, 2) + struct.pack("<BHI", 0x12, 4, 0) + struct.pack("<BHI", 0x13, 4, 0)
                self.qmi.req(0x1A, self.wda_cid, 0x0020, tlvs_raw)
        except Exception:
            pass
        self.qmi.close()

    # ------------------------------------------------------------------
    # USIM 3GPP AKA + IPsec-3GPP SIP Registration
    # ------------------------------------------------------------------
    def _uim_aka(self, rand16, autn16):
        payload = b"\x10" + rand16 + b"\x10" + autn16
        tlvs = (
            struct.pack("<BHBB", 0x01, 2, 0x00, 0x00)
            + struct.pack("<BHBH", 0x02, 3 + len(payload), 0x03, len(payload))
            + payload
        )
        rsp = self.qmi.req(0x0B, self.uim_cid, 0x0034, tlvs)
        raw = rsp.get(0x11, b"")
        if len(raw) < 3:
            raise RuntimeError(f"UIM AKA failed: {rsp}")
        dlen = struct.unpack_from("<H", raw, 0)[0]
        d = raw[2 : 2 + dlen]
        if d[0] == 0xDB:
            p = 1
            rlen = d[p]; p += 1; res = d[p : p + rlen]; p += rlen
            clen = d[p]; p += 1; ck = d[p : p + clen]; p += clen
            ilen = d[p]; p += 1; ik = d[p : p + ilen]; p += ilen
            return ("ok", res, ck, ik)
        elif d[0] == 0xDC:
            alen = d[1]
            return ("sync", d[2 : 2 + alen])
        raise RuntimeError(f"Unexpected UIM AKA tag: {d.hex()}")

    def esp_send(self, sip_bytes, dport=None, sport=None):
        with self.esp_lock:
            if not self.esp_sock or not self.ik:
                raise RuntimeError("ESP SA not established")
            self.esp_seq += 1
            sp = sport or self.port_c_ue
            dp = dport or self.port_s_srv
            spi = self.spi_s_srv if dp == self.port_s_srv else self.spi_c_srv
            u = ipv6_udp_packet(self.ue_ip6, self.pcscf, sp, dp, sip_bytes)
            pkt = esp_wrap(spi, self.esp_seq, u, self.ik, self.alg)
            self.esp_sock.sendto(pkt, (self.pcscf, 0))

    def register(self):
        impi = f"{self.imsi}@{self.domain}"
        impu = f"sip:{self.imsi}@{self.domain}"
        self.reg_call_id = str(uuid.uuid4())
        self.reg_tag = uuid.uuid4().hex[:8]
        self.reg_cseq = 1
        self.spi_c_ue = (int(time.time()) & 0x0FFFFFFF) | 0x20000001
        self.spi_s_ue = self.spi_c_ue + 1
        # Keep single compact Security-Client so ESP-wrapped REGISTER stays < 1400B (zero IPv6 fragmentation over rmnet!)
        self.sec_cli = (
            f"ipsec-3gpp; prot=esp; mod=trans; spi-c={self.spi_c_ue}; spi-s={self.spi_s_ue}; "
            f"port-c={self.port_c_ue}; port-s={self.port_s_ue}; alg=hmac-sha-1-96; ealg=null"
        )

        us = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
        us.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        us.bind((self.ue_ip6, 5060))
        us.settimeout(5.0)

        def send_plain(cseq, auth_val):
            br = "z9hG4bK" + uuid.uuid4().hex[:12]
            msg = (
                f"REGISTER sip:{self.domain} SIP/2.0\r\n"
                f"Via: SIP/2.0/UDP [{self.ue_ip6}]:5060;branch={br};rport\r\n"
                f"Max-Forwards: 70\r\n"
                f"From: <{impu}>;tag={self.reg_tag}\r\nTo: <{impu}>\r\n"
                f"Call-ID: {self.reg_call_id}\r\nCSeq: {cseq} REGISTER\r\n"
                f'Contact: <sip:{self.imsi}@[{self.ue_ip6}]:5060>;+g.3gpp.icsi-ref="urn%3Aurn-7%3A3gpp-service.ims.icsi.mmtel";+g.3gpp.smsip;expires=600000\r\n'
                f"Authorization: {auth_val}\r\n"
                f"Security-Client: {self.sec_cli}\r\n"
                f"Require: sec-agree\r\nProxy-Require: sec-agree\r\nSupported: path, sec-agree\r\n"
                f"P-Access-Network-Info: {self.pani}\r\n"
                f"Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, MESSAGE, NOTIFY, OPTIONS\r\n"
                f"Content-Length: 0\r\n\r\n"
            ).encode()
            us.sendto(msg, (self.pcscf, 5060))
            return us.recvfrom(4096)[0].decode("utf-8", "replace")

        try:
            init_auth = f'Digest username="{impi}", realm="{self.domain}", nonce="", uri="sip:{self.domain}", response=""'
            r1 = send_plain(self.reg_cseq, init_auth)
            www = parse_hdr(r1, "WWW-Authenticate")
            sec_srv_raw = parse_hdr(r1, "Security-Server")
            wkv = parse_kv(www)
            skv = parse_kv(sec_srv_raw)
            nonce_b64, realm = wkv["nonce"], wkv["realm"]
            nb = base64.b64decode(nonce_b64)
            aka = self._uim_aka(nb[0:16], nb[16:32])
            if aka[0] == "sync":
                auts_b64 = base64.b64encode(aka[1]).decode()
                self.reg_cseq += 1
                sync_auth = f'Digest username="{impi}", realm="{realm}", nonce="{nonce_b64}", uri="sip:{self.domain}", response="", algorithm=AKAv1-MD5, auts="{auts_b64}"'
                r1 = send_plain(self.reg_cseq, sync_auth)
                www = parse_hdr(r1, "WWW-Authenticate")
                sec_srv_raw = parse_hdr(r1, "Security-Server")
                wkv = parse_kv(www); skv = parse_kv(sec_srv_raw)
                nonce_b64, realm = wkv["nonce"], wkv["realm"]
                nb = base64.b64decode(nonce_b64)
                aka = self._uim_aka(nb[0:16], nb[16:32])
        finally:
            us.close()

        _, res_b, _, ik_b = aka
        self.ik = ik_b
        self.alg = skv.get("alg", "hmac-sha-1-96")
        self.sec_srv_raw = sec_srv_raw
        self.spi_s_srv = int(skv["spi-s"])
        self.spi_c_srv = int(skv["spi-c"])
        self.port_s_srv = int(skv["port-s"])
        self.port_c_srv = int(skv["port-c"])
        self.esp_seq = 0

        if self.esp_sock:
            try:
                self.esp_sock.close()
            except Exception:
                pass
        self.esp_sock = socket.socket(socket.AF_INET6, socket.SOCK_RAW, 50)
        self.esp_sock.bind((self.ue_ip6, 0))
        self.esp_sock.setblocking(False)

        ha1 = hashlib.md5(f"{impi}:{realm}:".encode() + res_b).hexdigest()
        ha2 = hashlib.md5(f"REGISTER:sip:{self.domain}".encode()).hexdigest()
        if "qop" in wkv:
            nc = "00000001"; cnonce = uuid.uuid4().hex[:16]
            dresp = hashlib.md5(f"{ha1}:{nonce_b64}:{nc}:{cnonce}:auth:{ha2}".encode()).hexdigest()
            qop_str = f', qop=auth, nc={nc}, cnonce="{cnonce}"'
        else:
            dresp = hashlib.md5(f"{ha1}:{nonce_b64}:{ha2}".encode()).hexdigest()
            qop_str = ""

        self.reg_cseq += 1
        br2 = "z9hG4bK" + uuid.uuid4().hex[:12]
        reg2 = (
            f"REGISTER sip:{self.domain} SIP/2.0\r\n"
            f"Via: SIP/2.0/UDP [{self.ue_ip6}]:{self.port_c_ue};branch={br2};rport\r\n"
            f"Max-Forwards: 70\r\n"
            f"From: <{impu}>;tag={self.reg_tag}\r\nTo: <{impu}>\r\n"
            f"Call-ID: {self.reg_call_id}\r\nCSeq: {self.reg_cseq} REGISTER\r\n"
            f'Contact: <sip:{self.imsi}@[{self.ue_ip6}]:{self.port_s_ue}>;+g.3gpp.icsi-ref="urn%3Aurn-7%3A3gpp-service.ims.icsi.mmtel";+g.3gpp.smsip;expires=600000\r\n'
            f'Authorization: Digest username="{impi}", realm="{realm}", nonce="{nonce_b64}", uri="sip:{self.domain}", response="{dresp}", algorithm=AKAv1-MD5{qop_str}\r\n'
            f"Security-Client: {self.sec_cli}\r\nSecurity-Verify: {self.sec_srv_raw}\r\n"
            f"Require: sec-agree\r\nProxy-Require: sec-agree\r\nSupported: path, sec-agree\r\n"
            f"P-Access-Network-Info: {self.pani}\r\n"
            f"Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, MESSAGE, NOTIFY, OPTIONS\r\n"
            f"Content-Length: 0\r\n\r\n"
        ).encode()
        self.esp_send(reg2)

        # Wait for 200 OK on ESP socket
        deadline = time.time() + 6.0
        while time.time() < deadline:
            r, _, _ = select.select([self.esp_sock], [], [], 0.3)
            if not r:
                continue
            raw, _ = self.esp_sock.recvfrom(8192)
            u = esp_unwrap(raw, self.ik, self.alg)
            if not u:
                continue
            _, _, _, _, payload = u
            msg = payload.decode("utf-8", "replace")
            if msg.startswith("SIP/2.0 200"):
                self.service_route = parse_hdr(msg, "Service-Route")
                passoc = parse_hdr(msg, "P-Associated-URI")
                self.my_uri = passoc.split(",")[0].strip().strip("<>") if passoc else impu
                m_exp = re.search(r"expires=(\d+)", parse_hdr(msg, "Contact"))
                self.reg_expires = int(m_exp.group(1)) if m_exp else 3600
                self.reg_at = time.time()
                self.registered = True
                LOG.info("VoLTE REGISTERED (200 OK)! URI=%s expires=%ds", self.my_uri, self.reg_expires)
                return True
            elif msg.startswith("SIP/2.0 "):
                raise RuntimeError(f"SIP REGISTER rejected: {msg.splitlines()[0]}")
        raise TimeoutError("SIP REGISTER 200 OK timeout over ESP")

    # ------------------------------------------------------------------
    # SDP Builder & Audio Control
    # ------------------------------------------------------------------
    def _build_sdp(self, rtp_port, offer_wb=True, pt_wb=104, pt_nb=96, sess_id=None, sess_ver=1):
        sid = sess_id or int(time.time())
        pts = f"{pt_wb} {pt_nb} 101" if offer_wb else f"{pt_nb} 101"
        wb_lines = (
            f"a=rtpmap:{pt_wb} AMR-WB/16000/1\r\n"
            f"a=fmtp:{pt_wb} mode-change-capability=2;max-red=0;octet-align=1\r\n"
        ) if offer_wb else ""
        return (
            f"v=0\r\n"
            f"o=- {sid} {sess_ver} IN IP6 {self.ue_ip6}\r\n"
            f"s=-\r\n"
            f"c=IN IP6 {self.ue_ip6}\r\n"
            f"b=AS:49\r\n"
            f"t=0 0\r\n"
            f"m=audio {rtp_port} RTP/AVP {pts}\r\n"
            f"b=AS:49\r\n"
            f"{wb_lines}"
            f"a=rtpmap:{pt_nb} AMR/8000/1\r\n"
            f"a=fmtp:{pt_nb} mode-change-capability=2;max-red=0;octet-align=1\r\n"
            f"a=rtpmap:101 telephone-event/8000\r\n"
            f"a=fmtp:101 0-15\r\n"
            f"a=ptime:20\r\n"
            f"a=maxptime:240\r\n"
            f"a=sendrecv\r\n"
        )

    def _build_sdp_answer(self, offer_sdp, rtp_port, sess_id, sess_ver):
        """Build an RFC 3264 / 3GPP TS 24.229 compliant SDP answer matching an incoming offer."""
        rsdp = parse_remote_sdp(offer_sdp)
        if not rsdp:
            return self._build_sdp(rtp_port, offer_wb=True, sess_id=sess_id, sess_ver=sess_ver)
        _, rport, codec, pt, oa = rsdp
        rate = 16000 if codec == "AMR-WB" else 8000

        # Match telephone-event payload type if present in offer
        te_pt = None
        for m in re.finditer(r"a=rtpmap:(\d+)\s+telephone-event/(\d+)", offer_sdp, re.I):
            if int(m.group(2)) == rate:
                te_pt = int(m.group(1))
                break
        if te_pt is None:
            m_any = re.search(r"a=rtpmap:(\d+)\s+telephone-event/(\d+)", offer_sdp, re.I)
            if m_any:
                te_pt = int(m_any.group(1))
                te_rate = int(m_any.group(2))
            else:
                te_rate = rate
        else:
            te_rate = rate

        # Direction matching per RFC 3264
        if re.search(r"^a=inactive\b", offer_sdp, re.M):
            dir_attr = "a=inactive"
        elif re.search(r"^a=sendonly\b", offer_sdp, re.M):
            dir_attr = "a=recvonly"
        elif re.search(r"^a=recvonly\b", offer_sdp, re.M):
            dir_attr = "a=sendonly"
        else:
            dir_attr = "a=sendrecv"

        # 3GPP QoS precondition lines if offer uses preconditions (RFC 3312)
        qos_lines = ""
        if "a=des:qos" in offer_sdp or "a=curr:qos" in offer_sdp:
            qos_lines = (
                "a=curr:qos local sendrecv\r\n"
                "a=curr:qos remote sendrecv\r\n"
                "a=des:qos mandatory local sendrecv\r\n"
                "a=des:qos optional remote sendrecv\r\n"
            )

        out_port = 0 if rport == 0 else rtp_port
        pts_str = f"{pt} {te_pt}" if te_pt is not None else f"{pt}"
        te_lines = (
            f"a=rtpmap:{te_pt} telephone-event/{te_rate}\r\n"
            f"a=fmtp:{te_pt} 0-15\r\n"
        ) if te_pt is not None else ""

        # Preserve exact number & order of m= lines from offer (reject non-audio lines with port 0)
        m_lines = re.findall(r"^m=(\S+)\s+\d+\s+(\S+)\s+([^\r\n]+)", offer_sdp, re.M)
        media_blocks = []
        audio_done = False
        for m_type, m_proto, m_fmts in m_lines:
            if m_type.lower() == "audio" and not audio_done:
                audio_done = True
                if codec in ("AMR-WB", "AMR"):
                    fmtp_oa = ";octet-align=1" if oa else ""
                    codec_lines = (
                        f"a=rtpmap:{pt} {codec}/{rate}/1\r\n"
                        f"a=fmtp:{pt} mode-change-capability=2;max-red=0{fmtp_oa}\r\n"
                    )
                else:
                    codec_lines = f"a=rtpmap:{pt} {codec}/8000\r\n"
                media_blocks.append(
                    f"m=audio {out_port} {m_proto} {pts_str}\r\n"
                    f"b=AS:49\r\n"
                    f"{codec_lines}"
                    f"{te_lines}"
                    f"a=ptime:20\r\n"
                    f"a=maxptime:240\r\n"
                    f"{qos_lines}"
                    f"{dir_attr}\r\n"
                )
            else:
                first_fmt = m_fmts.split()[0] if m_fmts.split() else "0"
                media_blocks.append(f"m={m_type} 0 {m_proto} {first_fmt}\r\n")

        if not media_blocks:
            return self._build_sdp(rtp_port, offer_wb=(codec == "AMR-WB"), pt_wb=pt, pt_nb=pt, sess_id=sess_id, sess_ver=sess_ver)

        return (
            f"v=0\r\n"
            f"o=- {sess_id} {sess_ver} IN IP6 {self.ue_ip6}\r\n"
            f"s=-\r\n"
            f"c=IN IP6 {self.ue_ip6}\r\n"
            f"b=AS:49\r\n"
            f"t=0 0\r\n"
            + "".join(media_blocks)
        )

    def _ensure_media(self, c, rsdp):
        """Start or retarget GStreamer voice bridge whenever remote RTP IP/port/codec changes."""
        if not rsdp:
            return
        if rsdp[1] == 0:
            if c.get("active_media") is not None:
                LOG.info("Remote SDP set audio port=0 (hold); pausing GStreamer media")
                self.voice.stop()
                c["active_media"] = None
            return
        if c.get("active_media") == rsdp:
            return
        subprocess.run(f"ip -6 route replace {rsdp[0]}/128 dev {RMNET_IMS} src {self.ue_ip6}", shell=True, check=False)
        self.voice.start(self.ue_ip6, self.rtp_port, rsdp[0], rsdp[1], rsdp[2], rsdp[3], rsdp[4])
        if self.voice.active_info is not None:
            c["active_media"] = rsdp
            c["media_started"] = True
        else:
            c["active_media"] = None

    def _notify_desktop(self, title, body):
        try:
            subprocess.Popen(
                ["notify-send", "-a", "VoLTE", title, body],
                env={**os.environ, "XDG_RUNTIME_DIR": "/run/user/0", "DBUS_SESSION_BUS_ADDRESS": "unix:path=/run/user/0/bus"},
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
        except Exception:
            pass

    def _route_line(self, rr_list):
        if rr_list:
            return "Route: " + ", ".join(rr_list) + "\r\n"
        return f"Route: <sip:[{self.pcscf}]:{self.port_s_srv};lr>\r\n"

    # ------------------------------------------------------------------
    # Outgoing & Incoming Call Operations
    # ------------------------------------------------------------------
    def start_call(self, number, from_mm1=False):
        if not self.registered:
            return {"ok": False, "error": "IMS not registered"}
        with self.call_lock:
            if self.call and self.call["state"] not in ("ended",):
                return {"ok": False, "error": f"Call already active ({self.call['state']})"}
            cid = str(uuid.uuid4())
            tag = uuid.uuid4().hex[:8]
            br = "z9hG4bK" + uuid.uuid4().hex[:12]
            num_clean = re.sub(r"[\s()-]", "", number)
            target_uri = f"sip:{num_clean}@{self.domain};user=phone"
            sess_id = int(time.time())
            sdp = self._build_sdp(self.rtp_port, offer_wb=True, sess_id=sess_id, sess_ver=1)
            inv = (
                f"INVITE {target_uri} SIP/2.0\r\n"
                f"Via: SIP/2.0/UDP [{self.ue_ip6}]:{self.port_c_ue};branch={br};rport\r\n"
                f"Max-Forwards: 70\r\n"
                f"Route: <sip:[{self.pcscf}]:{self.port_s_srv};lr>, {self.service_route}\r\n"
                f"From: <{self.my_uri}>;tag={tag}\r\n"
                f"To: <{target_uri}>\r\n"
                f"Call-ID: {cid}\r\n"
                f"CSeq: 1 INVITE\r\n"
                f'Contact: <sip:{self.imsi}@[{self.ue_ip6}]:{self.port_s_ue}>;+g.3gpp.icsi-ref="urn%3Aurn-7%3A3gpp-service.ims.icsi.mmtel"\r\n'
                f"P-Preferred-Identity: <{self.my_uri}>\r\n"
                f"P-Access-Network-Info: {self.pani}\r\n"
                f"P-Preferred-Service: urn:urn-7:3gpp-service.ims.icsi.mmtel\r\n"
                f'Accept-Contact: *;+g.3gpp.icsi-ref="urn%3Aurn-7%3A3gpp-service.ims.icsi.mmtel"\r\n'
                f"Supported: 100rel, replaces\r\n"
                f"Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, MESSAGE, NOTIFY, OPTIONS\r\n"
                f"Content-Type: application/sdp\r\n"
                f"Content-Length: {len(sdp)}\r\n\r\n"
                f"{sdp}"
            ).encode()
            self.call = {
                "dir": "out", "number": num_clean, "state": "dialing",
                "call_id": cid, "local_tag": tag, "from_hdr": f"<{self.my_uri}>;tag={tag}",
                "to_hdr": f"<{target_uri}>", "target_uri": target_uri,
                "remote_contact": target_uri, "routes": [], "cseq": 1,
                "inv_branch": br, "remote_sdp": None, "remote_sdp_raw": "",
                "active_media": None, "media_started": False,
                "sdp_sess_id": sess_id, "sdp_ver": 1, "acked_rseq": set(),
                "started_at": time.time(),
            }
            self.esp_send(inv)
            LOG.info("Dialing %s (Call-ID=%s)", num_clean, cid)
            if not from_mm1:
                self.mm1.on_sip_call_state(cid, num_clean, "dialing")
            return {"ok": True, "call_id": cid, "number": num_clean, "state": "dialing"}

    def answer_call(self):
        with self.call_lock:
            c = self.call
            if not c or c["dir"] != "in" or c["state"] != "ringing":
                return {"ok": False, "error": "No ringing incoming call"}
            rsdp = c["remote_sdp"]
            sdp = self._build_sdp_answer(
                c.get("remote_sdp_raw", ""), self.rtp_port,
                c.get("sdp_sess_id", int(time.time())), c.get("sdp_ver", 1),
            )
            rr_hdr = "".join(f"Record-Route: {x}\r\n" for x in c["orig_rr"])
            ok200 = (
                f"SIP/2.0 200 OK\r\n"
                f"{c['orig_vias']}"
                f"{rr_hdr}"
                f"From: {c['from_hdr']}\r\n"
                f"To: {c['to_hdr']}\r\n"
                f"Call-ID: {c['call_id']}\r\n"
                f"CSeq: {c['orig_cseq']}\r\n"
                f'Contact: <sip:{self.imsi}@[{self.ue_ip6}]:{self.port_s_ue}>;+g.3gpp.icsi-ref="urn%3Aurn-7%3A3gpp-service.ims.icsi.mmtel"\r\n'
                f"Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, MESSAGE, NOTIFY, OPTIONS\r\n"
                f"Content-Type: application/sdp\r\n"
                f"Content-Length: {len(sdp)}\r\n\r\n"
                f"{sdp}"
            ).encode()
            self.esp_send(ok200, dport=c["rx_sport"], sport=c["rx_dport"])
            c["state"] = "active"
            self._ensure_media(c, rsdp)
            LOG.info("Answered incoming call from %s", c["number"])
            self.mm1.on_sip_call_state(c["call_id"], c["number"], "active")
            return {"ok": True, "state": "active", "number": c["number"]}

    def hangup_call(self, reject=False):
        with self.call_lock:
            c = self.call
            if not c or c["state"] == "ended":
                self.voice.stop()
                return {"ok": True, "state": "idle"}
            self.voice.stop()
            if c["dir"] == "in" and c["state"] == "ringing":
                code = "486 Busy Here" if reject else "603 Decline"
                resp = (
                    f"SIP/2.0 {code}\r\n"
                    f"{c['orig_vias']}"
                    f"From: {c['from_hdr']}\r\nTo: {c['to_hdr']}\r\n"
                    f"Call-ID: {c['call_id']}\r\nCSeq: {c['orig_cseq']}\r\n"
                    f"Content-Length: 0\r\n\r\n"
                ).encode()
                self.esp_send(resp, dport=c["rx_sport"], sport=c["rx_dport"])
            elif c["dir"] == "out" and c["state"] in ("dialing", "ringing"):
                cancel = (
                    f"CANCEL {c['target_uri']} SIP/2.0\r\n"
                    f"Via: SIP/2.0/UDP [{self.ue_ip6}]:{self.port_c_ue};branch={c['inv_branch']};rport\r\n"
                    f"Max-Forwards: 70\r\n"
                    f"Route: <sip:[{self.pcscf}]:{self.port_s_srv};lr>, {self.service_route}\r\n"
                    f"From: {c['from_hdr']}\r\nTo: {c['to_hdr']}\r\n"
                    f"Call-ID: {c['call_id']}\r\nCSeq: 1 CANCEL\r\n"
                    f"Content-Length: 0\r\n\r\n"
                ).encode()
                self.esp_send(cancel)
            else:
                c["cseq"] += 1
                br = "z9hG4bK" + uuid.uuid4().hex[:12]
                frm = c["from_hdr"] if c["dir"] == "out" else c["to_hdr"]
                to = c["to_hdr"] if c["dir"] == "out" else c["from_hdr"]
                bye = (
                    f"BYE {c['remote_contact']} SIP/2.0\r\n"
                    f"Via: SIP/2.0/UDP [{self.ue_ip6}]:{self.port_c_ue};branch={br};rport\r\n"
                    f"Max-Forwards: 70\r\n"
                    f"{self._route_line(c['routes'])}"
                    f"From: {frm}\r\nTo: {to}\r\n"
                    f"Call-ID: {c['call_id']}\r\nCSeq: {c['cseq']} BYE\r\n"
                    f"P-Access-Network-Info: {self.pani}\r\n"
                    f"Content-Length: 0\r\n\r\n"
                ).encode()
                self.esp_send(bye)
            LOG.info("Ended call with %s", c["number"])
            self.mm1.on_sip_call_state(c["call_id"], c["number"], "terminated")
            self.call = None
            return {"ok": True, "state": "idle"}

    def send_dtmf(self, digit):
        with self.call_lock:
            c = self.call
            if not c or c["state"] != "active":
                return {"ok": False, "error": "No active call"}
            c["cseq"] += 1
            br = "z9hG4bK" + uuid.uuid4().hex[:12]
            frm = c["from_hdr"] if c["dir"] == "out" else c["to_hdr"]
            to = c["to_hdr"] if c["dir"] == "out" else c["from_hdr"]
            body = f"Signal={digit}\r\nDuration=160\r\n"
            info = (
                f"INFO {c['remote_contact']} SIP/2.0\r\n"
                f"Via: SIP/2.0/UDP [{self.ue_ip6}]:{self.port_c_ue};branch={br};rport\r\n"
                f"Max-Forwards: 70\r\n"
                f"{self._route_line(c['routes'])}"
                f"From: {frm}\r\nTo: {to}\r\n"
                f"Call-ID: {c['call_id']}\r\nCSeq: {c['cseq']} INFO\r\n"
                f"Content-Type: application/dtmf-relay\r\n"
                f"Content-Length: {len(body)}\r\n\r\n{body}"
            ).encode()
            self.esp_send(info)
            return {"ok": True, "digit": digit}

    # ------------------------------------------------------------------
    # SMS Send / Receive
    # ------------------------------------------------------------------
    def send_sms(self, dest, text, from_mm1=False):
        if not self.registered:
            return {"ok": False, "error": "IMS not registered"}
        dest_clean = re.sub(r"[\s()-]", "", dest)
        with self.sms_lock:
            mr0 = self.sms_mr
            pdus = build_rp_sms_submit_pdus(self.smsc, dest_clean, text, mr_base=mr0)
            self.sms_mr = (self.sms_mr + len(pdus)) & 0xFF
            if self.sms_mr == 0:
                self.sms_mr = 1

        smsc_uri = f"sip:{self.smsc}@{self.domain};user=phone"
        results = []
        for mr, rp_pdu in pdus:
            cid = str(uuid.uuid4())
            tag = uuid.uuid4().hex[:8]
            br = "z9hG4bK" + uuid.uuid4().hex[:12]
            ev = threading.Event()
            self.sms_pending[cid] = {"ev": ev, "mr": mr, "sip_code": None, "rp_ack": False}
            msg = (
                f"MESSAGE {smsc_uri} SIP/2.0\r\n"
                f"Via: SIP/2.0/UDP [{self.ue_ip6}]:{self.port_c_ue};branch={br};rport\r\n"
                f"Max-Forwards: 70\r\n"
                f"Route: <sip:[{self.pcscf}]:{self.port_s_srv};lr>, {self.service_route}\r\n"
                f"From: <{self.my_uri}>;tag={tag}\r\n"
                f"To: <{smsc_uri}>\r\n"
                f"Call-ID: {cid}\r\n"
                f"CSeq: 1 MESSAGE\r\n"
                f"P-Preferred-Identity: <{self.my_uri}>\r\n"
                f"P-Access-Network-Info: {self.pani}\r\n"
                f"Request-Disposition: no-fork\r\n"
                f"Accept-Contact: *;+g.3gpp.smsip;require;explicit\r\n"
                f"Content-Type: application/vnd.3gpp.sms\r\n"
                f"Content-Length: {len(rp_pdu)}\r\n\r\n"
            ).encode() + rp_pdu
            self.esp_send(msg)
            ev.wait(8.0)
            st = self.sms_pending.pop(cid, {})
            results.append({"mr": mr, "sip_code": st.get("sip_code"), "rp_ack": st.get("rp_ack")})

        ok = all(r["sip_code"] in (200, 202) for r in results)
        self._log_sms("out", dest_clean, text, {"parts": results})
        if ok and not from_mm1:
            self.mm1.on_sms_sent_cli(dest_clean, text)
        LOG.info("Sent SMS to %s (%d part(s)): %s", dest_clean, len(results), results)
        return {"ok": ok, "to": dest_clean, "parts": results}

    def _log_sms(self, direction, peer, text, meta=None):
        rec = {
            "ts": time.strftime("%Y-%m-%d %H:%M:%S"),
            "dir": direction,
            "peer": peer,
            "text": text,
        }
        if meta:
            rec["meta"] = meta
        try:
            with open(SMS_LOG_PATH, "a", encoding="utf-8") as f:
                f.write(json.dumps(rec, ensure_ascii=False) + "\n")
        except Exception as e:
            LOG.warning("Failed to append SMS log: %s", e)

    # ------------------------------------------------------------------
    # Incoming SIP Dispatcher (over ESP socket)
    # ------------------------------------------------------------------
    def _handle_sip(self, sp, dp, raw_bytes):
        parts = raw_bytes.split(b"\r\n\r\n", 1)
        hdr_text = parts[0].decode("utf-8", "replace")
        body = parts[1] if len(parts) > 1 else b""
        lines = hdr_text.splitlines()
        if not lines:
            return
        first = lines[0]

        # 1. Incoming SIP Request
        if not first.startswith("SIP/2.0 "):
            method = first.split(" ", 1)[0]
            via_lines = "".join(f"Via: {v}\r\n" for v in parse_all_hdrs(hdr_text, "Via"))
            frm = parse_hdr(hdr_text, "From")
            to = parse_hdr(hdr_text, "To")
            cid = parse_hdr(hdr_text, "Call-ID")
            csq = parse_hdr(hdr_text, "CSeq")

            if method == "MESSAGE":
                # Always ack SIP MESSAGE with 200 OK
                to_tag = to if ";tag=" in to else f"{to};tag=sms{uuid.uuid4().hex[:6]}"
                ok200 = (
                    f"SIP/2.0 200 OK\r\n{via_lines}From: {frm}\r\nTo: {to_tag}\r\n"
                    f"Call-ID: {cid}\r\nCSeq: {csq}\r\nContent-Length: 0\r\n\r\n"
                ).encode()
                self.esp_send(ok200, dport=sp, sport=dp)

                # Deduplicate SIP MESSAGE retransmissions
                if cid in self.sms_seen_cids:
                    return
                self.sms_seen_cids.append(cid)
                if len(self.sms_seen_cids) > 128:
                    self.sms_seen_cids = self.sms_seen_cids[-64:]

                parsed = parse_rp_data_mt(body)
                if not parsed:
                    return
                if parsed["type"] == "rp_ack":
                    LOG.info("SMS MO delivery confirmed (RP-ACK mr=%d)", parsed["mr"])
                    for st in list(self.sms_pending.values()):
                        if st["mr"] == parsed["mr"]:
                            st["rp_ack"] = True
                            st["ev"].set()
                elif parsed["type"] == "sms_deliver":
                    # Send 3GPP TS 24.341 RP-ACK with In-Reply-To: <incoming Call-ID>!
                    rp_ack = bytes([0x02, parsed["mr"]])
                    m_from = re.search(r"<([^>]+)>", frm)
                    reply_uri = m_from.group(1) if m_from else f"sip:{self.smsc}@{self.domain};user=phone"
                    ack_br = "z9hG4bK" + uuid.uuid4().hex[:12]
                    m_ack = (
                        f"MESSAGE {reply_uri} SIP/2.0\r\n"
                        f"Via: SIP/2.0/UDP [{self.ue_ip6}]:{self.port_c_ue};branch={ack_br};rport\r\n"
                        f"Max-Forwards: 70\r\n"
                        f"Route: <sip:[{self.pcscf}]:{self.port_s_srv};lr>, {self.service_route}\r\n"
                        f"From: <{self.my_uri}>;tag={uuid.uuid4().hex[:8]}\r\n"
                        f"To: <{reply_uri}>\r\n"
                        f"Call-ID: {uuid.uuid4()}\r\n"
                        f"In-Reply-To: {cid}\r\n"
                        f"CSeq: 1 MESSAGE\r\n"
                        f"P-Preferred-Identity: <{self.my_uri}>\r\n"
                        f"P-Access-Network-Info: {self.pani}\r\n"
                        f"Request-Disposition: no-fork\r\n"
                        f"Accept-Contact: *;+g.3gpp.smsip;require;explicit\r\n"
                        f"Content-Type: application/vnd.3gpp.sms\r\n"
                        f"Content-Length: {len(rp_ack)}\r\n\r\n"
                    ).encode() + rp_ack
                    self.esp_send(m_ack)

                    sender = parsed["sender"]
                    text = parsed["text"]
                    concat = parsed["concat"]
                    if concat:
                        ref, total, seq = concat
                        key = (sender, ref)
                        entry = self.sms_multipart.setdefault(key, {"total": total, "parts": {}, "ts": time.time()})
                        entry["parts"][seq] = text
                        LOG.info("Incoming SMS part %d/%d from %s: %s", seq, total, sender, text[:40])
                        if len(entry["parts"]) >= total:
                            full = "".join(entry["parts"].get(i, "") for i in range(1, total + 1))
                            self.sms_multipart.pop(key, None)
                            LOG.info("SMS COMPLETE from %s: %s", sender, full)
                            self._log_sms("in", sender, full, {"parts": total})
                            self.mm1.on_sms_received(sender, full)
                            self._notify_desktop(f"短信来自 {sender}", full[:140])
                    else:
                        LOG.info("Incoming SMS from %s: %s", sender, text)
                        self._log_sms("in", sender, text)
                        self.mm1.on_sms_received(sender, text)
                        self._notify_desktop(f"短信来自 {sender}", text[:140])

            elif method == "INVITE":
                body_text = body.decode("utf-8", "replace")
                ct = parse_hdr(hdr_text, "Content-Type")
                LOG.info("SIP RX REQ: %s | CSeq=%s | CT=%s | SDP=%s", first, csq, ct, summarize_sdp(body_text))
                with self.call_lock:
                    # 1a. In-dialog re-INVITE for active/ringing call (e.g. codec/IP switch or hold/resume!)
                    if self.call and self.call["call_id"] == cid:
                        c = self.call
                        to_full = to if ";tag=" in to else f"{to};tag={c['local_tag']}"
                        c["sdp_ver"] = c.get("sdp_ver", 1) + 1
                        if body_text and "v=0" in body_text:
                            rsdp = parse_remote_sdp(body_text)
                            c["remote_sdp_raw"] = body_text
                            if rsdp:
                                c["remote_sdp"] = rsdp
                            ans_sdp = self._build_sdp_answer(body_text, self.rtp_port, c["sdp_sess_id"], c["sdp_ver"])
                        else:
                            rsdp = c.get("remote_sdp")
                            ans_sdp = self._build_sdp(self.rtp_port, offer_wb=True, sess_id=c["sdp_sess_id"], sess_ver=c["sdp_ver"])
                        se_hdr = parse_hdr(hdr_text, "Session-Expires")
                        se_line = f"Session-Expires: {se_hdr}\r\n" if se_hdr else ""
                        rr_hdr = "".join(f"Record-Route: {x}\r\n" for x in parse_all_hdrs(hdr_text, "Record-Route"))
                        ok200 = (
                            f"SIP/2.0 200 OK\r\n{via_lines}{rr_hdr}"
                            f"From: {frm}\r\nTo: {to_full}\r\nCall-ID: {cid}\r\nCSeq: {csq}\r\n"
                            f'Contact: <sip:{self.imsi}@[{self.ue_ip6}]:{self.port_s_ue}>;+g.3gpp.icsi-ref="urn%3Aurn-7%3A3gpp-service.ims.icsi.mmtel"\r\n'
                            f"{se_line}"
                            f"Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, MESSAGE, NOTIFY, OPTIONS\r\n"
                            f"Content-Type: application/sdp\r\n"
                            f"Content-Length: {len(ans_sdp)}\r\n\r\n{ans_sdp}"
                        ).encode()
                        self.esp_send(ok200, dport=sp, sport=dp)
                        LOG.info("SIP TX: 200 OK to in-dialog re-INVITE (SDP=%s)", summarize_sdp(ans_sdp))
                        self._ensure_media(c, rsdp)
                        return

                    if self.call and self.call["state"] not in ("ended",):
                        busy = (
                            f"SIP/2.0 486 Busy Here\r\n{via_lines}From: {frm}\r\n"
                            f"To: {to};tag=busy\r\nCall-ID: {cid}\r\nCSeq: {csq}\r\nContent-Length: 0\r\n\r\n"
                        ).encode()
                        self.esp_send(busy, dport=sp, sport=dp)
                        return
                    local_tag = uuid.uuid4().hex[:8]
                    to_full = to if ";tag=" in to else f"{to};tag={local_tag}"
                    m_num = re.search(r"sip:([^@;>]+)", frm) or re.search(r"tel:([^;>]+)", frm)
                    caller = m_num.group(1) if m_num else frm
                    c_hdr = parse_hdr(hdr_text, "Contact")
                    mc = re.search(r"<([^>]+)>", c_hdr)
                    r_contact = mc.group(1) if mc else caller
                    orig_rr = split_route_list(parse_all_hdrs(hdr_text, "Record-Route"))
                    rsdp = parse_remote_sdp(body_text)
                    self.call = {
                        "dir": "in", "number": caller, "state": "ringing",
                        "call_id": cid, "local_tag": local_tag, "from_hdr": frm,
                        "to_hdr": to_full, "remote_contact": r_contact,
                        "routes": orig_rr, "orig_rr": orig_rr, "orig_vias": via_lines,
                        "orig_cseq": csq, "rx_sport": sp, "rx_dport": dp,
                        "cseq": 1, "remote_sdp": rsdp, "remote_sdp_raw": body_text,
                        "active_media": None, "media_started": False,
                        "sdp_sess_id": int(time.time()), "sdp_ver": 1, "acked_rseq": set(),
                        "started_at": time.time(),
                    }
                    trying = (
                        f"SIP/2.0 100 Trying\r\n{via_lines}From: {frm}\r\nTo: {to}\r\n"
                        f"Call-ID: {cid}\r\nCSeq: {csq}\r\nContent-Length: 0\r\n\r\n"
                    ).encode()
                    ringing = (
                        f"SIP/2.0 180 Ringing\r\n{via_lines}From: {frm}\r\nTo: {to_full}\r\n"
                        f"Call-ID: {cid}\r\nCSeq: {csq}\r\n"
                        f'Contact: <sip:{self.imsi}@[{self.ue_ip6}]:{self.port_s_ue}>;+g.3gpp.icsi-ref="urn%3Aurn-7%3A3gpp-service.ims.icsi.mmtel"\r\n'
                        f"Content-Length: 0\r\n\r\n"
                    ).encode()
                    self.esp_send(trying, dport=sp, sport=dp)
                    self.esp_send(ringing, dport=sp, sport=dp)
                    LOG.info("INCOMING VoLTE CALL from %s! Run: g9209-volte-ctl answer", caller)
                    self.mm1.on_sip_incoming_call(cid, caller)
                    self._notify_desktop("VoLTE 来电", f"来自 {caller}（运行 g9209-volte-ctl answer 接听）")

            elif method in ("BYE", "CANCEL"):
                LOG.info("SIP RX REQ: %s | CSeq=%s | Reason=%s", first, csq, parse_hdr(hdr_text, "Reason"))
                ok200 = (
                    f"SIP/2.0 200 OK\r\n{via_lines}From: {frm}\r\nTo: {to}\r\n"
                    f"Call-ID: {cid}\r\nCSeq: {csq}\r\nContent-Length: 0\r\n\r\n"
                ).encode()
                self.esp_send(ok200, dport=sp, sport=dp)
                with self.call_lock:
                    if self.call and self.call["call_id"] == cid:
                        LOG.info("Remote hung up (%s) call with %s", method, self.call["number"])
                        self.mm1.on_sip_call_state(cid, self.call["number"], "terminated")
                        self.voice.stop()
                        self.call = None

            elif method == "UPDATE":
                body_text = body.decode("utf-8", "replace")
                ct = parse_hdr(hdr_text, "Content-Type")
                LOG.info("SIP RX REQ: %s | CSeq=%s | CT=%s | SDP=%s", first, csq, ct, summarize_sdp(body_text))
                se_hdr = parse_hdr(hdr_text, "Session-Expires")
                se_line = f"Session-Expires: {se_hdr}\r\n" if se_hdr else ""
                with self.call_lock:
                    c = self.call if (self.call and self.call["call_id"] == cid) else None
                    if c and body_text and "v=0" in body_text:
                        c["sdp_ver"] = c.get("sdp_ver", 1) + 1
                        rsdp = parse_remote_sdp(body_text)
                        c["remote_sdp_raw"] = body_text
                        if rsdp:
                            c["remote_sdp"] = rsdp
                        ans_sdp = self._build_sdp_answer(body_text, self.rtp_port, c["sdp_sess_id"], c["sdp_ver"])
                        ok200 = (
                            f"SIP/2.0 200 OK\r\n{via_lines}From: {frm}\r\nTo: {to}\r\n"
                            f"Call-ID: {cid}\r\nCSeq: {csq}\r\n"
                            f'Contact: <sip:{self.imsi}@[{self.ue_ip6}]:{self.port_s_ue}>;+g.3gpp.icsi-ref="urn%3Aurn-7%3A3gpp-service.ims.icsi.mmtel"\r\n'
                            f"{se_line}"
                            f"Allow: INVITE, ACK, CANCEL, BYE, UPDATE, PRACK, MESSAGE, NOTIFY, OPTIONS\r\n"
                            f"Content-Type: application/sdp\r\n"
                            f"Content-Length: {len(ans_sdp)}\r\n\r\n{ans_sdp}"
                        ).encode()
                        self.esp_send(ok200, dport=sp, sport=dp)
                        LOG.info("SIP TX: 200 OK to UPDATE with SDP Answer (%s)", summarize_sdp(ans_sdp))
                        self._ensure_media(c, rsdp)
                    else:
                        ok200 = (
                            f"SIP/2.0 200 OK\r\n{via_lines}From: {frm}\r\nTo: {to}\r\n"
                            f"Call-ID: {cid}\r\nCSeq: {csq}\r\n"
                            f'Contact: <sip:{self.imsi}@[{self.ue_ip6}]:{self.port_s_ue}>;+g.3gpp.icsi-ref="urn%3Aurn-7%3A3gpp-service.ims.icsi.mmtel"\r\n'
                            f"{se_line}"
                            f"Content-Length: 0\r\n\r\n"
                        ).encode()
                        self.esp_send(ok200, dport=sp, sport=dp)

            elif method == "ACK":
                LOG.info("SIP RX REQ: ACK | CSeq=%s", csq)

            elif method in ("OPTIONS", "NOTIFY", "PRACK", "INFO"):
                LOG.info("SIP RX REQ: %s | CSeq=%s", first, csq)
                ok200 = (
                    f"SIP/2.0 200 OK\r\n{via_lines}From: {frm}\r\nTo: {to}\r\n"
                    f"Call-ID: {cid}\r\nCSeq: {csq}\r\nContent-Length: 0\r\n\r\n"
                ).encode()
                self.esp_send(ok200, dport=sp, sport=dp)
            return

        # 2. Incoming SIP Response
        m_code = re.match(r"SIP/2\.0 (\d+)", first)
        if not m_code:
            return
        code = int(m_code.group(1))
        cid = parse_hdr(hdr_text, "Call-ID")
        csq = parse_hdr(hdr_text, "CSeq")

        # SMS MO response
        if cid in self.sms_pending and "MESSAGE" in csq:
            st = self.sms_pending[cid]
            st["sip_code"] = code
            if code >= 300:
                st["ev"].set()
            return

        if "MESSAGE" in csq:
            if code >= 300:
                LOG.warning("SIP MESSAGE response: %s (CSeq=%s)", first, csq)
            return

        body_text = body.decode("utf-8", "replace")
        LOG.info(
            "SIP RX RSP: %s | CSeq=%s | RSeq=%s | Req=%s | Reason=%s | SDP=%s",
            first, csq, parse_hdr(hdr_text, "RSeq"), parse_hdr(hdr_text, "Require"),
            parse_hdr(hdr_text, "Reason"), summarize_sdp(body_text),
        )

        # Outgoing Call response
        with self.call_lock:
            c = self.call
            if not c or c["call_id"] != cid:
                return
            t_h = parse_hdr(hdr_text, "To")
            if t_h and "INVITE" in csq:
                c["to_hdr"] = t_h
            c_h = parse_hdr(hdr_text, "Contact")
            if c_h and "INVITE" in csq:
                mc = re.search(r"<([^>]+)>", c_h)
                if mc:
                    c["remote_contact"] = mc.group(1)
            rr_uris = split_route_list(parse_all_hdrs(hdr_text, "Record-Route"))
            if rr_uris and "INVITE" in csq:
                c["routes"] = list(reversed(rr_uris))

            rsdp = parse_remote_sdp(body_text) if body_text else None
            if rsdp:
                c["remote_sdp"] = rsdp
                c["remote_sdp_raw"] = body_text

            rseq = parse_hdr(hdr_text, "RSeq")
            if 101 <= code <= 199 and "INVITE" in csq:
                c["state"] = "ringing"
                self.mm1.on_sip_call_state(cid, c["number"], "ringing")
                if rseq and rseq not in c.setdefault("acked_rseq", set()):
                    c["acked_rseq"].add(rseq)
                    c["cseq"] += 1
                    pr_br = "z9hG4bK" + uuid.uuid4().hex[:12]
                    prack = (
                        f"PRACK {c['remote_contact']} SIP/2.0\r\n"
                        f"Via: SIP/2.0/UDP [{self.ue_ip6}]:{self.port_c_ue};branch={pr_br};rport\r\n"
                        f"Max-Forwards: 70\r\n"
                        f"{self._route_line(c['routes'])}"
                        f"From: {c['from_hdr']}\r\nTo: {c['to_hdr']}\r\n"
                        f"Call-ID: {cid}\r\nCSeq: {c['cseq']} PRACK\r\n"
                        f"RAck: {rseq} {csq}\r\n"
                        f'Contact: <sip:{self.imsi}@[{self.ue_ip6}]:{self.port_s_ue}>;+g.3gpp.icsi-ref="urn%3Aurn-7%3A3gpp-service.ims.icsi.mmtel"\r\n'
                        f"P-Access-Network-Info: {self.pani}\r\n"
                        f"Content-Length: 0\r\n\r\n"
                    ).encode()
                    self.esp_send(prack)
                    LOG.info("SIP TX: PRACK (CSeq=%d, RAck=%s %s)", c["cseq"], rseq, csq)
                if rsdp:
                    self._ensure_media(c, rsdp)
            elif code == 200 and "INVITE" in csq:
                ack_br = "z9hG4bK" + uuid.uuid4().hex[:12]
                ack = (
                    f"ACK {c['remote_contact']} SIP/2.0\r\n"
                    f"Via: SIP/2.0/UDP [{self.ue_ip6}]:{self.port_c_ue};branch={ack_br};rport\r\n"
                    f"Max-Forwards: 70\r\n"
                    f"{self._route_line(c['routes'])}"
                    f"From: {c['from_hdr']}\r\nTo: {c['to_hdr']}\r\n"
                    f"Call-ID: {cid}\r\nCSeq: 1 ACK\r\n"
                    f"P-Access-Network-Info: {self.pani}\r\n"
                    f"Content-Length: 0\r\n\r\n"
                ).encode()
                self.esp_send(ack)
                if c["state"] != "active":
                    c["state"] = "active"
                    LOG.info("Call to %s ANSWERED (200 OK -> ACK sent)!", c["number"])
                    self.mm1.on_sip_call_state(cid, c["number"], "active")
                if rsdp or c.get("remote_sdp"):
                    self._ensure_media(c, rsdp or c.get("remote_sdp"))
            elif code >= 300 and "INVITE" in csq:
                # RFC 3261 §17.1.1.3: ACK non-2xx final response using original INVITE branch
                ack_err = (
                    f"ACK {c['target_uri']} SIP/2.0\r\n"
                    f"Via: SIP/2.0/UDP [{self.ue_ip6}]:{self.port_c_ue};branch={c['inv_branch']};rport\r\n"
                    f"Max-Forwards: 70\r\n"
                    f"Route: <sip:[{self.pcscf}]:{self.port_s_srv};lr>, {self.service_route}\r\n"
                    f"From: {c['from_hdr']}\r\nTo: {c['to_hdr']}\r\n"
                    f"Call-ID: {cid}\r\nCSeq: 1 ACK\r\n"
                    f"Content-Length: 0\r\n\r\n"
                ).encode()
                self.esp_send(ack_err)
                LOG.warning("Call to %s rejected: %s (Reason=%s)", c["number"], first, parse_hdr(hdr_text, "Reason"))
                self.mm1.on_sip_call_state(cid, c["number"], "terminated", reason=MM_CALL_REASON_REFUSED_OR_BUSY)
                self.voice.stop()
                self.call = None

    # ------------------------------------------------------------------
    # Control RPC Server (/run/g9209-volte.sock)
    # ------------------------------------------------------------------
    def _handle_rpc(self, req):
        cmd = req.get("cmd", "")
        if cmd == "status":
            with self.call_lock:
                call_st = None
                if self.call:
                    call_st = {
                        "dir": self.call["dir"],
                        "number": self.call["number"],
                        "state": self.call["state"],
                        "duration_s": round(time.time() - self.call["started_at"], 1),
                        "media": self.voice.active_info,
                    }
            return {
                "ok": True,
                "registered": self.registered,
                "uri": self.my_uri,
                "imsi": self.imsi,
                "smsc": self.smsc,
                "ctnet_ip4": self.ctnet_ip4,
                "ims_ip6": self.ue_ip6,
                "pcscf": self.pcscf,
                "reg_age_s": round(time.time() - self.reg_at, 1) if self.registered else None,
                "reg_expires": self.reg_expires,
                "call": call_st,
            }
        elif cmd == "call":
            return self.start_call(req.get("number", ""))
        elif cmd == "answer":
            return self.answer_call()
        elif cmd == "hangup":
            return self.hangup_call(reject=False)
        elif cmd == "reject":
            return self.hangup_call(reject=True)
        elif cmd == "dtmf":
            return self.send_dtmf(str(req.get("digit", "")))
        elif cmd == "sms":
            return self.send_sms(req.get("to", ""), req.get("text", ""))
        elif cmd == "audio":
            mode = req.get("mode", "speaker").lower()
            dev_map = {"speaker": "Speaker", "earpiece": "Earpiece", "headphones": "Headphones"}
            if mode not in dev_map:
                return {"ok": False, "error": "mode must be speaker|earpiece|headphones"}
            r = subprocess.run(
                f'alsaucm -c zeroflte set _verb HiFi set _enadev {dev_map[mode]} set _enadev Mic',
                shell=True, capture_output=True, text=True,
            )
            return {"ok": r.returncode == 0, "mode": mode, "stderr": r.stderr.strip()}
        elif cmd == "inbox":
            n = int(req.get("limit", 20))
            msgs = []
            if os.path.exists(SMS_LOG_PATH):
                with open(SMS_LOG_PATH, "r", encoding="utf-8") as f:
                    for line in f:
                        line = line.strip()
                        if line:
                            try:
                                msgs.append(json.loads(line))
                            except Exception:
                                pass
            return {"ok": True, "messages": msgs[-n:]}
        elif cmd == "reregister":
            try:
                self.register()
                return {"ok": True, "uri": self.my_uri}
            except Exception as e:
                return {"ok": False, "error": str(e)}
        return {"ok": False, "error": f"Unknown cmd: {cmd}"}

    def run(self):
        # Try all returned P-CSCF addresses in order until registration succeeds
        try:
            self.setup_pdns()
            last_err = None
            for p in self.pcscf_list:
                self.pcscf = p
                try:
                    self.register()
                    last_err = None
                    break
                except Exception as ex:
                    LOG.warning("REGISTER on P-CSCF [%s] failed (%s), trying next...", p, ex)
                    last_err = ex
            if last_err:
                raise last_err
        except Exception as e:
            LOG.error("Initial VoLTE bring-up failed: %s", e)
            self.teardown_pdns()
            raise

        # Start ModemManager1 D-Bus bridge so gnome-calls & chatty work natively
        self.mm1.start()

        # Open control RPC socket only AFTER VoLTE is up and registered!
        if os.path.exists(CTRL_SOCK_PATH):
            os.unlink(CTRL_SOCK_PATH)
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(CTRL_SOCK_PATH)
        os.chmod(CTRL_SOCK_PATH, 0o660)
        srv.listen(8)
        srv.setblocking(False)

        LOG.info("g9209-volte daemon ready (control socket: %s)", CTRL_SOCK_PATH)
        while self.running:
            rlist = [srv]
            if self.esp_sock:
                rlist.append(self.esp_sock)
            try:
                ready, _, _ = select.select(rlist, [], [], 1.0)
            except InterruptedError:
                continue

            if self.esp_sock in ready:
                try:
                    raw, _ = self.esp_sock.recvfrom(8192)
                    u = esp_unwrap(raw, self.ik, self.alg)
                    if u:
                        _, _, sp, dp, payload = u
                        self._handle_sip(sp, dp, payload)
                except Exception as e:
                    LOG.warning("ESP RX error: %s", e)

            if srv in ready:
                try:
                    conn, _ = srv.accept()
                    conn.settimeout(12.0)
                    data = b""
                    while not data.endswith(b"\n"):
                        ch = conn.recv(4096)
                        if not ch:
                            break
                        data += ch
                    if data:
                        req = json.loads(data.decode("utf-8"))
                        # Run potentially blocking RPC (sms) in worker thread so ESP loop stays responsive!
                        def _worker(c, r):
                            try:
                                res = self._handle_rpc(r)
                            except Exception as ex:
                                res = {"ok": False, "error": str(ex)}
                            try:
                                c.sendall((json.dumps(res, ensure_ascii=False) + "\n").encode("utf-8"))
                            finally:
                                c.close()
                        threading.Thread(target=_worker, args=(conn, req), daemon=True).start()
                    else:
                        conn.close()
                except Exception as e:
                    LOG.warning("RPC accept error: %s", e)

            # Flush stale incomplete multipart SMS (>15s) so partial messages aren't lost
            now = time.time()
            for key, entry in list(self.sms_multipart.items()):
                if now - entry["ts"] > 15.0:
                    sender, _ = key
                    full = "".join(entry["parts"].get(i, "") for i in sorted(entry["parts"]))
                    self.sms_multipart.pop(key, None)
                    self._log_sms("in", sender, full, {"partial": True})

            # Auto re-register before expiry
            if self.registered and (now - self.reg_at) > max(300, self.reg_expires * 0.5):
                LOG.info("Refreshing VoLTE IMS registration...")
                try:
                    self.register()
                except Exception as e:
                    LOG.error("Re-register failed: %s", e)
                    self.registered = False

        self.mm1.stop()
        srv.close()
        if os.path.exists(CTRL_SOCK_PATH):
            os.unlink(CTRL_SOCK_PATH)
        self.teardown_pdns()

def main():
    d = VolteDaemon()
    def _stop(signum, frame):
        LOG.info("Received signal %d, shutting down...", signum)
        d.running = False
    signal.signal(signal.SIGTERM, _stop)
    signal.signal(signal.SIGINT, _stop)
    d.run()

if __name__ == "__main__":
    main()
