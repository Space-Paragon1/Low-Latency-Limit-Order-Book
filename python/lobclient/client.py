"""Order entry (TCP) and market data (UDP) clients for lob_gateway."""

from __future__ import annotations

import select
import socket
import struct
import time
from collections import deque
from typing import Deque, Iterator, Optional, Type, TypeVar

from .protocol import (
    SERVER_MESSAGES,
    Admin,
    AdminAction,
    AdminAck,
    Cancel,
    Logon,
    LogonAck,
    LogonRejected,
    Message,
    NewOrder,
    OrdType,
    ProtocolError,
    Replace,
    Side,
    StpMode,
    TimeInForce,
    decode_message,
    decode_packet,
)

M = TypeVar("M", bound=Message)


class LogonError(Exception):
    """The gateway refused the logon (it closes the connection too)."""

    def __init__(self, rejected: LogonRejected) -> None:
        super().__init__(f"logon rejected: {rejected.reason.name}")
        self.reason = rejected.reason


class OrderEntryClient:
    """One order-entry session.

        with OrderEntryClient("127.0.0.1", 9000) as c:
            c.logon("alice", "alice-token")
            c.buy(1, "AAPL", qty=100, price=to_ticks("150.25"))
            print(c.receive())          # Accepted(...)

    receive() returns the next execution report (LogonAck, Accepted,
    Rejected, Executed, Cancelled, Replaced, CancelRejected, AdminAck,
    LogonRejected), or None if none arrives within the timeout.  It raises
    ConnectionError once the gateway has closed the session and
    ProtocolError if the gateway sends something malformed.
    """

    def __init__(self, host: str = "127.0.0.1", port: int = 9000, timeout: float = 5.0) -> None:
        self.timeout = timeout
        self._sock = socket.create_connection((host, port), timeout=timeout)
        self._sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self._buf = bytearray()
        self.session_id: Optional[int] = None
        self.owner: Optional[int] = None

    # ── Session ──────────────────────────────────────────────────────────────

    def logon(self, user: str, token: str) -> LogonAck:
        """Logs on with a users-file account; raises LogonError if refused."""
        return self._logon(Logon(user=user, token=token))

    def logon_as(self, owner: int = 0) -> LogonAck:
        """Development mode (gateway without a users file): pick the owner id
        used for self-trade prevention (0 = the session id)."""
        return self._logon(Logon(owner=owner))

    def _logon(self, msg: Logon) -> LogonAck:
        self.send(msg)
        reply = self.receive()
        if isinstance(reply, LogonRejected):
            raise LogonError(reply)
        if not isinstance(reply, LogonAck):
            raise ProtocolError(f"expected LogonAck, got {reply!r}")
        self.session_id, self.owner = reply.session_id, reply.owner
        return reply

    def close(self) -> None:
        self._sock.close()

    def __enter__(self) -> "OrderEntryClient":
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()

    # ── Requests ─────────────────────────────────────────────────────────────

    def send(self, msg: Message) -> None:
        self._sock.sendall(msg.encode())

    def send_raw(self, data: bytes) -> None:
        """Sends arbitrary bytes (for testing the gateway's input checks)."""
        self._sock.sendall(data)

    def buy(self, cl_ord_id: int, symbol: str, qty: int, price: int, **kw: object) -> None:
        """A limit buy; keywords as for new_order (tif=, stp=, display_qty=, ...)."""
        self.new_order(cl_ord_id, symbol, Side.BUY, qty, price, **kw)

    def sell(self, cl_ord_id: int, symbol: str, qty: int, price: int, **kw: object) -> None:
        self.new_order(cl_ord_id, symbol, Side.SELL, qty, price, **kw)

    def market(self, cl_ord_id: int, symbol: str, side: Side, qty: int, **kw: object) -> None:
        self.new_order(cl_ord_id, symbol, side, qty, 0, ord_type=OrdType.MARKET, **kw)

    def new_order(self, cl_ord_id: int, symbol: str, side: Side, qty: int, price: int,
                  ord_type: OrdType = OrdType.LIMIT, tif: TimeInForce = TimeInForce.GTC,
                  stp: StpMode = StpMode.NONE, display_qty: int = 0, expire_time: int = 0) -> None:
        self.send(NewOrder(cl_ord_id=cl_ord_id, symbol=symbol, side=side, qty=qty, price=price,
                           ord_type=ord_type, tif=tif, stp=stp, display_qty=display_qty,
                           expire_time=expire_time))

    def cancel(self, cl_ord_id: int) -> None:
        self.send(Cancel(cl_ord_id))

    def replace(self, orig_cl_ord_id: int, new_cl_ord_id: int, price: int, qty: int) -> None:
        self.send(Replace(orig_cl_ord_id, new_cl_ord_id, price, qty))

    def halt(self, symbol: str) -> AdminAck:
        """Admin role only: halts trading in `symbol`."""
        self.send(Admin(symbol, AdminAction.HALT))
        return self.expect(AdminAck)

    def resume(self, symbol: str) -> AdminAck:
        self.send(Admin(symbol, AdminAction.RESUME))
        return self.expect(AdminAck)

    # ── Reports ──────────────────────────────────────────────────────────────

    def receive(self, timeout: Optional[float] = None) -> Optional[Message]:
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        while True:
            msg, n = decode_message(self._buf, SERVER_MESSAGES)
            if msg is not None:
                del self._buf[:n]
                return msg
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self._sock], [], [], left)[0]:
                return None
            chunk = self._sock.recv(65536)
            if not chunk:
                raise ConnectionError("the gateway closed the session")
            self._buf += chunk

    def expect(self, cls: Type[M], timeout: Optional[float] = None) -> M:
        """The next report, which must be a `cls`."""
        msg = self.receive(timeout)
        if not isinstance(msg, cls):
            raise AssertionError(f"expected {cls.__name__}, got {msg!r}")
        return msg

    def closed_by_gateway(self, timeout: Optional[float] = None) -> bool:
        """True once the gateway has closed the session (reports before that
        are discarded); False if it is still open after the timeout."""
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        while True:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self._sock], [], [], left)[0]:
                return False
            try:
                if not self._sock.recv(65536):
                    return True
            except ConnectionResetError:
                return True


