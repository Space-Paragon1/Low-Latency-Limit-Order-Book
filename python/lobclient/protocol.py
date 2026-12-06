"""The LOB binary protocol (see include/lob/net/Protocol.h), in pure Python.

Every message is a 4-byte header -- u16 length (header included), u8 type,
u8 reserved (0) -- followed by fixed-size little-endian fields.  Decoding is
as strict as the C++ decoder: lengths must match the type, reserved bytes
must be zero, enums must hold a defined value and text must be zero-padded,
so anything that decodes re-encodes to exactly the same bytes.

Prices are integer ticks (1 tick = 0.01): use to_ticks() / from_ticks().
"""

from __future__ import annotations

import struct
from dataclasses import dataclass
from decimal import Decimal
from enum import IntEnum
from typing import ClassVar, Dict, List, Tuple, Type, Union

HEADER_SIZE = 4
MD_PACKET_HEADER_SIZE = 16
MAX_MESSAGE_SIZE = 64

_HEADER = struct.Struct("<HBB")
_MD_PACKET_HEADER = struct.Struct("<QH6s")


class ProtocolError(ValueError):
    """Bytes that are not a valid message: the stream must be dropped."""


# ── Enums (wire values) ──────────────────────────────────────────────────────


class Side(IntEnum):
    BUY = 0
    SELL = 1


class OrdType(IntEnum):
    LIMIT = 0
    MARKET = 1


class TimeInForce(IntEnum):
    GTC = 0
    IOC = 1
    FOK = 2
    POST_ONLY = 3
    GTD = 4


class StpMode(IntEnum):
    NONE = 0
    CANCEL_RESTING = 1
    CANCEL_AGGRESSOR = 2
    CANCEL_BOTH = 3


class RejectReason(IntEnum):
    NONE = 0
    INVALID_QUANTITY = 1
    INVALID_PRICE = 2
    INVALID_TIME_IN_FORCE = 3
    DUPLICATE_ORDER_ID = 4
    UNKNOWN_ORDER = 5
    POST_ONLY_WOULD_CROSS = 6
    INVALID_DISPLAY_QUANTITY = 7
    INVALID_EXPIRE_TIME = 8
    INVALID_TICK_SIZE = 9
    INVALID_LOT_SIZE = 10
    UNKNOWN_SYMBOL = 11
    PRICE_OUT_OF_BAND = 12
    MARKET_HALTED = 13
    NOT_AUTHORIZED = 14
    RATE_LIMITED = 15
    RISK_QTY_LIMIT = 16
    RISK_NOTIONAL_LIMIT = 17
    RISK_OPEN_ORDERS_LIMIT = 18


class TradingStatus(IntEnum):
    TRADING = 0
    HALTED = 1


class HaltReason(IntEnum):
    NONE = 0
    ADMIN = 1
    CIRCUIT_BREAKER = 2


class Liquidity(IntEnum):
    ADDED = ord("A")
    REMOVED = ord("R")


class CancelReason(IntEnum):
    USER = ord("U")  # client request
    NOT_RESTED = ord("I")  # IOC/FOK/market remainder, or aggressor killed by STP
    SELF_TRADE = ord("S")  # resting order removed by self-trade prevention
    DISCONNECT = ord("D")  # cancel-on-disconnect (also gateway restart)
    EXPIRED = ord("E")  # GTD expiry reached


class LogonRejectReason(IntEnum):
    BAD_CREDENTIALS = ord("C")
    NOT_LOGGED_IN = ord("N")
    ALREADY_LOGGED_IN = ord("A")
    TIMEOUT = ord("T")


class AdminAction(IntEnum):
    HALT = ord("H")
    RESUME = ord("R")


# ── Field codecs ─────────────────────────────────────────────────────────────


class _Int:
    def __init__(self, fmt: str) -> None:
        self.fmt = fmt


U32 = _Int("I")
U64 = _Int("Q")
I64 = _Int("q")


