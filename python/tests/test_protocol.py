"""Codec tests, including conformance with the C++ encoder: every message
in the committed fuzz corpus (written by the C++ code) must decode and
re-encode to exactly the same bytes."""

import enum
import os
import pathlib
import re
import unittest

from lobclient import protocol as p

ROOT = pathlib.Path(__file__).resolve().parents[2]
CORPUS = pathlib.Path(os.environ.get("LOB_FUZZ_CORPUS",
                                     pathlib.Path(__file__).resolve().parents[2] / "fuzz" / "corpus" / "protocol"))

SAMPLES = [
    p.Logon(user="alice", token="s3cr3t!", owner=7),
    p.NewOrder(cl_ord_id=1, symbol="AAPL", side=p.Side.SELL, qty=100, price=15025, tif=p.TimeInForce.GTD,
               stp=p.StpMode.CANCEL_BOTH, display_qty=10, expire_time=2**63),
    p.Cancel(2**64 - 1),
    p.Replace(1, 2, -5, 3),
    p.Admin("MSFT", p.AdminAction.RESUME),
    p.LogonAck(3, 101),
    p.LogonRejected(p.LogonRejectReason.TIMEOUT),
    p.AdminAck("MSFT", p.AdminAction.HALT, p.RejectReason.NONE, p.TradingStatus.HALTED),
    p.Accepted(1, 99, 100, 123456789),
    p.Rejected(1, p.RejectReason.RISK_OPEN_ORDERS_LIMIT),
    p.Executed(1, 5, 15025, 40, 60, p.Liquidity.REMOVED),
    p.Cancelled(1, 60, p.CancelReason.EXPIRED),
    p.Replaced(1, 2, 99, 50),
    p.CancelRejected(1, p.RejectReason.UNKNOWN_ORDER),
    p.MdTrade(1, "AAPL", 15025, 40, p.Side.BUY, 5),
    p.MdTob(1, "AAPL", 15000, 10, 15025, 60),
    p.MdStatus(1, "AAPL", p.TradingStatus.HALTED, p.HaltReason.CIRCUIT_BREAKER),
]


def registry_of(msg):
    for reg in (p.CLIENT_MESSAGES, p.SERVER_MESSAGES, p.MD_MESSAGES):
        if type(msg).TYPE in reg:
            return reg
    raise AssertionError(type(msg))


class CodecTest(unittest.TestCase):
    def test_every_message_round_trips(self):
        for msg in SAMPLES:
            with self.subTest(type(msg).__name__):
                data = msg.encode()
                self.assertEqual(len(data), type(msg).size())
                self.assertLessEqual(len(data), p.MAX_MESSAGE_SIZE)
                self.assertEqual(p.decode_message(data, registry_of(msg)), (msg, len(data)))

    def test_sizes_match_the_cpp_definitions(self):
        sizes = {p.Logon: 56, p.NewOrder: 64, p.Cancel: 12, p.Replace: 36, p.Admin: 21, p.LogonAck: 12,
                 p.LogonRejected: 5, p.AdminAck: 23, p.Accepted: 36, p.Rejected: 13, p.Executed: 45,
                 p.Cancelled: 21, p.Replaced: 36, p.CancelRejected: 13, p.MdTrade: 53, p.MdTob: 60,
                 p.MdStatus: 30}
        for cls, size in sizes.items():
            self.assertEqual(cls.size(), size, cls.__name__)

    def test_streams_decode_one_message_at_a_time(self):
        data = p.Cancel(1).encode() + p.Cancel(2).encode()
        msg, n = p.decode_message(data, p.CLIENT_MESSAGES)
        self.assertEqual((msg, n), (p.Cancel(1), 12))
        self.assertEqual(p.decode_message(data[n:], p.CLIENT_MESSAGES), (p.Cancel(2), 12))
        for cut in range(12):
            self.assertEqual(p.decode_message(data[:cut], p.CLIENT_MESSAGES), (None, 0))

    def test_decoding_is_strict(self):
        good = bytearray(p.Rejected(1, p.RejectReason.MARKET_HALTED).encode())
        cases = {
            "reserved byte": (3, 1),
            "length": (0, 14),
            "unknown type": (2, ord("?")),
            "undefined enum": (12, 200),
        }
        for name, (index, value) in cases.items():
            with self.subTest(name):
                bad = bytearray(good)
                bad[index] = value
                with self.assertRaises(p.ProtocolError):
                    p.decode_message(bytes(bad), p.SERVER_MESSAGES)
        with self.assertRaises(p.ProtocolError):  # a server message on a client stream
            p.decode_message(bytes(good), p.CLIENT_MESSAGES)

    def test_text_fields_are_canonical(self):
        data = bytearray(p.Admin("AB", p.AdminAction.HALT).encode())
        data[4 + 3] = ord("C")  # "AB\0C...": text after the padding
        with self.assertRaises(p.ProtocolError):
            p.decode_message(bytes(data), p.CLIENT_MESSAGES)
        empty = bytearray(data)
        empty[4:20] = bytes(16)  # symbols are never empty
        with self.assertRaises(p.ProtocolError):
            p.decode_message(bytes(empty), p.CLIENT_MESSAGES)
        for bad in [p.Logon(user="has space"), p.Logon(token="x" * 33), p.Admin("X" * 17, p.AdminAction.HALT),
                    p.Admin("", p.AdminAction.HALT), p.NewOrder(1, "", p.Side.BUY, 1, 1)]:
            with self.assertRaises(p.ProtocolError):
                bad.encode()

    def test_packets(self):
        msgs = [p.MdTrade(1, "AAPL", 15025, 40, p.Side.BUY, 5), p.MdTob(1, "AAPL", 0, 0, 15025, 60)]
        data = p.encode_packet(42, msgs)
        self.assertEqual(p.decode_packet(data), (42, msgs))
        self.assertEqual(p.decode_packet(p.encode_packet(7, [])), (7, []))
        bad = {
            "trailing byte": data + b"\0",
            "count too high": data[:8] + b"\3\0" + data[10:],
            "reserved byte": data[:15] + b"\1" + data[16:],
            "truncated": data[:-1],
            "order entry message": p.encode_packet(1, []) [:8] + b"\1\0" + bytes(6) + p.Cancel(1).encode(),
            "short header": bytes(15),
        }
        for name, datagram in bad.items():
            with self.subTest(name), self.assertRaises(p.ProtocolError):
                p.decode_packet(datagram)

    def test_prices(self):
        self.assertEqual(p.to_ticks("150.25"), 15025)
        self.assertEqual(p.to_ticks(3), 300)
        self.assertEqual(str(p.from_ticks(15025)), "150.25")
        with self.assertRaises(ValueError):
            p.to_ticks("1.005")


