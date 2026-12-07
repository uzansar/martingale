"""Per-session paper-trading portfolio and open-order tracker."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any

INITIAL_CASH: float = 100_000.0
TICK_SIZE: float = 0.01


@dataclass
class PaperAccount:
    """Tracks cash, position, average entry price, realized PnL, and open orders."""

    session_id: str = "default"
    cash: float = INITIAL_CASH
    position: int = 0
    avg_entry_price: float = 0.0
    realized_pnl: float = 0.0
    open_orders: dict[int, dict[str, Any]] = field(default_factory=dict)
    recent_fills: list[dict[str, Any]] = field(default_factory=list)

    def on_order_accepted(
        self,
        order_id: int,
        client_order_id: str,
        side: str,
        order_type: str,
        price: int | None,
        qty: int,
        status: str,
    ) -> None:
        if status in ("New", "PartiallyFilled"):
            self.open_orders[order_id] = {
                "order_id": order_id,
                "client_order_id": client_order_id,
                "side": side.upper(),
                "order_type": order_type.upper(),
                "price": price,
                "qty": qty,
                "remaining_qty": qty,
                "status": status,
            }

    def on_order_cancelled(self, order_id: int) -> None:
        self.open_orders.pop(order_id, None)

    def on_user_fill(self, fill_event: dict[str, Any]) -> None:
        order_id = int(fill_event["order_id"])
        side = str(fill_event["side"]).upper()
        price_ticks = int(fill_event["price"])
        qty = int(fill_event["qty"])
        remaining_qty = int(fill_event.get("remaining_qty", 0))
        fill_price = price_ticks * TICK_SIZE

        if side == "BUY":
            self.cash -= fill_price * qty
            if self.position >= 0:
                new_pos = self.position + qty
                self.avg_entry_price = (
                    (self.position * self.avg_entry_price + qty * fill_price) / new_pos
                    if new_pos > 0
                    else 0.0
                )
                self.position = new_pos
            else:
                closed = min(-self.position, qty)
                self.realized_pnl += (self.avg_entry_price - fill_price) * closed
                self.position += qty
                if self.position == 0:
                    self.avg_entry_price = 0.0
                elif self.position > 0:
                    self.avg_entry_price = fill_price
        else:
            self.cash += fill_price * qty
            if self.position <= 0:
                short_pos = -self.position
                new_short = short_pos + qty
                self.avg_entry_price = (
                    (short_pos * self.avg_entry_price + qty * fill_price) / new_short
                    if new_short > 0
                    else 0.0
                )
                self.position = -new_short
            else:
                closed = min(self.position, qty)
                self.realized_pnl += (fill_price - self.avg_entry_price) * closed
                self.position -= qty
                if self.position == 0:
                    self.avg_entry_price = 0.0
                elif self.position < 0:
                    self.avg_entry_price = fill_price

        if remaining_qty > 0 and order_id in self.open_orders:
            self.open_orders[order_id]["remaining_qty"] = remaining_qty
            self.open_orders[order_id]["status"] = "PartiallyFilled"
        else:
            self.open_orders.pop(order_id, None)

        self.recent_fills.append(
            {
                "order_id": order_id,
                "client_order_id": fill_event.get("client_order_id", ""),
                "side": side,
                "price": price_ticks,
                "price_dollars": round(fill_price, 2),
                "qty": qty,
                "remaining_qty": remaining_qty,
                "trade_id": fill_event.get("trade_id"),
                "sequence": fill_event.get("sequence"),
                "timestamp": fill_event.get("timestamp"),
            }
        )
        if len(self.recent_fills) > 50:
            self.recent_fills = self.recent_fills[-50:]

    def snapshot(self, mid_ticks: int | None) -> dict[str, Any]:
        mark_price = (mid_ticks * TICK_SIZE) if mid_ticks is not None else self.avg_entry_price
        if self.position > 0:
            unrealized_pnl = (mark_price - self.avg_entry_price) * self.position
        elif self.position < 0:
            unrealized_pnl = (self.avg_entry_price - mark_price) * (-self.position)
        else:
            unrealized_pnl = 0.0
        equity = self.cash + self.position * mark_price
        reserved_buy_cash = sum(
            (int(o["price"]) * TICK_SIZE) * int(o["remaining_qty"])
            for o in self.open_orders.values()
            if o["side"] == "BUY" and o.get("price") is not None
        )

        return {
            "session_id": self.session_id,
            "cash": round(self.cash, 2),
            "buying_power": round(max(0.0, self.cash - reserved_buy_cash), 2),
            "position": self.position,
            "avg_entry_price": round(self.avg_entry_price, 4),
            "mark_price": round(mark_price, 4),
            "realized_pnl": round(self.realized_pnl, 2),
            "unrealized_pnl": round(unrealized_pnl, 2),
            "equity": round(equity, 2),
            "open_orders": list(self.open_orders.values()),
            "recent_fills": list(self.recent_fills),
        }


class PortfolioManager:
    """Manages per-session PaperAccount state across REST and WebSocket events."""

    def __init__(self) -> None:
        self._accounts: dict[str, PaperAccount] = {}
        self._order_sessions: dict[int, str] = {}
        self._pending_meta: dict[str, dict[str, Any]] = {}

    def register_pending_order(
        self,
        client_order_id: str,
        session_id: str,
        side: str,
        order_type: str,
        price: int | None,
        qty: int,
    ) -> None:
        self._pending_meta[client_order_id] = {
            "session_id": session_id,
            "side": side,
            "order_type": order_type,
            "price": price,
            "qty": qty,
        }

    def owns_order(self, session_id: str, order_id: int) -> bool:
        return self._order_sessions.get(order_id) == session_id

    def open_order_ids(self, session_id: str) -> list[int]:
        return list(self.get_account(session_id).open_orders.keys())

    def check_buying_power(
        self,
        session_id: str,
        side: str,
        order_type: str,
        price: int | None,
        qty: int,
        mid_ticks: int | None = None,
    ) -> tuple[bool, str]:
        account = self.get_account(session_id)
        if order_type == "LIMIT" and price is not None:
            est_price = price * TICK_SIZE
        elif mid_ticks is not None and mid_ticks > 0:
            est_price = mid_ticks * TICK_SIZE
        else:
            est_price = 100.0

        if side == "BUY":
            reserved_buy_cash = sum(
                (int(o["price"]) * TICK_SIZE) * int(o["remaining_qty"])
                for o in account.open_orders.values()
                if o["side"] == "BUY" and o.get("price") is not None
            )
            available_cash = account.cash - reserved_buy_cash
            required = est_price * qty
            if required > available_cash + 1e-9:
                return (
                    False,
                    f"Insufficient buying power: need ${required:,.2f}, "
                    f"available ${max(0.0, available_cash):,.2f}",
                )
            return True, ""

        reserved_sell_qty = sum(
            int(o["remaining_qty"])
            for o in account.open_orders.values()
            if o["side"] == "SELL"
        )
        projected_pos = account.position - reserved_sell_qty - qty
        if projected_pos < 0:
            mark_price = (mid_ticks * TICK_SIZE) if mid_ticks is not None else est_price
            equity = account.cash + account.position * mark_price
            short_notional = abs(projected_pos) * est_price
            if short_notional > max(0.0, equity) + 1e-9:
                return (
                    False,
                    f"Insufficient margin for short exposure: projected ${short_notional:,.2f}, "
                    f"equity ${max(0.0, equity):,.2f}",
                )
        return True, ""

    def on_order_ack(self, ack_event: dict[str, Any]) -> str | None:
        cmd = str(ack_event.get("cmd", ""))
        order_id = int(ack_event.get("order_id", 0))
        if cmd == "submit_order" and order_id > 0:
            cid = str(ack_event.get("client_order_id", ""))
            meta = self._pending_meta.pop(cid, None)
            if meta is None:
                return None
            sid = str(meta["session_id"])
            self.on_order_accepted(
                session_id=sid,
                order_id=order_id,
                client_order_id=cid,
                side=str(meta["side"]),
                order_type=str(meta["order_type"]),
                price=meta["price"],
                qty=int(meta["qty"]),
                status=str(ack_event.get("status", "New")),
            )
            return sid
        elif cmd == "cancel_order" and order_id > 0:
            sid = self._order_sessions.get(order_id)
            self.on_order_cancelled(order_id)
            return sid
        return None

    def on_order_rejected(self, client_order_id: str) -> str | None:
        if client_order_id:
            meta = self._pending_meta.pop(client_order_id, None)
            if meta is not None:
                return str(meta["session_id"])
        return None

    def get_account(self, session_id: str = "default") -> PaperAccount:
        if session_id not in self._accounts:
            self._accounts[session_id] = PaperAccount(session_id=session_id)
        return self._accounts[session_id]

    def on_order_accepted(
        self,
        session_id: str,
        order_id: int,
        client_order_id: str,
        side: str,
        order_type: str,
        price: int | None,
        qty: int,
        status: str,
    ) -> None:
        account = self.get_account(session_id)
        self._order_sessions[order_id] = session_id
        account.on_order_accepted(
            order_id=order_id,
            client_order_id=client_order_id,
            side=side,
            order_type=order_type,
            price=price,
            qty=qty,
            status=status,
        )

    def on_order_cancelled(self, order_id: int, session_id: str | None = None) -> None:
        resolved_sid = session_id or self._order_sessions.get(order_id, "default")
        self.get_account(resolved_sid).on_order_cancelled(order_id)
        self._order_sessions.pop(order_id, None)

    def on_user_fill(self, fill_event: dict[str, Any]) -> str:
        order_id = int(fill_event["order_id"])
        session_id = self._order_sessions.get(order_id, "default")
        self.get_account(session_id).on_user_fill(fill_event)
        if int(fill_event.get("remaining_qty", 0)) == 0:
            self._order_sessions.pop(order_id, None)
        return session_id

    def snapshot(self, session_id: str = "default", mid_ticks: int | None = None) -> dict[str, Any]:
        return self.get_account(session_id).snapshot(mid_ticks)

    def reset_session(self, session_id: str) -> None:
        self._accounts[session_id] = PaperAccount(session_id=session_id)
        for oid in [k for k, v in self._order_sessions.items() if v == session_id]:
            self._order_sessions.pop(oid, None)
        for cid in [k for k, v in self._pending_meta.items() if v.get("session_id") == session_id]:
            self._pending_meta.pop(cid, None)

    def reset(self) -> None:
        self._accounts.clear()
        self._order_sessions.clear()
        self._pending_meta.clear()