class _Text:
    """Zero-padded text: `printable` -> 0x21-0x7e only (credentials),
    otherwise any byte but NUL (symbols, which must not be empty)."""

    def __init__(self, size: int, printable: bool, allow_empty: bool) -> None:
        self.size = size
        self.fmt = f"{size}s"
        self.printable = printable
        self.allow_empty = allow_empty

    def encode(self, value: str) -> bytes:
        raw = value.encode("ascii") if self.printable else value.encode("latin-1")
        self.check(raw)
        return raw

    def decode(self, raw: bytes) -> str:
        text = raw.rstrip(b"\0")
        self.check(text)  # a NUL left inside means text after the padding
        return text.decode("latin-1")

    def check(self, raw: bytes) -> None:
        if len(raw) > self.size or (not raw and not self.allow_empty):
            raise ProtocolError(f"text must be {0 if self.allow_empty else 1}-{self.size} characters")
        if b"\0" in raw or (self.printable and any(c < 0x21 or c > 0x7E for c in raw)):
            raise ProtocolError("text holds a character it may not")


SYMBOL = _Text(16, printable=False, allow_empty=False)
USER = _Text(16, printable=True, allow_empty=True)
TOKEN = _Text(32, printable=True, allow_empty=True)

_Codec = Union[_Int, _Text, Type[IntEnum]]


def _fmt(codec: _Codec) -> str:
    return "B" if isinstance(codec, type) else codec.fmt  # enums are one byte


# ── Messages ─────────────────────────────────────────────────────────────────


class Message:
    """Base of every message.  Subclasses are dataclasses that declare TYPE
    (the type byte) and WIRE (field names and codecs, in wire order)."""

    TYPE: ClassVar[int]
    WIRE: ClassVar[Tuple[Tuple[str, _Codec], ...]]
    _struct: ClassVar[struct.Struct]

    def __init_subclass__(cls, **kwargs: object) -> None:
        super().__init_subclass__(**kwargs)
        cls._struct = struct.Struct("<" + "".join(_fmt(c) for _, c in cls.WIRE))

    @classmethod
    def size(cls) -> int:
        return HEADER_SIZE + cls._struct.size

    def encode(self) -> bytes:
        values = []
        for name, codec in self.WIRE:
            v = getattr(self, name)
            if isinstance(codec, _Text):
                values.append(codec.encode(v))
            elif isinstance(codec, type):
                values.append(int(codec(v)))
            else:
                values.append(int(v))
        try:
            body = self._struct.pack(*values)
        except struct.error as e:
            raise ProtocolError(f"{type(self).__name__}: {e}") from None
        return _HEADER.pack(self.size(), self.TYPE, 0) + body

    @classmethod
    def decode_body(cls, body: bytes) -> "Message":
        values = cls._struct.unpack(body)
        kwargs = {}
        for (name, codec), v in zip(cls.WIRE, values):
            if isinstance(codec, _Text):
                kwargs[name] = codec.decode(v)
            elif isinstance(codec, type):
                try:
                    kwargs[name] = codec(v)
                except ValueError:
                    raise ProtocolError(f"{cls.__name__}.{name}: undefined value {v}") from None
            else:
                kwargs[name] = v
        return cls(**kwargs)


# Client -> gateway


@dataclass
class Logon(Message):
    user: str = ""
    token: str = ""
    owner: int = 0  # without a users file only: participant id (0 = the session id)
    TYPE: ClassVar[int] = ord("L")
    WIRE: ClassVar = (("user", USER), ("token", TOKEN), ("owner", U32))


@dataclass
class NewOrder(Message):
    cl_ord_id: int
    symbol: str
    side: Side
    qty: int
    price: int = 0  # ticks; ignored for market orders
    ord_type: OrdType = OrdType.LIMIT
    tif: TimeInForce = TimeInForce.GTC
    stp: StpMode = StpMode.NONE
    display_qty: int = 0  # iceberg: visible quantity (0 = all)
    expire_time: int = 0  # GTD: ns since the Unix epoch (gateway clock)
    TYPE: ClassVar[int] = ord("N")
    WIRE: ClassVar = (
        ("cl_ord_id", U64), ("symbol", SYMBOL), ("side", Side), ("ord_type", OrdType),
        ("tif", TimeInForce), ("stp", StpMode), ("price", I64), ("qty", U64),
        ("display_qty", U64), ("expire_time", U64),
    )


