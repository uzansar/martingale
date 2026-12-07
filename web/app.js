(() => {
  "use strict";

  const TICK_SIZE = 0.01;
  const SESSION_STORAGE_KEY = "martingale_session_id";
  function getOrCreateSessionId() {
    try {
      const existing = window.sessionStorage.getItem(SESSION_STORAGE_KEY);
      if (existing && existing.trim()) {
        return existing.trim();
      }
      const generated =
        typeof window.crypto?.randomUUID === "function"
          ? `tab-${window.crypto.randomUUID().slice(0, 12)}`
          : `tab-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`;
      window.sessionStorage.setItem(SESSION_STORAGE_KEY, generated);
      return generated;
    } catch {
      return `tab-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`;
    }
  }
  const SESSION_ID = getOrCreateSessionId();

  const state = {
    side: "BUY",
    orderType: "LIMIT",
    snapshot: null,
    portfolio: {
      cash: 100000,
      buying_power: 100000,
      position: 0,
      realized_pnl: 0,
      unrealized_pnl: 0,
      equity: 100000,
      open_orders: [],
    },
    trades: [],
    midHistory: [],
    fillMarkers: [],
    lastChartTime: 0,
    priceEditedByUser: false,
  };

  const els = {
    wsStatus: document.getElementById("ws-status"),
    regimeBadge: document.getElementById("regime-badge"),
    latencyBadge: document.getElementById("latency-badge"),
    seqBadge: document.getElementById("seq-badge"),
    sessionBadge: document.getElementById("session-badge"),
    kpiCash: document.getElementById("kpi-cash"),
    kpiPosition: document.getElementById("kpi-position"),
    kpiRealized: document.getElementById("kpi-realized"),
    kpiUnrealized: document.getElementById("kpi-unrealized"),
    kpiEquity: document.getElementById("kpi-equity"),
    toastBar: document.getElementById("toast-bar"),
    asksContainer: document.getElementById("asks-container"),
    bidsContainer: document.getElementById("bids-container"),
    midDisplay: document.getElementById("mid-display"),
    spreadDisplay: document.getElementById("spread-display"),
    bboSummary: document.getElementById("bbo-summary"),
    openOrdersBody: document.getElementById("open-orders-body"),
    openOrdersCount: document.getElementById("open-orders-count"),
    orderPrice: document.getElementById("order-price"),
    orderQty: document.getElementById("order-qty"),
    estNotional: document.getElementById("est-notional"),
    buyingPower: document.getElementById("buying-power"),
    submitBtn: document.getElementById("submit-order-btn"),
    sideBuy: document.getElementById("side-buy"),
    sideSell: document.getElementById("side-sell"),
    typeLimit: document.getElementById("type-limit"),
    typeMarket: document.getElementById("type-market"),
    crashReplayBtn: document.getElementById("crash-replay-btn"),
    resetBtn: document.getElementById("reset-btn"),
    tradeTape: document.getElementById("trade-tape"),
    tradeCountBadge: document.getElementById("trade-count-badge"),
    chartContainer: document.getElementById("chart-container"),
    fallbackCanvas: document.getElementById("fallback-chart"),
  };

  let toastTimer = null;
  function showToast(msg, isError = false) {
    els.toastBar.textContent = msg;
    els.toastBar.classList.remove("hidden", "toast-error");
    if (isError) {
      els.toastBar.classList.add("toast-error");
    }
    if (toastTimer) {
      clearTimeout(toastTimer);
    }
    toastTimer = setTimeout(() => {
      els.toastBar.classList.add("hidden");
    }, 6000);
  }

  function fmtMoney(val) {
    const num = Number(val || 0);
    return (num < 0 ? "-$" : "$") + Math.abs(num).toLocaleString("en-US", {
      minimumFractionDigits: 2,
      maximumFractionDigits: 2,
    });
  }

  function fmtTicks(ticks) {
    if (ticks === null || ticks === undefined) {
      return "--";
    }
    return (Number(ticks) * TICK_SIZE).toFixed(2);
  }

  // Chart setup (TradingView Lightweight Charts + Canvas fallback)
  let tvChart = null;
  let tvSeries = null;
  function initChart() {
    if (typeof window.LightweightCharts !== "undefined") {
      tvChart = window.LightweightCharts.createChart(els.chartContainer, {
        layout: {
          background: { color: "#111827" },
          textColor: "#94a3b8",
        },
        grid: {
          vertLines: { color: "#1f2937" },
          horzLines: { color: "#1f2937" },
        },
        timeScale: {
          timeVisible: true,
          secondsVisible: true,
        },
        rightPriceScale: {
          borderColor: "#1f2937",
        },
      });
      tvSeries = tvChart.addAreaSeries({
        lineColor: "#22d3ee",
        topColor: "rgba(34, 211, 238, 0.28)",
        bottomColor: "rgba(34, 211, 238, 0.02)",
        lineWidth: 2,
      });
      new ResizeObserver(() => {
        if (tvChart) {
          tvChart.applyOptions({
            width: els.chartContainer.clientWidth,
            height: els.chartContainer.clientHeight,
          });
        }
      }).observe(els.chartContainer);
    } else {
      els.fallbackCanvas.classList.remove("hidden");
    }
  }

  function pushChartMid(midTicks) {
    if (midTicks === null || midTicks === undefined) {
      return;
    }
    const price = Number(midTicks) * TICK_SIZE;
    const nowSec = Math.floor(Date.now() / 1000);
    const t = Math.max(nowSec, state.lastChartTime);
    state.lastChartTime = t;
    if (state.midHistory.length > 0 && state.midHistory[state.midHistory.length - 1].time === t) {
      state.midHistory[state.midHistory.length - 1].value = price;
    } else {
      state.midHistory.push({ time: t, value: price });
      if (state.midHistory.length > 240) {
        state.midHistory.shift();
      }
    }
    if (tvSeries) {
      tvSeries.update({ time: t, value: price });
    } else {
      drawFallbackCanvas();
    }
  }

  function pushFillMarker(fill) {
    if (!tvSeries || state.lastChartTime === 0) {
      return;
    }
    const isBuy = String(fill.side).toUpperCase() === "BUY";
    state.fillMarkers.push({
      time: state.lastChartTime,
      position: isBuy ? "belowBar" : "aboveBar",
      color: isBuy ? "#10b981" : "#f43f5e",
      shape: isBuy ? "arrowUp" : "arrowDown",
      text: `${isBuy ? "B" : "S"} ${fill.qty}`,
    });
    if (state.fillMarkers.length > 40) {
      state.fillMarkers.shift();
    }
    state.fillMarkers.sort((a, b) => a.time - b.time);
    if (typeof tvSeries.setMarkers === "function") {
      tvSeries.setMarkers(state.fillMarkers);
    }
  }

  function drawFallbackCanvas() {
    const canvas = els.fallbackCanvas;
    const ctx = canvas.getContext("2d");
    const width = els.chartContainer.clientWidth || 400;
    const height = els.chartContainer.clientHeight || 300;
    canvas.width = width;
    canvas.height = height;
    ctx.clearRect(0, 0, width, height);
    if (state.midHistory.length < 2) {
      return;
    }
    const vals = state.midHistory.map((p) => p.value);
    const min = Math.min(...vals);
    const max = Math.max(...vals);
    const span = Math.max(max - min, 0.02);
    ctx.strokeStyle = "#22d3ee";
    ctx.lineWidth = 2;
    ctx.beginPath();
    state.midHistory.forEach((pt, idx) => {
      const x = (idx / (state.midHistory.length - 1)) * (width - 20) + 10;
      const y = height - 15 - ((pt.value - min) / span) * (height - 30);
      if (idx === 0) ctx.moveTo(x, y);
      else ctx.lineTo(x, y);
    });
    ctx.stroke();
  }

  function renderLadder(snap) {
    if (!snap) {
      return;
    }

    const bids = Array.isArray(snap.bids) ? snap.bids : [];
    const asks = Array.isArray(snap.asks) ? snap.asks : [];
    const openOrders = state.portfolio.open_orders || [];

    const userAskPrices = new Set(
      openOrders.filter((o) => o.side === "SELL" && o.price).map((o) => Number(o.price))
    );
    const userBidPrices = new Set(
      openOrders.filter((o) => o.side === "BUY" && o.price).map((o) => Number(o.price))
    );

    const maxQty = Math.max(
      1,
      ...bids.map((lvl) => Number(lvl[1] || 0)),
      ...asks.map((lvl) => Number(lvl[1] || 0))
    );

    const asksDesc = [...asks].sort((a, b) => Number(b[0]) - Number(a[0]));
    els.asksContainer.innerHTML = asksDesc
      .map(([price, qty, count]) => {
        const pct = Math.min(100, (Number(qty) / maxQty) * 100).toFixed(1);
        const hasUser = userAskPrices.has(Number(price));
        return `<div class="ladder-row ${hasUser ? "has-user-order" : ""}" data-price="${price}">
          <div class="depth-bar ask-bar" style="width:${pct}%"></div>
          <span class="ladder-cell ask-price">${fmtTicks(price)}${hasUser ? '<span class="you-tag">YOU</span>' : ""}</span>
          <span class="ladder-cell cell-right">${qty}</span>
          <span class="ladder-cell cell-right">${count}</span>
        </div>`;
      })
      .join("");

    els.bidsContainer.innerHTML = bids
      .map(([price, qty, count]) => {
        const pct = Math.min(100, (Number(qty) / maxQty) * 100).toFixed(1);
        const hasUser = userBidPrices.has(Number(price));
        return `<div class="ladder-row ${hasUser ? "has-user-order" : ""}" data-price="${price}">
          <div class="depth-bar bid-bar" style="width:${pct}%"></div>
          <span class="ladder-cell bid-price">${fmtTicks(price)}${hasUser ? '<span class="you-tag">YOU</span>' : ""}</span>
          <span class="ladder-cell cell-right">${qty}</span>
          <span class="ladder-cell cell-right">${count}</span>
        </div>`;
      })
      .join("");

    const bestBid = snap.best_bid;
    const bestAsk = snap.best_ask;
    const mid = snap.mid;
    els.midDisplay.textContent = mid !== null && mid !== undefined ? `$${fmtTicks(mid)}` : "--";
    if (bestBid !== null && bestAsk !== null && bestBid !== undefined && bestAsk !== undefined) {
      els.spreadDisplay.textContent = `${bestAsk - bestBid}t`;
      els.bboSummary.textContent = `BID $${fmtTicks(bestBid)} / ASK $${fmtTicks(bestAsk)}`;
    } else {
      els.spreadDisplay.textContent = "--";
      els.bboSummary.textContent = "BID -- / ASK --";
    }
  }

  function renderSnapshot(snap) {
    state.snapshot = snap;
    if (!snap) {
      return;
    }

    renderLadder(snap);

    const mid = snap.mid;
    if (!state.priceEditedByUser && mid !== null && mid !== undefined) {
      els.orderPrice.value = fmtTicks(mid);
      updateEstimatedNotional();
    }

    if (snap.sequence !== undefined) {
      els.seqBadge.textContent = `SEQ ${snap.sequence}`;
    }
    if (snap.regime) {
      updateRegimeUI(snap.regime);
    }
    pushChartMid(mid);
  }

  function renderPortfolio(portfolio) {
    state.portfolio = portfolio;
    els.kpiCash.textContent = fmtMoney(portfolio.cash);
    if (els.buyingPower) {
      els.buyingPower.textContent = fmtMoney(portfolio.buying_power ?? portfolio.cash);
    }
    els.kpiPosition.textContent = String(portfolio.position || 0);
    els.kpiRealized.textContent = fmtMoney(portfolio.realized_pnl);
    els.kpiUnrealized.textContent = fmtMoney(portfolio.unrealized_pnl);
    els.kpiEquity.textContent = fmtMoney(portfolio.equity);

    for (const [el, val] of [
      [els.kpiRealized, Number(portfolio.realized_pnl || 0)],
      [els.kpiUnrealized, Number(portfolio.unrealized_pnl || 0)],
    ]) {
      el.classList.remove("pnl-pos", "pnl-neg");
      if (val > 0) el.classList.add("pnl-pos");
      if (val < 0) el.classList.add("pnl-neg");
    }

    const orders = Array.isArray(portfolio.open_orders) ? portfolio.open_orders : [];
    els.openOrdersCount.textContent = `${orders.length} active`;
    if (orders.length === 0) {
      els.openOrdersBody.innerHTML = '<tr><td colspan="7" class="empty-cell">No resting orders</td></tr>';
    } else {
      els.openOrdersBody.innerHTML = orders
        .map((o) => `<tr>
          <td>#${o.order_id}</td>
          <td class="${o.side === "BUY" ? "bid-price" : "ask-price"}">${o.side}</td>
          <td>${o.order_type}</td>
          <td>$${fmtTicks(o.price)}</td>
          <td>${o.remaining_qty} / ${o.qty}</td>
          <td>${o.status}</td>
          <td><button type="button" class="cancel-btn" data-cancel-id="${o.order_id}">Cancel</button></td>
        </tr>`)
        .join("");
    }

    if (state.snapshot) {
      renderLadder(state.snapshot);
    }
  }

  function renderTrades() {
    els.tradeCountBadge.textContent = `${state.trades.length} prints`;
    els.tradeTape.innerHTML = state.trades
      .slice(0, 40)
      .map((t) => {
        const isBuy = String(t.aggressor_side).toUpperCase() === "BUY";
        return `<div class="tape-row ${isBuy ? "tape-buy" : "tape-sell"}">
          <span>$${fmtTicks(t.price)}</span>
          <span class="cell-right">${t.qty}</span>
          <span class="cell-right">${isBuy ? "BUY" : "SELL"}</span>
        </div>`;
      })
      .join("");
  }

  function updateRegimeUI(regime) {
    els.regimeBadge.textContent = String(regime).replace("_", " ").toUpperCase();
    document.querySelectorAll(".regime-btn").forEach((btn) => {
      btn.classList.toggle("active-regime", btn.dataset.regime === regime);
    });
  }

  function updateTicketUI() {
    const isBuy = state.side === "BUY";
    const isLimit = state.orderType === "LIMIT";
    els.sideBuy.classList.toggle("active-buy", isBuy);
    els.sideSell.classList.toggle("active-sell", !isBuy);
    els.typeLimit.classList.toggle("active-cyan", isLimit);
    els.typeMarket.classList.toggle("active-cyan", !isLimit);
    els.orderPrice.disabled = !isLimit;
    els.submitBtn.textContent = `SUBMIT ${state.side} ${state.orderType}`;
    els.submitBtn.classList.toggle("submit-buy", isBuy);
    els.submitBtn.classList.toggle("submit-sell", !isBuy);
    updateEstimatedNotional();
  }

  function updateEstimatedNotional() {
    const qty = Math.max(0, Number(els.orderQty.value || 0));
    let px = Number(els.orderPrice.value || 0);
    if (state.orderType === "MARKET" && state.snapshot && state.snapshot.mid != null) {
      px = Number(state.snapshot.mid) * TICK_SIZE;
    }
    els.estNotional.textContent = fmtMoney(px * qty);
  }

  // Event listeners
  els.sideBuy.addEventListener("click", () => {
    state.side = "BUY";
    updateTicketUI();
  });
  els.sideSell.addEventListener("click", () => {
    state.side = "SELL";
    updateTicketUI();
  });
  els.typeLimit.addEventListener("click", () => {
    state.orderType = "LIMIT";
    updateTicketUI();
  });
  els.typeMarket.addEventListener("click", () => {
    state.orderType = "MARKET";
    updateTicketUI();
  });

  els.orderPrice.addEventListener("input", () => {
    state.priceEditedByUser = true;
    updateEstimatedNotional();
  });
  els.orderQty.addEventListener("input", updateEstimatedNotional);

  document.querySelectorAll(".preset-btn").forEach((btn) => {
    btn.addEventListener("click", () => {
      els.orderQty.value = btn.dataset.qty;
      updateEstimatedNotional();
    });
  });

  for (const container of [els.asksContainer, els.bidsContainer]) {
    container.addEventListener("click", (evt) => {
      const row = evt.target.closest(".ladder-row");
      if (!row) return;
      state.priceEditedByUser = true;
      els.orderPrice.value = fmtTicks(Number(row.dataset.price));
      updateEstimatedNotional();
    });
  }

  els.openOrdersBody.addEventListener("click", async (evt) => {
    const btn = evt.target.closest(".cancel-btn");
    if (!btn || btn.disabled) return;
    const orderId = Number(btn.dataset.cancelId);
    btn.disabled = true;
    try {
      const res = await fetch("/api/cancel", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ order_id: orderId, session_id: SESSION_ID }),
      });
      const data = await res.json();
      if (!res.ok) {
        showToast(
          `Cancel rejected: ${data.detail?.message || data.detail?.reason || res.statusText}`,
          true
        );
        return;
      }
      renderPortfolio(data.portfolio);
      showToast(`Cancelled order #${orderId}`);
    } catch (err) {
      showToast(`Cancel error: ${err.message}`, true);
    } finally {
      btn.disabled = false;
    }
  });

  els.submitBtn.addEventListener("click", async () => {
    if (els.submitBtn.disabled) return;
    const qty = Math.round(Number(els.orderQty.value || 0));
    const payload = {
      side: state.side,
      order_type: state.orderType,
      qty,
      session_id: SESSION_ID,
    };
    if (state.orderType === "LIMIT") {
      payload.price = Math.round(Number(els.orderPrice.value || 0) * 100);
    }
    els.submitBtn.disabled = true;
    try {
      const res = await fetch("/api/order", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(payload),
      });
      const data = await res.json();
      if (!res.ok) {
        showToast(
          `Order rejected: ${data.detail?.message || data.detail?.reason || JSON.stringify(data.detail)}`,
          true
        );
        return;
      }
      renderPortfolio(data.portfolio);
      const ack = data.ack || {};
      showToast(`${state.side} ${state.orderType} #${ack.order_id} (${ack.status})`);
    } catch (err) {
      showToast(`Order error: ${err.message}`, true);
    } finally {
      els.submitBtn.disabled = false;
    }
  });

  document.querySelectorAll(".regime-btn").forEach((btn) => {
    btn.addEventListener("click", async () => {
      const regime = btn.dataset.regime;
      try {
        const res = await fetch("/api/regime", {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({ regime }),
        });
        if (res.ok) {
          updateRegimeUI(regime);
          showToast(`Switched regime to ${regime.replace("_", " ")}`);
        }
      } catch (err) {
        showToast(`Regime error: ${err.message}`, true);
      }
    });
  });

  els.crashReplayBtn.addEventListener("click", async () => {
    els.crashReplayBtn.disabled = true;
    try {
      const res = await fetch("/api/crash-replay", { method: "POST" });
      const data = await res.json();
      if (data.ok) {
        showToast(
          `WAL Crash & Replay PASS: recovered=${data.recovered_from_wal}, parity=${data.parity}, replayed=${data.wal_commands_replayed}, seq=${data.post_recovery_sequence}`
        );
      } else {
        showToast(`WAL Crash & Replay FAILED: ${JSON.stringify(data)}`, true);
      }
    } catch (err) {
      showToast(`Crash/Replay error: ${err.message}`, true);
    } finally {
      els.crashReplayBtn.disabled = false;
    }
  });

  els.resetBtn.addEventListener("click", async () => {
    els.resetBtn.disabled = true;
    try {
      const res = await fetch(`/api/reset?session_id=${encodeURIComponent(SESSION_ID)}`, {
        method: "POST",
      });
      const data = await res.json();
      if (!res.ok) {
        showToast(`Reset failed: ${data.detail?.reason || res.statusText}`, true);
        return;
      }
      state.midHistory = [];
      state.fillMarkers = [];
      state.lastChartTime = 0;
      state.priceEditedByUser = false;
      if (tvSeries) {
        tvSeries.setData([]);
        if (typeof tvSeries.setMarkers === "function") {
          tvSeries.setMarkers([]);
        }
      } else {
        drawFallbackCanvas();
      }
      if (data.scope === "exchange") {
        state.trades = [];
        renderTrades();
      }
      if (data.portfolio) {
        renderPortfolio(data.portfolio);
      }
      showToast(
        data.scope === "exchange"
          ? "Exchange & paper account reset to $100,000.00"
          : "Paper account reset to $100,000.00"
      );
    } catch (err) {
      showToast(`Reset error: ${err.message}`, true);
    } finally {
      els.resetBtn.disabled = false;
    }
  });

  function handleEvent(evt) {
    if (!evt || !evt.type) return;
    if (evt.type === "book_snapshot") {
      renderSnapshot(evt);
    } else if (evt.type === "stats") {
      const us = (Number(evt.tick_latency_ns || 0) / 1000).toFixed(1);
      els.latencyBadge.textContent = `TICK ${us} µs`;
      if (evt.sequence !== undefined) {
        els.seqBadge.textContent = `SEQ ${evt.sequence}`;
      }
      if (evt.regime) {
        updateRegimeUI(evt.regime);
      }
    } else if (evt.type === "trade") {
      state.trades.unshift(evt);
      if (state.trades.length > 80) state.trades.pop();
      renderTrades();
    } else if (evt.type === "portfolio" && evt.portfolio) {
      renderPortfolio(evt.portfolio);
    } else if (evt.type === "user_fill") {
      pushFillMarker(evt);
    }
  }

  async function fetchState() {
    try {
      const res = await fetch(`/api/state?session_id=${encodeURIComponent(SESSION_ID)}`);
      if (res.ok) {
        const data = await res.json();
        if (data.portfolio) renderPortfolio(data.portfolio);
        if (Array.isArray(data.recent_trades)) {
          state.trades = [...data.recent_trades].reverse();
          renderTrades();
        }
        if (data.stats) handleEvent(data.stats);
        if (data.book_snapshot) renderSnapshot(data.book_snapshot);
      }
    } catch {
      // Initial state will also arrive via WebSocket
    }
  }

  async function bootstrap() {
    initChart();
    updateTicketUI();
    if (els.sessionBadge) {
      els.sessionBadge.textContent = `SESSION ${SESSION_ID.slice(0, 12)}`;
    }

    await fetchState();

    let wsReconnectAttempts = 0;
    function connectWs() {
      const proto = window.location.protocol === "https:" ? "wss:" : "ws:";
      const ws = new WebSocket(
        `${proto}//${window.location.host}/ws/market?session_id=${encodeURIComponent(SESSION_ID)}`
      );
      ws.onopen = () => {
        const isReconnect = wsReconnectAttempts > 0;
        wsReconnectAttempts = 0;
        els.wsStatus.textContent = "CONNECTED";
        els.wsStatus.className = "badge badge-status status-connected";
        if (isReconnect) {
          fetchState();
        }
      };
      ws.onmessage = (msg) => {
        try {
          handleEvent(JSON.parse(msg.data));
        } catch {
          // Ignore malformed frame
        }
      };
      ws.onclose = () => {
        wsReconnectAttempts += 1;
        els.wsStatus.textContent = "RECONNECTING";
        els.wsStatus.className = "badge badge-status status-connecting";
        const delayMs = Math.min(8000, 1000 * Math.pow(2, wsReconnectAttempts - 1));
        setTimeout(connectWs, delayMs);
      };
    }
    connectWs();
  }

  bootstrap();
})();
