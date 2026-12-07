"""Async subprocess bridge managing the persistent C++20 martingale_server daemon."""

from __future__ import annotations

import asyncio
import json
import logging
import os
import tempfile
from collections import deque
from collections.abc import AsyncIterator
from contextlib import asynccontextmanager
from pathlib import Path
from typing import Any

from server.portfolio import PortfolioManager

logger = logging.getLogger(__name__)

PROJECT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SERVER_BIN = PROJECT_ROOT / "build" / "gcc-release" / "martingale_server"


def _to_wsl_path(path: Path) -> str:
    resolved = path.resolve()
    drive = resolved.drive.rstrip(":").lower()
    if drive:
        tail = resolved.as_posix().split(":", 1)[1].lstrip("/")
        return f"/mnt/{drive}/{tail}"
    return resolved.as_posix()


def resolve_server_command(
    wal_path: Path,
    tick_ms: int = 100,
    seed: int = 2026,
    depth: int = 10,
) -> list[str]:
    """Resolves the command vector to launch martingale_server across Linux, Docker, and Windows/WSL2."""
    env_bin = os.environ.get("MARTINGALE_SERVER_BIN", "").strip()
    args = [
        "--tick-ms",
        str(tick_ms),
        "--wal-path",
        _to_wsl_path(wal_path) if os.name == "nt" else str(wal_path),
        "--seed",
        str(seed),
        "--depth",
        str(depth),
    ]

    if env_bin:
        if os.name == "nt" and env_bin.startswith("/mnt/"):
            return ["wsl", "-e", env_bin, *args]
        return [env_bin, *args]

    if os.name == "nt":
        return ["wsl", "-e", _to_wsl_path(DEFAULT_SERVER_BIN), *args]

    return [str(DEFAULT_SERVER_BIN), *args]