@dataclass
class Cancel(Message):
    cl_ord_id: int
    TYPE: ClassVar[int] = ord("X")
    WIRE: ClassVar = (("cl_ord_id", U64),)


@dataclass
class Replace(Message):
    orig_cl_ord_id: int
    new_cl_ord_id: int
    price: int
    qty: int
    TYPE: ClassVar[int] = ord("R")
    WIRE: ClassVar = (("orig_cl_ord_id", U64), ("new_cl_ord_id", U64), ("price", I64), ("qty", U64))


@dataclass
class Admin(Message):
    symbol: str
    action: AdminAction
    TYPE: ClassVar[int] = ord("H")
    WIRE: ClassVar = (("symbol", SYMBOL), ("action", AdminAction))


# Gateway -> client


@dataclass
class LogonAck(Message):
    session_id: int
    owner: int
    TYPE: ClassVar[int] = ord("l")
    WIRE: ClassVar = (("session_id", U32), ("owner", U32))


@dataclass
class LogonRejected(Message):
    reason: LogonRejectReason
    TYPE: ClassVar[int] = ord("j")
    WIRE: ClassVar = (("reason", LogonRejectReason),)


@dataclass
class AdminAck(Message):
    symbol: str
    action: AdminAction
    reason: RejectReason
    status: TradingStatus
    TYPE: ClassVar[int] = ord("h")
    WIRE: ClassVar = (("symbol", SYMBOL), ("action", AdminAction), ("reason", RejectReason),
                      ("status", TradingStatus))


@dataclass
class Accepted(Message):
    cl_ord_id: int
    order_id: int
    qty: int
    timestamp: int
    TYPE: ClassVar[int] = ord("A")
    WIRE: ClassVar = (("cl_ord_id", U64), ("order_id", U64), ("qty", U64), ("timestamp", U64))


@dataclass
class Rejected(Message):
    cl_ord_id: int
    reason: RejectReason
    TYPE: ClassVar[int] = ord("J")
    WIRE: ClassVar = (("cl_ord_id", U64), ("reason", RejectReason))


@dataclass
class Executed(Message):
    cl_ord_id: int
    match_id: int
    price: int
    qty: int
    leaves_qty: int
    liquidity: Liquidity
    TYPE: ClassVar[int] = ord("E")
    WIRE: ClassVar = (("cl_ord_id", U64), ("match_id", U64), ("price", I64), ("qty", U64),
                      ("leaves_qty", U64), ("liquidity", Liquidity))


@dataclass
class Cancelled(Message):
    cl_ord_id: int
    qty: int  # quantity removed
    reason: CancelReason
    TYPE: ClassVar[int] = ord("C")
    WIRE: ClassVar = (("cl_ord_id", U64), ("qty", U64), ("reason", CancelReason))


@dataclass
class Replaced(Message):
    orig_cl_ord_id: int
    new_cl_ord_id: int
    order_id: int
    qty: int
    TYPE: ClassVar[int] = ord("U")
    WIRE: ClassVar = (("orig_cl_ord_id", U64), ("new_cl_ord_id", U64), ("order_id", U64), ("qty", U64))


@dataclass
class CancelRejected(Message):
    cl_ord_id: int
    reason: RejectReason
    TYPE: ClassVar[int] = ord("K")
    WIRE: ClassVar = (("cl_ord_id", U64), ("reason", RejectReason))


# Market data


@dataclass
class MdTrade(Message):
    timestamp: int
    symbol: str
    price: int
    qty: int
    aggressor: Side
    match_id: int
    TYPE: ClassVar[int] = ord("t")
    WIRE: ClassVar = (("timestamp", U64), ("symbol", SYMBOL), ("price", I64), ("qty", U64),
                      ("aggressor", Side), ("match_id", U64))


