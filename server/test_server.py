"""Integration tests for the Martingale Exchange Phase 2 FastAPI WebSocket gateway."""

from __future__ import annotations

import asyncio
import logging
import sys
import time
from pathlib import Path

import pytest
from fastapi.testclient import TestClient

PROJECT_ROOT = Path(__file__).resolve().parent.parent
if str(PROJECT_ROOT) not in sys.path:
    sys.path.insert(0, str(PROJECT_ROOT))

import server.engine_bridge as engine_bridge_mod  # noqa: E402
from server.engine_bridge import ExchangeBridge  # noqa: E402
from server.main import create_app  # noqa: E402


def _make_client(tmp_path: Path, name: str = "wal.jrn") -> TestClient:
    app = create_app(wal_path=tmp_path / name, tick_ms=0, seed=2026, depth=10)
    return TestClient(app)


def test_health_and_initial_state(tmp_path: Path) -> None:
    with _make_client(tmp_path) as client:
        health = client.get("/api/health")
        assert health.status_code == 200
        body = health.json()
        assert body["status"] == "ok"
        assert body["engine_running"] is True
        assert body["regime"] == "calm"

        state = client.get("/api/state")
        assert state.status_code == 200
        s = state.json()
        assert s["book_snapshot"]["type"] == "book_snapshot"
        assert s["stats"]["type"] == "stats"
        assert s["portfolio"]["cash"] == 100_000.0
        assert s["portfolio"]["position"] == 0
        assert s["portfolio"]["open_orders"] == []


def test_rest_validation_and_order_fill_cancel_lifecycle(tmp_path: Path) -> None:
    with _make_client(tmp_path) as client:
        # Pydantic validation rejects LIMIT without positive price and qty <= 0
        bad_limit = client.post(
            "/api/order",
            json={"side": "BUY", "order_type": "LIMIT", "qty": 10},
        )
        assert bad_limit.status_code == 422

        bad_qty = client.post(
            "/api/order",
            json={"side": "BUY", "order_type": "MARKET", "qty": 0},
        )
        assert bad_qty.status_code == 422

        # Submit a resting BUY limit order at 10000 ($100.00) for 40 shares
        rest_resp = client.post(
            "/api/order",
            json={
                "side": "BUY",
                "order_type": "LIMIT",
                "price": 10000,
                "qty": 40,
                "client_order_id": "rest-1",
            },
        )
        assert rest_resp.status_code == 200
        rest_data = rest_resp.json()
        assert rest_data["accepted"] is True
        oid_1 = rest_data["ack"]["order_id"]
        assert len(rest_data["portfolio"]["open_orders"]) == 1

        # Cross 25 shares via a SELL market order -> fills against oid_1
        cross_resp = client.post(
            "/api/order",
            json={
                "side": "SELL",
                "order_type": "MARKET",
                "qty": 25,
                "client_order_id": "cross-1",
            },
        )
        assert cross_resp.status_code == 200
        assert cross_resp.json()["accepted"] is True

        # Remaining 15 shares on oid_1 can be cancelled cleanly
        cancel_resp = client.post("/api/cancel", json={"order_id": oid_1})
        assert cancel_resp.status_code == 200
        cancel_data = cancel_resp.json()
        assert cancel_data["accepted"] is True
        assert cancel_data["ack"]["status"] == "Cancelled"
        assert cancel_data["portfolio"]["open_orders"] == []


def test_regime_switching(tmp_path: Path) -> None:
    with _make_client(tmp_path) as client:
        for regime in ("flash_crash", "whale_order", "liquidity_drought", "calm"):
            resp = client.post("/api/regime", json={"regime": regime})
            assert resp.status_code == 200
            assert resp.json()["ok"] is True
            assert resp.json()["regime"] == regime

        bad_regime = client.post("/api/regime", json={"regime": "unknown"})
        assert bad_regime.status_code == 422