class ExchangeBridge:
    """Owns the martingale_server child process, NDJSON I/O, and WebSocket fan-out."""

    def __init__(
        self,
        wal_path: Path | None = None,
        tick_ms: int = 100,
        seed: int = 2026,
        depth: int = 10,
    ) -> None:
        default_wal = Path(tempfile.gettempdir()) / "martingale_exchange_wal.jrn"
        self.wal_path = Path(wal_path) if wal_path is not None else default_wal
        self.tick_ms = tick_ms
        self.seed = seed
        self.depth = depth
        self.portfolio = PortfolioManager()

        self._proc: asyncio.subprocess.Process | None = None
        self._reader_task: asyncio.Task[None] | None = None
        self._stderr_task: asyncio.Task[None] | None = None
        self._supervisor_task: asyncio.Task[None] | None = None
        self._stopping: bool = False
        self._restarting: bool = False
        self._cmd_lock = asyncio.Lock()
        self._lifecycle_lock = asyncio.Lock()
        self._startup_ready = asyncio.Event()
        self._pending_future: asyncio.Future[dict[str, Any]] | None = None
        self._pending_types: set[str] = set()
        self._pending_req_id: str | None = None
        self._pending_ack: dict[str, Any] | None = None
        self._wait_for_trailing_snapshot: bool = False
        self._req_counter: int = 0
        self._subscribers: dict[asyncio.Queue[dict[str, Any]], str] = {}

        self.latest_snapshot: dict[str, Any] | None = None
        self.latest_stats: dict[str, Any] | None = None
        self.recent_trades: deque[dict[str, Any]] = deque(maxlen=100)

    @property
    def is_running(self) -> bool:
        return self._proc is not None and self._proc.returncode is None

    def current_mid_ticks(self) -> int | None:
        if self.latest_snapshot is None:
            return None
        mid = self.latest_snapshot.get("mid")
        return int(mid) if mid is not None else None

    @staticmethod
    async def _cancel_task(task: asyncio.Task[None] | None) -> None:
        if task is not None and not task.done():
            task.cancel()
            try:
                await task
            except asyncio.CancelledError:
                pass

    async def start(self) -> None:
        self._stopping = False
        self._startup_ready.clear()
        self.latest_snapshot = None
        self.latest_stats = None

        cmd = resolve_server_command(
            wal_path=self.wal_path,
            tick_ms=self.tick_ms,
            seed=self.seed,
            depth=self.depth,
        )
        self._proc = await asyncio.create_subprocess_exec(
            *cmd,
            stdin=asyncio.subprocess.PIPE,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.PIPE,
        )
        self._stderr_task = asyncio.create_task(self._drain_stderr())
        self._reader_task = asyncio.create_task(self._read_loop())
        try:
            await asyncio.wait_for(self._startup_ready.wait(), timeout=10.0)
        except Exception:
            self._stopping = True
            await self.stop()
            raise

    async def stop(self) -> None:
        self._stopping = True
        if (
            self._supervisor_task is not None
            and self._supervisor_task is not asyncio.current_task()
        ):
            await self._cancel_task(self._supervisor_task)
            self._supervisor_task = None

        if self._proc is not None and self._proc.returncode is None:
            if self._proc.stdin is not None:
                try:
                    self._proc.stdin.close()
                except Exception:
                    pass
            try:
                self._proc.terminate()
                await asyncio.wait_for(self._proc.wait(), timeout=3.0)
            except (ProcessLookupError, asyncio.TimeoutError):
                try:
                    self._proc.kill()
                    await self._proc.wait()
                except ProcessLookupError:
                    pass

        await self._cancel_task(self._reader_task)
        await self._cancel_task(self._stderr_task)
        self._reader_task = None
        self._stderr_task = None
        self._proc = None

    async def send_command(
        self,
        payload: dict[str, Any],
        wait_for: tuple[str, ...] = ("ack", "reject"),
        wait_for_snapshot_after_ack: bool = False,
    ) -> dict[str, Any]:
        if not self.is_running or self._proc is None or self._proc.stdin is None:
            raise RuntimeError("Exchange engine daemon is not running")

        async with self._cmd_lock:
            self._req_counter += 1
            req_id = f"req-{self._req_counter}"
            wire_payload = {**payload, "req_id": req_id}
            line = json.dumps(wire_payload, separators=(",", ":")) + "\n"

            loop = asyncio.get_running_loop()
            fut: asyncio.Future[dict[str, Any]] = loop.create_future()
            self._pending_future = fut
            self._pending_types = set(wait_for)
            self._pending_req_id = req_id
            self._pending_ack = None
            self._wait_for_trailing_snapshot = wait_for_snapshot_after_ack
            try:
                self._proc.stdin.write(line.encode("utf-8"))
                await self._proc.stdin.drain()
                return await asyncio.wait_for(fut, timeout=10.0)
            finally:
                self._pending_future = None
                self._pending_types = set()
                self._pending_req_id = None
                self._pending_ack = None
                self._wait_for_trailing_snapshot = False

    async def _retrack_open_orders(self) -> None:
        for account in list(self.portfolio._accounts.values()):
            for order in list(account.open_orders.values()):
                try:
                    await self.send_command(
                        {
                            "cmd": "track_user_order",
                            "order_id": int(order["order_id"]),
                            "client_order_id": str(order.get("client_order_id", "")),
                        },
                        wait_for=("ack", "reject"),
                    )
                except Exception:
                    logger.warning("Failed re-tracking open order %s after restart", order.get("order_id"))

    async def crash_and_replay(self) -> dict[str, Any]:
        async with self._lifecycle_lock:
            self._restarting = True
            try:
                await self.send_command(
                    {"cmd": "pause_ticks"},
                    wait_for=("ack", "reject"),
                    wait_for_snapshot_after_ack=True,
                )
                pre_snap = dict(self.latest_snapshot or {})
                pre_bids = pre_snap.get("bids", [])
                pre_asks = pre_snap.get("asks", [])
                pre_seq = pre_snap.get("sequence")

                if self._proc is not None and self._proc.returncode is None:
                    try:
                        self._proc.kill()
                    except ProcessLookupError:
                        pass
                    await self._proc.wait()

                await self._cancel_task(self._reader_task)
                await self._cancel_task(self._stderr_task)
                self._reader_task = None
                self._stderr_task = None
                self._proc = None

                await self.start()
                await self._retrack_open_orders()

                post_snap = self.latest_snapshot or {}
                post_stats = self.latest_stats or {}
                parity = (
                    pre_bids == post_snap.get("bids", [])
                    and pre_asks == post_snap.get("asks", [])
                    and pre_seq == post_snap.get("sequence")
                )
                recovered = bool(post_stats.get("recovered_from_wal", False))
                result = {
                    "ok": recovered and parity,
                    "recovered_from_wal": recovered,
                    "wal_commands_replayed": int(post_stats.get("wal_commands_replayed", 0)),
                    "parity": parity,
                    "pre_crash_sequence": pre_seq,
                    "post_recovery_sequence": post_snap.get("sequence"),
                }
                self._broadcast({"type": "crash_replay", **result})
                return result
            finally:
                self._restarting = False

    @asynccontextmanager
    async def subscribe(self, session_id: str = "default") -> AsyncIterator[asyncio.Queue[dict[str, Any]]]:
        queue: asyncio.Queue[dict[str, Any]] = asyncio.Queue(maxsize=256)
        self._subscribers[queue] = session_id
        try:
            yield queue
        finally:
            self._subscribers.pop(queue, None)

    def _broadcast(
        self, event: dict[str, Any], target_session_id: str | None = None
    ) -> None:
        for queue, sub_sid in list(self._subscribers.items()):
            if target_session_id is not None and sub_sid != target_session_id:
                continue
            if queue.full():
                try:
                    queue.get_nowait()
                except asyncio.QueueEmpty:
                    pass
            try:
                queue.put_nowait(event)
            except asyncio.QueueFull:
                pass

    def notify_portfolio(self, session_id: str) -> None:
        self._broadcast(
            {
                "type": "portfolio",
                "session_id": session_id,
                "portfolio": self.portfolio.snapshot(session_id, self.current_mid_ticks()),
            },
            target_session_id=session_id,
        )

    async def _drain_stderr(self) -> None:
        if self._proc is None or self._proc.stderr is None:
            return
        buf = ""
        try:
            while True:
                chunk = await self._proc.stderr.read(4096)
                if not chunk:
                    break
                buf += chunk.decode("utf-8", errors="replace")
                while "\n" in buf:
                    line, buf = buf.split("\n", 1)
                    stripped = line.rstrip("\r")
                    if stripped:
                        logger.warning("martingale_server stderr: %s", stripped)
                if len(buf) > 4096:
                    logger.warning("martingale_server stderr: %s", buf)
                    buf = ""
            if buf.strip():
                logger.warning("martingale_server stderr: %s", buf.strip())
        except asyncio.CancelledError:
            raise

    async def _read_loop(self) -> None:
        assert self._proc is not None and self._proc.stdout is not None
        try:
            while True:
                raw = await self._proc.stdout.readline()
                if not raw:
                    break
                text = raw.decode("utf-8", errors="replace").strip()
                if not text:
                    continue
                try:
                    event = json.loads(text)
                except json.JSONDecodeError:
                    continue

                msg_type = str(event.get("type", ""))
                target_session: str | None = None
                if msg_type == "ack":
                    target_session = self.portfolio.on_order_ack(event)
                elif msg_type == "reject":
                    target_session = self.portfolio.on_order_rejected(
                        str(event.get("client_order_id", ""))
                    )
                elif msg_type == "book_snapshot":
                    self.latest_snapshot = event
                elif msg_type == "stats":
                    self.latest_stats = event
                elif msg_type == "trade":
                    self.recent_trades.append(event)
                elif msg_type == "user_fill":
                    sid = self.portfolio.on_user_fill(event)
                    event["session_id"] = sid
                    target_session = sid
                    self.notify_portfolio(sid)

                if (
                    self._pending_future is not None
                    and not self._pending_future.done()
                    and event.get("req_id") == self._pending_req_id
                ):
                    if self._pending_ack is not None:
                        if msg_type == "book_snapshot":
                            self._pending_future.set_result(self._pending_ack)
                    elif msg_type in self._pending_types:
                        if msg_type == "ack" and self._wait_for_trailing_snapshot:
                            self._pending_ack = event
                        else:
                            self._pending_future.set_result(event)

                if (
                    not self._startup_ready.is_set()
                    and self.latest_snapshot is not None
                    and self.latest_stats is not None
                ):
                    self._startup_ready.set()

                self._broadcast(event, target_session_id=target_session)
            if self._pending_future is not None and not self._pending_future.done():
                self._pending_future.set_exception(
                    RuntimeError("Exchange engine daemon exited unexpectedly")
                )
            if not self._stopping and not self._restarting:
                logger.error("martingale_server exited unexpectedly; scheduling restart")
                if self._supervisor_task is None or self._supervisor_task.done():
                    self._supervisor_task = asyncio.create_task(self._restart_after_crash())
        except asyncio.CancelledError:
            raise

    async def _restart_after_crash(self) -> None:
        try:
            async with self._lifecycle_lock:
                if self._stopping or self.is_running:
                    return
                if self._proc is not None:
                    try:
                        await self._proc.wait()
                    except ProcessLookupError:
                        pass
                await self._cancel_task(self._stderr_task)
                self._reader_task = None
                self._stderr_task = None
                self._proc = None

                for delay in (0.05, 0.2, 0.5, 1.0, 2.0):
                    if self._stopping:
                        return
                    try:
                        await self.start()
                        await self._retrack_open_orders()
                        self._broadcast(
                            {
                                "type": "engine_restarted",
                                "recovered_from_wal": bool(
                                    (self.latest_stats or {}).get("recovered_from_wal", False)
                                ),
                            }
                        )
                        return
                    except Exception:
                        logger.exception(
                            "Failed restarting martingale_server; retrying in %.2fs", delay
                        )
                        await asyncio.sleep(delay)
        except asyncio.CancelledError:
            raise
        finally:
            if self._supervisor_task is asyncio.current_task():
                self._supervisor_task = None
