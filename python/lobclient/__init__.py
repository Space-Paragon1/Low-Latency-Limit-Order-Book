"""Python client for the LOB matching engine's gateway (standard library only).

    from lobclient import OrderEntryClient, MarketDataReceiver, Side, to_ticks

Order entry speaks the binary protocol over TCP; market data arrives as UDP
datagrams.  See protocol.py for the message types and docs/PROTOCOL.md for
the wire specification.
"""

from .client import LogonError, MarketDataReceiver, OrderEntryClient
from .protocol import (
    Accepted,
    Admin,
    AdminAck,
    AdminAction,
    Cancel,
    CancelReason,
    CancelRejected,
    Cancelled,
    Executed,
    HaltReason,
    Liquidity,
    Logon,
    LogonAck,
    LogonRejected,
    LogonRejectReason,
    MdStatus,
    MdTob,
    MdTrade,
    Message,
    NewOrder,
    OrdType,
    ProtocolError,
    Rejected,
    RejectReason,
    Replace,
    Replaced,
    Side,
    StpMode,
    TimeInForce,
    TradingStatus,
    decode_message,
    decode_packet,
    encode_packet,
    from_ticks,
    to_ticks,
)

__version__ = "3.0.0.dev0"

__all__ = [name for name in dir() if not name.startswith("_")]