def test_websocket_market_stream(tmp_path: Path) -> None:
    with _make_client(tmp_path) as client:
        with client.websocket_connect("/ws/market") as ws:
            msg_snap = ws.receive_json()
            msg_stats = ws.receive_json()
            msg_port = ws.receive_json()
            assert msg_snap["type"] == "book_snapshot"
            assert msg_stats["type"] == "stats"
            assert msg_port["type"] == "portfolio"
            assert msg_port["portfolio"]["cash"] == 100_000.0

            # Submit an order and verify live event reaches the WebSocket stream
            resp = client.post(
                "/api/order",
                json={"side": "BUY", "order_type": "LIMIT", "price": 9990, "qty": 15},
            )
            assert resp.status_code == 200

            seen_types = set()
            for _ in range(3):
                evt = ws.receive_json()
                seen_types.add(evt["type"])
                if "book_snapshot" in seen_types:
                    break
            assert "book_snapshot" in seen_types


def test_crash_replay_parity(tmp_path: Path) -> None:
    with _make_client(tmp_path, name="crash_wal.jrn") as client:
        r1 = client.post(
            "/api/order",
            json={"side": "BUY", "order_type": "LIMIT", "price": 9995, "qty": 35},
        )
        assert r1.status_code == 200
        r2 = client.post(
            "/api/order",
            json={"side": "SELL", "order_type": "LIMIT", "price": 10005, "qty": 50},
        )
        assert r2.status_code == 200

        pre_state = client.get("/api/state").json()["book_snapshot"]

        replay = client.post("/api/crash-replay")
        assert replay.status_code == 200
        proof = replay.json()
        assert proof["ok"] is True
        assert proof["recovered_from_wal"] is True
        assert proof["parity"] is True
        assert proof["wal_commands_replayed"] >= 2
        assert proof["post_recovery_sequence"] == pre_state["sequence"]

        post_state = client.get("/api/state").json()["book_snapshot"]
        assert post_state["bids"] == pre_state["bids"]
        assert post_state["asks"] == pre_state["asks"]


def test_stderr_pipe_is_drained_without_deadlock(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    caplog: pytest.LogCaptureFixture,
) -> None:
    stub_script = tmp_path / "noisy_daemon.py"
    stub_script.write_text(
        "\n".join(
            [
                "import json, sys",
                'line = ("E" * 63) + "\\n"',
                "for _ in range(4096):",
                "    sys.stderr.write(line)",
                "sys.stderr.flush()",
                'snap = {"type":"book_snapshot","sequence":1,"regime":"calm","bids":[],"asks":[]}',
                'stats = {"type":"stats","sequence":1,"regime":"calm","recovered_from_wal":False}',
                "sys.stdout.write(json.dumps(snap) + '\\n')",
                "sys.stdout.write(json.dumps(stats) + '\\n')",
                "sys.stdout.flush()",
                "for raw in sys.stdin:",
                "    if raw.strip():",
                "        cmd = json.loads(raw)",
                "        reply = dict(snap)",
                '        if "req_id" in cmd:',
                '            reply["req_id"] = cmd["req_id"]',
                "        sys.stdout.write(json.dumps(reply) + '\\n')",
                "        sys.stdout.flush()",
            ]
        ),
        encoding="utf-8",
    )

    monkeypatch.setattr(
        engine_bridge_mod,
        "resolve_server_command",
        lambda **kwargs: [sys.executable, str(stub_script)],
    )

    async def _exercise() -> None:
        bridge = ExchangeBridge(wal_path=tmp_path / "wal.jrn", tick_ms=0)
        await bridge.start()
        assert bridge._stderr_task is not None
        resp = await bridge.send_command({"cmd": "snapshot"}, wait_for=("book_snapshot",))
        assert resp["type"] == "book_snapshot"
        await bridge.stop()
        assert bridge._stderr_task is None
        assert bridge._reader_task is None

    with caplog.at_level(logging.WARNING, logger="server.engine_bridge"):
        asyncio.run(_exercise())

    assert any("martingale_server stderr:" in rec.message for rec in caplog.records)


