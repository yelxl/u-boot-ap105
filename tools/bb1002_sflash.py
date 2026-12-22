#!/usr/bin/env python3
"""
Send a BB1002 firmware image to U-Boot's 'sflash' command over serial YMODEM.

Examples:
  ./tools/bb1002_sflash.py /dev/ttyS0 openwrt-pb42-sysupgrade.bin firmware
  ./tools/bb1002_sflash.py /dev/ttyS0 uboot.bin uboot --noreboot
  ./tools/bb1002_sflash.py /dev/ttyS0 firmware.bin firmware --baud 460800
  ./tools/bb1002_sflash.py /dev/ttyS0 custom.bin rawfw

Requires pyserial. The target may be at the U-Boot prompt or in web recovery
(the script sends Ctrl+C first). YMODEM-CRC is checked by loady, then the
target checks MD5, validates the image and verifies flash CRC after writing.
"""
import argparse
import hashlib
import os
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("pyserial is required: pip install pyserial")

SOH = 0x01
STX = 0x02
EOT = 0x04
ACK = 0x06
NAK = 0x15
CAN = 0x18
CRC_C = 0x43
BASE_BAUD = 115200


def crc16(data):
    crc = 0
    for b in data:
        crc ^= (b << 8)
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def make_packet(seq, payload):
    head = SOH if len(payload) == 128 else STX
    pkt = bytes([head, seq & 0xFF, (0xFF - seq) & 0xFF]) + payload
    return pkt + crc16(payload).to_bytes(2, "big")


class YModemSender:
    def __init__(self, ser, verbose=False):
        self.ser = ser
        self.verbose = verbose

    def send_raw(self, data):
        self.ser.write(data)
        self.ser.flush()

    def read_byte(self, timeout=0.2):
        self.ser.timeout = timeout
        b = self.ser.read(1)
        return b[0] if b else None

    def wait_initial_c(self, timeout=12):
        end = time.time() + timeout
        while time.time() < end:
            if self.read_byte(0.2) == CRC_C:
                return True
        return False

    def wait_control(self, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            v = self.read_byte(min(0.2, max(0.01, end - time.time())))
            if v in (ACK, NAK, CAN, CRC_C):
                return v
        return None

    def wait_for_c(self, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            v = self.read_byte(min(0.2, max(0.01, end - time.time())))
            if v == CRC_C:
                return True
            if v == CAN:
                return False
        return False

    def wait_for_text(self, needle, timeout=10.0):
        buf = bytearray()
        end = time.time() + timeout
        while time.time() < end:
            b = self.read_byte(0.2)
            if b is not None:
                buf.append(b)
                if needle in buf:
                    return True
        return False

    def send_packet(self, pkt, label, retries=10):
        for attempt in range(1, retries + 1):
            self.send_raw(pkt)
            v = self.wait_control(5.0)
            if v == ACK:
                return True
            if v == CAN:
                print("Remote cancelled during %s" % label, file=sys.stderr)
                return False
            if self.verbose:
                print("Retry %s (%d): control=%s" %
                      (label, attempt, "timeout" if v is None else hex(v)),
                      file=sys.stderr)
        return False

    def send_file(self, path):
        data = open(path, "rb").read()
        size = len(data)
        name = os.path.basename(path).encode("ascii", "replace")[:100]
        header = (name + b"\0" + str(size).encode("ascii") + b" " +
                  b"0" * 64)[:128].ljust(128, b"\0")
        if not self.send_packet(make_packet(0, header), "header"):
            return False
        seq = 1
        off = 0
        total = (size + 1023) // 1024
        block = 0
        while off < size:
            chunk = data[off:off + 1024]
            payload = chunk + b"\x1a" * (1024 - len(chunk))
            off += 1024
            block += 1
            if not self.send_packet(make_packet(seq, payload),
                                    "block %d/%d" % (block, total)):
                return False
            seq = (seq + 1) & 0xFF
            if block % 64 == 0 or block == total:
                print("  sent %d/%d blocks" % (block, total), file=sys.stderr)
        for _ in range(10):
            self.send_raw(bytes([EOT]))
            if self.wait_for_c(5.0):
                break
        else:
            print("EOT handshake failed", file=sys.stderr)
            return False
        if not self.send_packet(make_packet(0, b"\0" * 128), "final header"):
            return False
        return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port")
    ap.add_argument("image")
    ap.add_argument("mode", nargs="?", default="firmware",
                    help="firmware|auto|uboot|rawfw|fullflash|fullflash_boot")
    ap.add_argument("--baud", type=int, default=0,
                    help="optional higher YMODEM baudrate, e.g. 460800")
    ap.add_argument("--base-baud", type=int, default=BASE_BAUD)
    ap.add_argument("--noreboot", action="store_true")
    ap.add_argument("--no-ctrl-c", action="store_true",
                    help="target is already at ar7100> prompt")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    data = open(args.image, "rb").read()
    md5hex = hashlib.md5(data).hexdigest()
    switch_baud = args.baud if (args.baud and args.baud != args.base_baud) else 0
    ser = serial.Serial(args.port, args.base_baud, timeout=0.1)
    try:
        if not args.no_ctrl_c:
            ser.write(b"\x03")
            time.sleep(0.3)
            ser.write(b"\r")
        cmd = "sflash %s" % args.mode
        if switch_baud:
            cmd += " %d" % switch_baud
        cmd += " md5=%s" % md5hex
        if args.noreboot:
            cmd += " noreboot"
        print("U-Boot command: %s" % cmd, file=sys.stderr)
        ser.reset_input_buffer()
        ser.write((cmd + "\r").encode("ascii"))
        sender = YModemSender(ser, args.verbose)
        if switch_baud:
            if not sender.wait_for_text(b"press ENTER", 15.0):
                sys.exit("Target did not announce baudrate switch")
            ser.baudrate = switch_baud
            time.sleep(0.15)
            ser.write(b"\r")
            time.sleep(0.05)
        if not sender.wait_initial_c(12):
            tail = ser.read(4096)
            sys.exit("No YMODEM start byte 'C' from target; tail=%r" % tail[-200:])
        if not sender.send_file(args.image):
            sys.exit("YMODEM transfer failed")
        if switch_baud:
            if not sender.wait_for_text(b"press ESC", 15.0):
                sys.exit("Target did not announce baudrate restore")
            ser.baudrate = args.base_baud
            time.sleep(0.15)
            ser.write(b"\x1b")
        out = bytearray()
        end = time.time() + 900
        while time.time() < end:
            b = ser.read(4096)
            if b:
                out.extend(b)
                if (b"ar7100>" in out or b"Rebooting" in out or
                        b"has been modified" in out or b"NOT modified" in out):
                    time.sleep(0.2)
                    out.extend(ser.read(4096))
                    break
        print(out.decode("utf-8", "replace"))
        if b"Serial firmware flash completed" not in out and b"Rebooting" not in out:
            sys.exit("Target did not report successful flash")
    finally:
        ser.close()


if __name__ == "__main__":
    main()
