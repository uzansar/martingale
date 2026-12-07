"""FastAPI REST & WebSocket gateway bridging the C++20 martingale_server daemon."""

from __future__ import annotations

import os
from collections.abc import AsyncIterator
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any, Literal
from uuid import uuid4

from fastapi import FastAPI, HTTPException, WebSocket, WebSocketDisconnect
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel, Field, model_validator

from server.engine_bridge import ExchangeBridge

PROJECT_ROOT = Path(__file__).resolve().parent.parent


class OrderRequest(BaseModel):
    side: Literal["BUY", "SELL"]
    order_type: Literal["LIMIT", "MARKET"]
    price: int | None = None
    qty: int = Field(gt=0)
    client_order_id: str | None = None
    session_id: str = "default"

    @model_validator(mode="after")
    def validate_limit_price(self) -> OrderRequest:
        if self.order_type == "LIMIT" and (self.price is None or self.price <= 0):
            raise ValueError("LIMIT orders require positive integer price in ticks")
        return self


class CancelRequest(BaseModel):
    order_id: int = Field(gt=0)
    session_id: str = "default"


class RegimeRequest(BaseModel):
    regime: Literal["calm", "flash_crash", "whale_order", "liquidity_drought"]


def create_app(
    wal_path: Path | None = None,
    tick_ms: int | None = None,
    seed: int | None = None,
    depth: int | None = None,
) -> FastAPI:
    resolved_wal = wal_path or (
        Path(os.environ["MARTINGALE_WAL_PATH"]) if os.environ.get("MARTINGALE_WAL_PATH") else None
    )
    resolved_tick = tick_ms if tick_ms is not None else int(os.environ.get("MARTINGALE_TICK_MS", "100"))
    resolved_seed = seed if seed is not None else int(os.environ.get("MARTINGALE_SEED", "2026"))
    resolved_depth = depth if depth is not None else int(os.environ.get("MARTINGALE_DEPTH", "10"))

    bridge = ExchangeBridge(
        wal_path=resolved_wal,
        tick_ms=resolved_tick,
        seed=resolved_seed,
        depth=resolved_depth,
    )

    @asynccontextmanager
    async def lifespan(fastapi_app: FastAPI) -> AsyncIterator[None]:
        fastapi_app.state.bridge = bridge
        await bridge.start()
        try:
            yield
        finally:
            await bridge.stop()

    fastapi_app = FastAPI(
        title="Martingale Exchange Gateway",
        version="0.2.0",
        lifespan=lifespan,
    )
    fastapi_app.state.bridge = bridge

    @fastapi_app.get("/api/health")
    async def health() -> dict[str, Any]:
        snap = bridge.latest_snapshot or {}
        stats = bridge.latest_stats or {}
        return {
            "status": "ok" if bridge.is_running else "degraded",
            "engine_running": bridge.is_running,
            "sequence": int(snap.get("sequence", stats.get("sequence", 0))),
            "regime": str(snap.get("regime", stats.get("regime", "calm"))),
        }

    @fastapi_app.get("/api/state")
    async def get_state(session_id: str = "default") -> dict[str, Any]:
        return {
            "book_snapshot": bridge.latest_snapshot,
            "stats": bridge.latest_stats,
            "recent_trades": list(bridge.recent_trades),
            "portfolio": bridge.portfolio.snapshot(session_id, bridge.current_mid_ticks()),
        }

    @fastapi_app.post("/api/order")
    async def submit_order(req: OrderRequest) -> dict[str, Any]:
        ok, reason_msg = bridge.portfolio.check_buying_power(
            req.session_id,
            req.side,
            req.order_type,
            req.price,
            req.qty,
            bridge.current_mid_ticks(),
        )
        if not ok:
            raise HTTPException(
                status_code=400,
                detail={
                    "accepted": False,
                    "reason": "InsufficientBuyingPower",
                    "message": reason_msg,
                },
            )

        client_order_id = req.client_order_id or f"ord-{uuid4().hex[:10]}"
        bridge.portfolio.register_pending_order(
            client_order_id=client_order_id,
            session_id=req.session_id,
            side=req.side,
            order_type=req.order_type,
            price=req.price,
            qty=req.qty,
        )
        cmd: dict[str, Any] = {
            "cmd": "submit_order",
            "side": req.side,
            "order_type": req.order_type,
            "qty": req.qty,
            "client_order_id": client_order_id,
        }
        if req.order_type == "LIMIT":
            cmd["price"] = req.price

        try:
            resp = await bridge.send_command(
                cmd, wait_for=("ack", "reject"), wait_for_snapshot_after_ack=True
            )
        except Exception:
            bridge.portfolio.on_order_rejected(client_order_id)
            raise
        if resp.get("type") == "reject":
            bridge.portfolio.on_order_rejected(client_order_id)
            raise HTTPException(
                status_code=400,
                detail={
                    "accepted": False,
                    "reason": resp.get("reason", "Rejected"),
                    "client_order_id": client_order_id,
                },
            )

        return {
            "accepted": True,
            "ack": resp,
            "portfolio": bridge.portfolio.snapshot(req.session_id, bridge.current_mid_ticks()),
        }

    @fastapi_app.post("/api/cancel")
    async def cancel_order(req: CancelRequest) -> dict[str, Any]:
        if not bridge.portfolio.owns_order(req.session_id, req.order_id):
            raise HTTPException(
                status_code=403,
                detail={
                    "accepted": False,
                    "reason": "Forbidden",
                    "order_id": req.order_id,
                },
            )

        resp = await bridge.send_command(
            {"cmd": "cancel_order", "order_id": req.order_id},
            wait_for=("ack", "reject"),
            wait_for_snapshot_after_ack=True,
        )
        if resp.get("type") == "reject":
            raise HTTPException(
                status_code=400,
                detail={
                    "accepted": False,
                    "reason": resp.get("reason", "Rejected"),
                    "order_id": req.order_id,
                },
            )

        return {
            "accepted": True,
            "ack": resp,
            "portfolio": bridge.portfolio.snapshot(req.session_id, bridge.current_mid_ticks()),
        }

    @fastapi_app.post("/api/regime")
    async def set_regime(req: RegimeRequest) -> dict[str, Any]:
        resp = await bridge.send_command(
            {"cmd": "set_regime", "regime": req.regime},
            wait_for=("ack", "reject"),
            wait_for_snapshot_after_ack=True,
        )
        if resp.get("type") == "reject":
            raise HTTPException(status_code=400, detail=resp)
        return {"ok": True, "regime": req.regime, "ack": resp}

    @fastapi_app.post("/api/crash-replay")
    async def crash_replay() -> dict[str, Any]:
        return await bridge.crash_and_replay()

    @fastapi_app.post("/api/reset")
    async def reset_exchange(
        session_id: str = "default", reset_exchange: bool = False
    ) -> dict[str, Any]:
        if reset_exchange:
            resp = await bridge.send_command(
                {"cmd": "reset"}, wait_for=("ack", "reject"), wait_for_snapshot_after_ack=True
            )
            bridge.portfolio.reset()
            return {
                "ok": resp.get("type") == "ack",
                "scope": "exchange",
                "ack": resp,
                "portfolio": bridge.portfolio.snapshot(session_id, bridge.current_mid_ticks()),
            }

        cancelled_count = 0
        for oid in bridge.portfolio.open_order_ids(session_id):
            resp = await bridge.send_command(
                {"cmd": "cancel_order", "order_id": oid},
                wait_for=("ack", "reject"),
                wait_for_snapshot_after_ack=True,
            )
            if resp.get("type") == "ack":
                cancelled_count += 1
        bridge.portfolio.reset_session(session_id)
        bridge.notify_portfolio(session_id)
        return {
            "ok": True,
            "scope": "session",
            "session_id": session_id,
            "cancelled_orders": cancelled_count,
            "portfolio": bridge.portfolio.snapshot(session_id, bridge.current_mid_ticks()),
        }

    @fastapi_app.websocket("/ws/market")
    async def market_ws(websocket: WebSocket, session_id: str = "default") -> None:
        await websocket.accept()
        try:
            async with bridge.subscribe(session_id) as queue:
                if bridge.latest_snapshot is not None:
                    await websocket.send_json(bridge.latest_snapshot)
                if bridge.latest_stats is not None:
                    await websocket.send_json(bridge.latest_stats)
                await websocket.send_json(
                    {
                        "type": "portfolio",
                        "session_id": session_id,
                        "portfolio": bridge.portfolio.snapshot(
                            session_id, bridge.current_mid_ticks()
                        ),
                    }
                )
                while True:
                    event = await queue.get()
                    await websocket.send_json(event)
        except WebSocketDisconnect:
            pass

    web_dir = PROJECT_ROOT / "web"
    if (web_dir / "index.html").exists():
        fastapi_app.mount("/", StaticFiles(directory=str(web_dir), html=True), name="web")

    return fastapi_app


app = create_app()