def test_crossing_order_returns_post_fill_portfolio_immediately(tmp_path: Path) -> None:
    with _make_client(tmp_path) as client:
        maker_resp = client.post(
            "/api/order",
            json={
                "side": "SELL",
                "order_type": "LIMIT",
                "price": 10000,
                "qty": 50,
                "session_id": "maker",
            },
        )
        assert maker_resp.status_code == 200
        assert maker_resp.json()["accepted"] is True

        taker_resp = client.post(
            "/api/order",
            json={
                "side": "BUY",
                "order_type": "MARKET",
                "qty": 30,
                "session_id": "taker",
            },
        )
        assert taker_resp.status_code == 200
        data = taker_resp.json()
        assert data["accepted"] is True
        portfolio = data["portfolio"]
        assert portfolio["position"] == 30
        assert portfolio["cash"] == pytest.approx(97_000.0)
        assert portfolio["open_orders"] == []
        assert len(portfolio["recent_fills"]) == 1
        assert portfolio["recent_fills"][0]["qty"] == 30


def test_snapshot_command_ignores_unsolicited_tick_snapshots(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    stub_script = tmp_path / "tick_race_daemon.py"
    stub_script.write_text(
        "\n".join(
            [
                "import json, sys",
                'init_snap = {"type":"book_snapshot","sequence":1,"regime":"calm","bids":[],"asks":[]}',
                'init_stats = {"type":"stats","sequence":1,"regime":"calm","recovered_from_wal":False}',
                "sys.stdout.write(json.dumps(init_snap) + '\\n')",
                "sys.stdout.write(json.dumps(init_stats) + '\\n')",
                "sys.stdout.flush()",
                "for raw in sys.stdin:",
                "    if raw.strip():",
                "        cmd = json.loads(raw)",
                '        unsolicited = {"type":"book_snapshot","sequence":10,"regime":"calm","bids":[],"asks":[]}',
                '        solicited = {"type":"book_snapshot","sequence":11,"regime":"calm","bids":[],"asks":[]}',
                '        if "req_id" in cmd:',
                '            solicited["req_id"] = cmd["req_id"]',
                "        sys.stdout.write(json.dumps(unsolicited) + '\\n')",
                "        sys.stdout.write(json.dumps(solicited) + '\\n')",
                "        sys.stdout.flush()",
            ]
        ),
        encoding="utf-8",
    )

    monkeypatch.setattr(
        engine_bridge_mod,
        "resolve_server_command",
        lambda **kwargs: [sys.executable, str(stub_script)],
    )

    async def _exercise() -> None:
        bridge = ExchangeBridge(wal_path=tmp_path / "wal.jrn", tick_ms=0)
        await bridge.start()
        try:
            resp = await bridge.send_command({"cmd": "snapshot"}, wait_for=("book_snapshot",))
            assert resp["sequence"] == 11
        finally:
            await bridge.stop()

    asyncio.run(_exercise())


def test_crash_replay_parity_under_live_ticks(tmp_path: Path) -> None:
    app = create_app(wal_path=tmp_path / "live_ticks_wal.jrn", tick_ms=25, seed=2026, depth=10)
    with TestClient(app) as client:
        time.sleep(0.2)
        order_resp = client.post(
            "/api/order",
            json={"side": "BUY", "order_type": "LIMIT", "price": 9950, "qty": 20},
        )
        assert order_resp.status_code == 200

        for _ in range(2):
            time.sleep(0.15)
            replay = client.post("/api/crash-replay")
            assert replay.status_code == 200
            proof = replay.json()
            assert proof["ok"] is True
            assert proof["recovered_from_wal"] is True
            assert proof["parity"] is True
            assert proof["post_recovery_sequence"] == proof["pre_crash_sequence"]


def test_unexpected_daemon_crash_auto_restarts_and_recovers(tmp_path: Path) -> None:
    async def _exercise() -> None:
        bridge = ExchangeBridge(
            wal_path=tmp_path / "auto_restart_wal.jrn", tick_ms=0, seed=2026, depth=10
        )
        await bridge.start()
        try:
            ack = await bridge.send_command(
                {
                    "cmd": "submit_order",
                    "side": "BUY",
                    "order_type": "LIMIT",
                    "price": 9950,
                    "qty": 10,
                    "client_order_id": "survive-auto-restart",
                },
                wait_for=("ack", "reject"),
                wait_for_snapshot_after_ack=True,
            )
            assert ack["type"] == "ack"
            assert bridge._proc is not None
            old_pid = bridge._proc.pid

            bridge._proc.kill()
            deadline = time.monotonic() + 5.0
            while time.monotonic() < deadline:
                if (
                    bridge.is_running
                    and bridge._proc is not None
                    and bridge._proc.pid != old_pid
                    and bridge._startup_ready.is_set()
                ):
                    break
                await asyncio.sleep(0.05)

            assert bridge.is_running
            assert bridge._proc is not None and bridge._proc.pid != old_pid
            assert bridge.latest_stats is not None
            assert bridge.latest_stats["recovered_from_wal"] is True

            snap = await bridge.send_command({"cmd": "snapshot"}, wait_for=("book_snapshot",))
            assert any(level[0] == 9950 and level[1] == 10 for level in snap["bids"])
        finally:
            await bridge.stop()

    asyncio.run(_exercise())


def test_pending_meta_cleared_on_reject_exception_and_reset(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    app = create_app(wal_path=tmp_path / "pending_meta_wal.jrn", tick_ms=0, seed=2026, depth=10)
    with TestClient(app) as client:
        bridge = app.state.bridge

        # 1. Real daemon reject in _read_loop() pops _pending_meta
        async def _direct_reject() -> None:
            bridge.portfolio.register_pending_order(
                client_order_id="bad-px",
                session_id="s1",
                side="BUY",
                order_type="LIMIT",
                price=0,
                qty=10,
            )
            resp = await bridge.send_command(
                {
                    "cmd": "submit_order",
                    "side": "BUY",
                    "order_type": "LIMIT",
                    "price": 0,
                    "qty": 10,
                    "client_order_id": "bad-px",
                },
                wait_for=("ack", "reject"),
            )
            assert resp["type"] == "reject"
            assert bridge.portfolio._pending_meta == {}

        client.portal.call(_direct_reject)

        # 2. HTTP /api/order reject pops _pending_meta
        orig_send = bridge.send_command

        async def _fake_reject(*args: object, **kwargs: object) -> dict[str, object]:
            return {"type": "reject", "reason": "BookFull", "client_order_id": "rej-1"}

        monkeypatch.setattr(bridge, "send_command", _fake_reject)
        rej_resp = client.post(
            "/api/order",
            json={
                "side": "BUY",
                "order_type": "LIMIT",
                "price": 10000,
                "qty": 10,
                "client_order_id": "rej-1",
            },
        )
        assert rej_resp.status_code == 400
        assert bridge.portfolio._pending_meta == {}

        # 3. HTTP /api/order send_command exception pops _pending_meta
        async def _fake_boom(*args: object, **kwargs: object) -> dict[str, object]:
            raise RuntimeError("daemon down")

        monkeypatch.setattr(bridge, "send_command", _fake_boom)
        with pytest.raises(RuntimeError, match="daemon down"):
            client.post(
                "/api/order",
                json={
                    "side": "BUY",
                    "order_type": "LIMIT",
                    "price": 10000,
                    "qty": 10,
                    "client_order_id": "boom-1",
                },
            )
        assert bridge.portfolio._pending_meta == {}

        # 4. /api/reset clears any leftover _pending_meta for the session and global reset
        monkeypatch.setattr(bridge, "send_command", orig_send)
        bridge.portfolio.register_pending_order(
            client_order_id="stale-1",
            session_id="s1",
            side="BUY",
            order_type="LIMIT",
            price=10000,
            qty=10,
        )
        bridge.portfolio.register_pending_order(
            client_order_id="stale-2",
            session_id="s2",
            side="BUY",
            order_type="LIMIT",
            price=10000,
            qty=10,
        )
        reset_s1 = client.post("/api/reset", params={"session_id": "s1"})
        assert reset_s1.status_code == 200
        assert "stale-1" not in bridge.portfolio._pending_meta
        assert "stale-2" in bridge.portfolio._pending_meta

        reset_all = client.post(
            "/api/reset", params={"session_id": "s1", "reset_exchange": "true"}
        )
        assert reset_all.status_code == 200
        assert bridge.portfolio._pending_meta == {}


def test_multi_session_websocket_isolation(tmp_path: Path) -> None:
    with _make_client(tmp_path) as client:
        with (
            client.websocket_connect("/ws/market?session_id=alice") as ws_alice,
            client.websocket_connect("/ws/market?session_id=bob") as ws_bob,
        ):
            # Drain initial 3 messages (book_snapshot, stats, portfolio) for both sessions
            for ws, sid in ((ws_alice, "alice"), (ws_bob, "bob")):
                assert ws.receive_json()["type"] == "book_snapshot"
                assert ws.receive_json()["type"] == "stats"
                p = ws.receive_json()
                assert p["type"] == "portfolio"
                assert p["session_id"] == sid

            # Alice posts a resting SELL limit order; Bob crosses it with a MARKET BUY
            r_alice = client.post(
                "/api/order",
                json={
                    "side": "SELL",
                    "order_type": "LIMIT",
                    "price": 10000,
                    "qty": 20,
                    "session_id": "alice",
                },
            )
            assert r_alice.status_code == 200
            r_bob = client.post(
                "/api/order",
                json={
                    "side": "BUY",
                    "order_type": "MARKET",
                    "qty": 20,
                    "session_id": "bob",
                },
            )
            assert r_bob.status_code == 200

            def _drain_until_two_snapshots(ws: object) -> list[dict[str, object]]:
                events: list[dict[str, object]] = []
                snaps = 0
                while snaps < 2:
                    evt = ws.receive_json()  # type: ignore[attr-defined]
                    events.append(evt)
                    if evt["type"] == "book_snapshot":
                        snaps += 1
                return events

            alice_events = _drain_until_two_snapshots(ws_alice)
            bob_events = _drain_until_two_snapshots(ws_bob)

            alice_private = [
                e for e in alice_events if e["type"] in ("user_fill", "portfolio", "ack")
            ]
            bob_private = [
                e for e in bob_events if e["type"] in ("user_fill", "portfolio", "ack")
            ]

            assert any(e["type"] == "user_fill" for e in alice_private)
            assert any(e["type"] == "user_fill" for e in bob_private)
            for e in alice_private:
                if "session_id" in e:
                    assert e["session_id"] == "alice"
                if e["type"] == "user_fill":
                    assert e["side"] == "Sell"
            for e in bob_private:
                if "session_id" in e:
                    assert e["session_id"] == "bob"
                if e["type"] == "user_fill":
                    assert e["side"] == "Buy"


def test_cancel_authorization_forbids_other_sessions_and_bot_orders(tmp_path: Path) -> None:
    with _make_client(tmp_path) as client:
        alice_order = client.post(
            "/api/order",
            json={
                "side": "BUY",
                "order_type": "LIMIT",
                "price": 9950,
                "qty": 10,
                "session_id": "alice",
            },
        )
        assert alice_order.status_code == 200
        alice_oid = alice_order.json()["ack"]["order_id"]

        # Bob cannot cancel Alice's order
        bob_cancel = client.post(
            "/api/cancel", json={"order_id": alice_oid, "session_id": "bob"}
        )
        assert bob_cancel.status_code == 403

        # Bob cannot cancel an unknown/bot order ID
        bot_cancel = client.post(
            "/api/cancel", json={"order_id": 999999, "session_id": "bob"}
        )
        assert bot_cancel.status_code == 403

        # Alice can cancel her own order
        alice_cancel = client.post(
            "/api/cancel", json={"order_id": alice_oid, "session_id": "alice"}
        )
        assert alice_cancel.status_code == 200
        assert alice_cancel.json()["accepted"] is True


def test_buying_power_and_reserved_cash_enforcement(tmp_path: Path) -> None:
    with _make_client(tmp_path) as client:
        # 2,000 shares @ $100.00 = $200,000 > $100,000 initial cash -> rejected
        over_cash = client.post(
            "/api/order",
            json={
                "side": "BUY",
                "order_type": "LIMIT",
                "price": 10000,
                "qty": 2000,
                "session_id": "bp-user",
            },
        )
        assert over_cash.status_code == 400
        assert over_cash.json()["detail"]["reason"] == "InsufficientBuyingPower"

        # 600 shares @ $100.00 = $60,000 accepted -> reserves $60,000
        first_buy = client.post(
            "/api/order",
            json={
                "side": "BUY",
                "order_type": "LIMIT",
                "price": 10000,
                "qty": 600,
                "session_id": "bp-user",
            },
        )
        assert first_buy.status_code == 200
        assert first_buy.json()["portfolio"]["buying_power"] == pytest.approx(40_000.0)

        # 500 more shares @ $100.00 = $50,000 > $40,000 remaining buying power -> rejected
        second_over = client.post(
            "/api/order",
            json={
                "side": "BUY",
                "order_type": "LIMIT",
                "price": 10000,
                "qty": 500,
                "session_id": "bp-user",
            },
        )
        assert second_over.status_code == 400

        # 400 shares @ $100.00 = $40,000 fits remaining buying power -> accepted
        second_ok = client.post(
            "/api/order",
            json={
                "side": "BUY",
                "order_type": "LIMIT",
                "price": 10000,
                "qty": 400,
                "session_id": "bp-user",
            },
        )
        assert second_ok.status_code == 200
        assert second_ok.json()["portfolio"]["buying_power"] == pytest.approx(0.0)

        # Excessive short sell ($500,000 > $100,000 equity) -> rejected
        over_short = client.post(
            "/api/order",
            json={
                "side": "SELL",
                "order_type": "LIMIT",
                "price": 10000,
                "qty": 5000,
                "session_id": "bp-user",
            },
        )
        assert over_short.status_code == 400


def test_per_session_reset_preserves_other_sessions_and_global_reset_clears_all(
    tmp_path: Path,
) -> None:
    with _make_client(tmp_path) as client:
        a_resp = client.post(
            "/api/order",
            json={
                "side": "BUY",
                "order_type": "LIMIT",
                "price": 9950,
                "qty": 15,
                "session_id": "alice",
            },
        )
        b_resp = client.post(
            "/api/order",
            json={
                "side": "SELL",
                "order_type": "LIMIT",
                "price": 10050,
                "qty": 25,
                "session_id": "bob",
            },
        )
        assert a_resp.status_code == 200
        assert b_resp.status_code == 200

        # Resetting Alice only cancels Alice's open order and preserves Bob's
        reset_alice = client.post("/api/reset", params={"session_id": "alice"})
        assert reset_alice.status_code == 200
        assert reset_alice.json()["scope"] == "session"
        assert reset_alice.json()["cancelled_orders"] == 1
        assert reset_alice.json()["portfolio"]["open_orders"] == []

        bob_state = client.get("/api/state", params={"session_id": "bob"}).json()
        assert len(bob_state["portfolio"]["open_orders"]) == 1
        assert bob_state["book_snapshot"]["bids"] == []
        assert any(lvl[0] == 10050 and lvl[1] == 25 for lvl in bob_state["book_snapshot"]["asks"])

        # Global reset clears the exchange and all sessions
        reset_all = client.post(
            "/api/reset", params={"session_id": "alice", "reset_exchange": "true"}
        )
        assert reset_all.status_code == 200
        assert reset_all.json()["scope"] == "exchange"
        bob_after = client.get("/api/state", params={"session_id": "bob"}).json()
        assert bob_after["portfolio"]["open_orders"] == []
        assert bob_after["book_snapshot"]["asks"] == []