class MarketDataReceiver:
    """Receives the gateway's market data datagrams.

    Binds a UDP port (0 = any free port; see .port) and, with `group`, joins
    that multicast group.  Sequence numbers are tracked across packets:
    .gaps counts messages lost in transit.

        with MarketDataReceiver(30001) as md:
            for msg in md.messages():       # until 5 s pass without data
                print(msg)
    """

    def __init__(self, port: int = 0, host: str = "127.0.0.1", group: Optional[str] = None) -> None:
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("" if group else host, port))
        if group:
            mreq = struct.pack("4s4s", socket.inet_aton(group), socket.inet_aton("0.0.0.0"))
            self._sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
        self.port: int = self._sock.getsockname()[1]
        self.next_seq: Optional[int] = None
        self.gaps = 0
        self._pending: Deque[Message] = deque()

    def next_message(self, timeout: float = 5.0) -> Optional[Message]:
        """The next message, or None if none arrives within the timeout."""
        deadline = time.monotonic() + timeout
        while not self._pending:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self._sock], [], [], left)[0]:
                return None
            seq, msgs = decode_packet(self._sock.recv(65536))
            if self.next_seq is not None and seq > self.next_seq:
                self.gaps += seq - self.next_seq
            self.next_seq = seq + len(msgs)
            self._pending.extend(msgs)
        return self._pending.popleft()

    def next_of(self, cls: Type[M], timeout: float = 5.0) -> M:
        """The next message of type `cls`, skipping others."""
        deadline = time.monotonic() + timeout
        while True:
            msg = self.next_message(max(deadline - time.monotonic(), 0))
            if msg is None:
                raise TimeoutError(f"no {cls.__name__} within {timeout} s")
            if isinstance(msg, cls):
                return msg

    def messages(self, timeout: float = 5.0) -> Iterator[Message]:
        """Yields messages until none arrives for `timeout` seconds."""
        while True:
            msg = self.next_message(timeout)
            if msg is None:
                return
            yield msg

    def close(self) -> None:
        self._sock.close()

    def __enter__(self) -> "MarketDataReceiver":
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()