class CppConformanceTest(unittest.TestCase):
    """The C++ encoder wrote the fuzz seed corpus; Python must agree on every byte."""

    def test_corpus_decodes_and_reencodes_identically(self):
        files = sorted(CORPUS.glob("*.bin"))
        self.assertGreaterEqual(len(files), 20, f"no corpus in {CORPUS}")
        for path in files:
            data = path.read_bytes()
            with self.subTest(path.name):
                if path.name.startswith("md_"):
                    seq, msgs = p.decode_packet(data)
                    self.assertEqual(p.encode_packet(seq, msgs), data)
                    continue
                registry = p.CLIENT_MESSAGES if path.name.startswith("c_") else p.SERVER_MESSAGES
                off, again = 0, b""
                while off < len(data):
                    msg, n = p.decode_message(data[off:], registry)
                    self.assertIsNotNone(msg, "truncated message")
                    again += msg.encode()
                    off += n
                self.assertEqual(again, data)


class SpecTest(unittest.TestCase):
    """docs/PROTOCOL.md agrees with the codec (and so, through the
    conformance test, with the C++ definitions): every message's type byte,
    length and field layout, every enum value and every reject reason."""

    @classmethod
    def setUpClass(cls):
        cls.spec = (ROOT / "docs" / "PROTOCOL.md").read_text()

    @staticmethod
    def layout(cls):
        """[(offset, size, field name, type)] from the codec."""
        rows, off = [], p.HEADER_SIZE
        for name, codec in cls.WIRE:
            if isinstance(codec, p._Text):
                size, typ = codec.size, f"text[{codec.size}]"
            elif isinstance(codec, type):
                size, typ = 1, "u8"
            else:
                size, typ = struct_size(codec.fmt), {"I": "u32", "Q": "u64", "q": "i64"}[codec.fmt]
            rows.append((off, size, name, typ))
            off += size
        return rows

    def test_message_layouts(self):
        sections = re.findall(r"^#### (\w+) `(.)`\n\n(\d+) bytes[\s\S]*?\n\n((?:\|.*\n)+)", self.spec, re.M)
        messages = {**p.CLIENT_MESSAGES, **p.SERVER_MESSAGES, **p.MD_MESSAGES}
        self.assertEqual(sorted(name for name, *_ in sections), sorted(c.__name__ for c in messages.values()))
        for name, type_char, size, table in sections:
            cls = messages[ord(type_char)]
            with self.subTest(name):
                self.assertEqual((cls.__name__, cls.size()), (name, int(size)))
                rows = [[c.strip() for c in line.strip("|").split("|")] for line in table.splitlines()[2:]]
                documented = [(int(r[0]), int(r[1]), r[2].strip("`"), r[3].split()[0]) for r in rows]
                self.assertEqual(documented, self.layout(cls))

    def test_length_table(self):
        rows = re.findall(r"^\| [^|]*\| `(.)` \| \[(\w+)\]\(#[^)]*\) \| (\d+) \|$", self.spec, re.M)
        messages = {**p.CLIENT_MESSAGES, **p.SERVER_MESSAGES, **p.MD_MESSAGES}
        self.assertEqual(len(rows), len(messages))
        for type_char, name, size in rows:
            self.assertEqual((messages[ord(type_char)].__name__, messages[ord(type_char)].size()), (name, int(size)))

    def test_enumerations(self):
        section = self.spec.split("## 7. Enumerations")[1].split("## 8.")[0]
        rows = dict(re.findall(r"^\| (\w+) \| (.+) \|$", section, re.M))
        enums = [p.Side, p.OrdType, p.TimeInForce, p.StpMode, p.TradingStatus, p.HaltReason, p.Liquidity,
                 p.CancelReason, p.LogonRejectReason, p.AdminAction]
        self.assertEqual(set(rows) - {"Enum"}, {e.__name__ for e in enums})
        for e in enums:
            with self.subTest(e.__name__):
                pairs = re.findall(r"`(\d+|'.')`(?: \((\d+)\))? (\w+)", rows[e.__name__])
                documented = {name: int(paren or num) for num, paren, name in pairs}
                self.assertEqual(documented, {m.name: m.value for m in e})
                for num, paren, name in pairs:  # a quoted letter matches its code
                    if paren:
                        self.assertEqual(ord(num[1]), int(paren), name)

    def test_reject_reasons(self):
        section = self.spec.split("## 8. Reject reasons")[1].split("## 9.")[0]
        documented = {name: int(v) for v, name in re.findall(r"^\| (\d+) \| `(\w+)` \|", section, re.M)}
        self.assertEqual(documented, {m.name: m.value for m in p.RejectReason})


def struct_size(fmt):
    import struct
    return struct.calcsize("<" + fmt)


if __name__ == "__main__":
    unittest.main()