@dataclass
class MdTob(Message):
    timestamp: int
    symbol: str
    bid_price: int
    bid_qty: int  # 0: no bids
    ask_price: int
    ask_qty: int  # 0: no asks
    TYPE: ClassVar[int] = ord("q")
    WIRE: ClassVar = (("timestamp", U64), ("symbol", SYMBOL), ("bid_price", I64), ("bid_qty", U64),
                      ("ask_price", I64), ("ask_qty", U64))


@dataclass
class MdStatus(Message):
    timestamp: int
    symbol: str
    status: TradingStatus
    reason: HaltReason
    TYPE: ClassVar[int] = ord("s")
    WIRE: ClassVar = (("timestamp", U64), ("symbol", SYMBOL), ("status", TradingStatus),
                      ("reason", HaltReason))


def _registry(*classes: Type[Message]) -> Dict[int, Type[Message]]:
    return {c.TYPE: c for c in classes}


CLIENT_MESSAGES = _registry(Logon, NewOrder, Cancel, Replace, Admin)
SERVER_MESSAGES = _registry(LogonAck, LogonRejected, AdminAck, Accepted, Rejected, Executed, Cancelled,
                            Replaced, CancelRejected)
MD_MESSAGES = _registry(MdTrade, MdTob, MdStatus)
_ALL_MESSAGES = {**CLIENT_MESSAGES, **SERVER_MESSAGES, **MD_MESSAGES}


# ── Decoding ─────────────────────────────────────────────────────────────────


def decode_message(buf: bytes, registry: Dict[int, Type[Message]]) -> Tuple[Union[Message, None], int]:
    """Decodes the message at the front of a stream.

    Returns (message, its length), or (None, 0) if more bytes are needed.
    Raises ProtocolError if the stream is corrupt: an unknown type, a type
    not in `registry` (e.g. a client message on a server stream), a length
    that does not match the type, a non-zero reserved byte or a bad field.
    """
    if len(buf) < HEADER_SIZE:
        return None, 0
    length, type_, reserved = _HEADER.unpack_from(buf)
    cls = _ALL_MESSAGES.get(type_)
    if cls is None or length != cls.size() or reserved != 0:
        raise ProtocolError(f"bad header: length {length}, type {type_:#04x}, reserved {reserved}")
    if len(buf) < length:
        return None, 0
    if type_ not in registry:
        raise ProtocolError(f"unexpected {cls.__name__} on this stream")
    return cls.decode_body(bytes(buf[HEADER_SIZE:length])), length


def decode_packet(datagram: bytes) -> Tuple[int, List[Message]]:
    """Decodes a market data datagram: (sequence number of its first
    message, its messages).  Raises ProtocolError if malformed."""
    if len(datagram) < MD_PACKET_HEADER_SIZE:
        raise ProtocolError("datagram shorter than the packet header")
    seq, count, reserved = _MD_PACKET_HEADER.unpack_from(datagram)
    if reserved != bytes(6):
        raise ProtocolError("packet header reserved bytes are not zero")
    msgs: List[Message] = []
    off = MD_PACKET_HEADER_SIZE
    for _ in range(count):
        msg, n = decode_message(datagram[off:], MD_MESSAGES)
        if msg is None:
            raise ProtocolError("datagram ends inside a message")
        msgs.append(msg)
        off += n
    if off != len(datagram):
        raise ProtocolError("datagram holds more than its message count")
    return seq, msgs


def encode_packet(seq: int, msgs: List[Message]) -> bytes:
    """Builds a market data datagram (for tests and tools)."""
    return _MD_PACKET_HEADER.pack(seq, len(msgs), bytes(6)) + b"".join(m.encode() for m in msgs)


# ── Prices ───────────────────────────────────────────────────────────────────


def to_ticks(price: Union[str, Decimal, int]) -> int:
    """'150.25' -> 15025.  Raises ValueError for more than two decimals."""
    d = Decimal(str(price)) * 100
    if d != d.to_integral_value():
        raise ValueError(f"{price} is not a whole number of 0.01 ticks")
    return int(d)


def from_ticks(ticks: int) -> Decimal:
    """15025 -> Decimal('150.25')."""
    return Decimal(ticks).scaleb(-2)
