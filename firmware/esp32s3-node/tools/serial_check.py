"""Protocol v1 conformance check for the sensor node over a serial port (no DMS needed).

Listens to heartbeats and telemetry, then exercises every command path:
Stop/Start, SetParameter (valid and out of range), unknown command, repeated Seq with
the same and with different content, and Reset. Prints PASS/FAIL per check.

    python serial_check.py COM5            # pyserial required (bundled with esptool)

The port is opened with DTR/RTS de-asserted so the board's auto-reset circuit does not
reboot or hold the chip while testing.
"""
import struct
import sys
import time
import zlib

import serial

HEADER = struct.Struct(">2sBBIHQ")  # magic, version, type, seq, payload_len, timestamp
NAMES = {1: "temperature", 2: "pressure", 3: "voltage", 4: "rpm"}


def encode(ftype, seq, payload=b""):
    head = HEADER.pack(b"\xaa\x55", 1, ftype, seq, len(payload), 0)
    body = head + payload
    return body + struct.pack(">I", zlib.crc32(body))  # zlib CRC-32 == CRC-32/ISO-HDLC


def command(cmd_id, params=()):
    payload = struct.pack(">HH", cmd_id, len(params))
    for pid, value in params:
        payload += struct.pack(">HBBI", pid, 0x02, 4, value)
    return payload


class Link:
    def __init__(self, port):
        self.ser = serial.Serial()
        self.ser.port, self.ser.baudrate, self.ser.timeout = port, 115200, 0.05
        self.ser.dtr = False
        self.ser.rts = False
        self.ser.open()
        self.buf = b""

    def frames(self, seconds):
        """Yield (type, seq, payload, t) for every valid frame received within `seconds`."""
        end = time.time() + seconds
        while time.time() < end:
            self.buf += self.ser.read(512)
            while True:
                i = self.buf.find(b"\xaa\x55")
                if i < 0:
                    self.buf = self.buf[-1:]
                    break
                self.buf = self.buf[i:]
                if len(self.buf) < 18:
                    break
                _, ver, ftype, seq, plen, _ = HEADER.unpack(self.buf[:18])
                if ver != 1 or plen > 4096:
                    self.buf = self.buf[1:]
                    continue
                if len(self.buf) < 22 + plen:
                    break
                body, crc = self.buf[:18 + plen], self.buf[18 + plen:22 + plen]
                if zlib.crc32(body) != struct.unpack(">I", crc)[0]:
                    self.buf = self.buf[1:]
                    continue
                self.buf = self.buf[22 + plen:]
                yield ftype, seq, body[18:], time.time()

    def send(self, ftype, seq, payload=b""):
        self.ser.write(encode(ftype, seq, payload))

    def request(self, seq, payload, wait=1.5):
        """Send a COMMAND and return the ACK status (None if no matching ACK)."""
        self.send(0x10, seq, payload)
        for ftype, fseq, body, _ in self.frames(wait):
            if ftype == 0x11 and fseq == seq:
                return struct.unpack(">HH", body)[1]
        return None


def decode_telemetry(payload):
    values, pos = {}, 0
    while pos + 4 <= len(payload):
        mid, vtype, vlen = struct.unpack(">HBB", payload[pos:pos + 4])
        raw = payload[pos + 4:pos + 4 + vlen]
        values[NAMES.get(mid, mid)] = struct.unpack(">f" if vtype == 1 else ">I", raw)[0]
        pos += 4 + vlen
    return values


def main(port):
    link = Link(port)
    results = []

    def check(name, ok, detail=""):
        results.append(ok)
        print(f"{'PASS' if ok else 'FAIL'}  {name}{('  ' + detail) if detail else ''}")

    def collect(seconds):
        hb, tm, last = 0, [], None
        for ftype, _, payload, t in link.frames(seconds):
            if ftype == 0x01:
                hb += 1
            elif ftype == 0x02:
                tm.append(t)
                last = decode_telemetry(payload)
        return hb, tm, last

    hb, tm, last = collect(3.5)
    check("heartbeat about once per second", 2 <= hb <= 5, f"{hb} in 3.5 s")
    check("telemetry about once per second", 2 <= len(tm) <= 5, f"{len(tm)} in 3.5 s")
    check("telemetry carries temperature, pressure, voltage",
          bool(last) and {"temperature", "pressure", "voltage"} <= last.keys(),
          ", ".join(f"{k}={v:.2f}" for k, v in (last or {}).items()))

    seq = 1000
    check("Stop acknowledged", link.request(seq, command(2)) == 0)
    hb, tm, _ = collect(2.5)
    check("no telemetry after Stop, heartbeat continues", not tm and hb >= 1, f"tm={len(tm)} hb={hb}")

    seq += 1
    check("Start acknowledged", link.request(seq, command(1)) == 0)
    seq += 1
    check("SetParameter 500 ms acknowledged", link.request(seq, command(4, [(1, 500)])) == 0)
    _, tm, _ = collect(3.0)
    gaps = [b - a for a, b in zip(tm, tm[1:])]
    avg = sum(gaps) / len(gaps) if gaps else 0
    check("telemetry period follows 500 ms", 0.35 <= avg <= 0.65, f"avg gap {avg * 1000:.0f} ms")

    seq += 1
    check("SetParameter 50 ms refused (status 2)", link.request(seq, command(4, [(1, 50)])) == 2)
    seq += 1
    check("unknown command refused (status 1)", link.request(seq, command(99)) == 1)
    seq += 1
    first = link.request(seq, command(4, [(1, 800)]))
    again = link.request(seq, command(4, [(1, 800)]))
    check("repeated Seq + same content reuses the result", first == 0 and again == 0)
    check("same Seq + different content refused", link.request(seq, command(4, [(1, 300)])) == 2)

    seq += 1
    check("Reset acknowledged", link.request(seq, command(3)) == 0)
    _, tm, _ = collect(3.5)
    gaps = [b - a for a, b in zip(tm, tm[1:])]
    avg = sum(gaps) / len(gaps) if gaps else 0
    check("Reset restores the 1000 ms period", 0.8 <= avg <= 1.2, f"avg gap {avg * 1000:.0f} ms")

    link.ser.close()
    print(f"\n{sum(results)}/{len(results)} checks passed")
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1] if len(sys.argv) > 1 else "COM5"))
