#include <gtest/gtest.h>
#include <martingale/core/trade.hpp>
#include <martingale/engine/matching_engine.hpp>

#include <cstddef>
#include <optional>
#include <random>
#include <type_traits>
#include <vector>

namespace martingale::tests {

TEST(MatchingEngineTest, RestingOrdersWhenBookDoesNotCross) {
    MatchingEngine engine(1U);

    const OrderResult buy_res =
        engine.submit_order(Order(1U, 1U, Side::Buy, OrderType::Limit, 10000, 100U, 10U));
    const OrderResult sell_res =
        engine.submit_order(Order(2U, 1U, Side::Sell, OrderType::Limit, 10050, 200U, 20U));

    EXPECT_TRUE(buy_res.trades.empty());
    EXPECT_TRUE(sell_res.trades.empty());
    EXPECT_EQ(buy_res.final_order.status, OrderStatus::New);
    EXPECT_EQ(sell_res.final_order.status, OrderStatus::New);
    EXPECT_TRUE(engine.trades().empty());

    EXPECT_EQ(engine.book().best_bid(), 10000);
    EXPECT_EQ(engine.book().best_ask(), 10050);
    EXPECT_EQ(engine.book().spread(), 50);
    EXPECT_EQ(engine.book().active_order_count(), 2U);
}

TEST(MatchingEngineTest, ExactFullFillSingleLevel) {
    MatchingEngine engine(1U);

    const OrderResult sell_res =
        engine.submit_order(Order(1U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 10U));
    EXPECT_TRUE(sell_res.trades.empty());

    const OrderResult buy_res =
        engine.submit_order(Order(2U, 1U, Side::Buy, OrderType::Limit, 10050, 100U, 20U));

    ASSERT_EQ(buy_res.trades.size(), 1U);
    const Trade& trade = buy_res.trades[0];
    EXPECT_EQ(trade.trade_id, 1U);
    EXPECT_EQ(trade.instrument_id, 1U);
    EXPECT_EQ(trade.price, 10050);
    EXPECT_EQ(trade.quantity, 100U);
    EXPECT_EQ(trade.buyer_order_id, 2U);
    EXPECT_EQ(trade.seller_order_id, 1U);
    EXPECT_EQ(trade.aggressor_side, Side::Buy);
    EXPECT_EQ(trade.timestamp, 20U);

    EXPECT_EQ(buy_res.final_order.status, OrderStatus::Filled);
    EXPECT_EQ(buy_res.final_order.remaining_quantity, 0U);
    EXPECT_TRUE(engine.book().empty());
    EXPECT_EQ(engine.trades().size(), 1U);
}

TEST(MatchingEngineTest, PriceImprovementExecutesAtRestingOrderPrice) {
    MatchingEngine engine(1U);

    // Aggressive Buy crosses resting Ask at 10050 -> executes at 10050 (not 10100)
    static_cast<void>(
        engine.submit_order(Order(1U, 1U, Side::Sell, OrderType::Limit, 10050, 50U, 10U)));
    const OrderResult buy_res =
        engine.submit_order(Order(2U, 1U, Side::Buy, OrderType::Limit, 10100, 50U, 20U));
    ASSERT_EQ(buy_res.trades.size(), 1U);
    EXPECT_EQ(buy_res.trades[0].price, 10050);
    EXPECT_EQ(buy_res.trades[0].aggressor_side, Side::Buy);

    // Aggressive Sell crosses resting Bid at 10050 -> executes at 10050 (not 10000)
    static_cast<void>(
        engine.submit_order(Order(3U, 1U, Side::Buy, OrderType::Limit, 10050, 75U, 30U)));
    const OrderResult sell_res =
        engine.submit_order(Order(4U, 1U, Side::Sell, OrderType::Limit, 10000, 75U, 40U));
    ASSERT_EQ(sell_res.trades.size(), 1U);
    EXPECT_EQ(sell_res.trades[0].price, 10050);
    EXPECT_EQ(sell_res.trades[0].buyer_order_id, 3U);
    EXPECT_EQ(sell_res.trades[0].seller_order_id, 4U);
    EXPECT_EQ(sell_res.trades[0].aggressor_side, Side::Sell);
    EXPECT_TRUE(engine.book().empty());
}

TEST(MatchingEngineTest, StrictFifoPriorityWithinSinglePriceLevel) {
    MatchingEngine engine(1U);

    static_cast<void>(
        engine.submit_order(Order(1U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 10U)));
    static_cast<void>(
        engine.submit_order(Order(2U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 20U)));
    static_cast<void>(
        engine.submit_order(Order(3U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 30U)));

    const OrderResult buy_res =
        engine.submit_order(Order(4U, 1U, Side::Buy, OrderType::Limit, 10050, 250U, 40U));

    ASSERT_EQ(buy_res.trades.size(), 3U);
    EXPECT_EQ(buy_res.trades[0].seller_order_id, 1U);
    EXPECT_EQ(buy_res.trades[0].quantity, 100U);
    EXPECT_EQ(buy_res.trades[1].seller_order_id, 2U);
    EXPECT_EQ(buy_res.trades[1].quantity, 100U);
    EXPECT_EQ(buy_res.trades[2].seller_order_id, 3U);
    EXPECT_EQ(buy_res.trades[2].quantity, 50U);

    EXPECT_EQ(buy_res.final_order.status, OrderStatus::Filled);
    EXPECT_EQ(engine.book().active_order_count(), 1U);
    const Order* const resting = engine.book().find_order(3U);
    ASSERT_NE(resting, nullptr);
    EXPECT_EQ(resting->remaining_quantity, 50U);
    EXPECT_EQ(resting->status, OrderStatus::PartiallyFilled);
}

TEST(MatchingEngineTest, MultiLevelPriceSweepAndRemainderResting) {
    MatchingEngine engine(1U);

    static_cast<void>(
        engine.submit_order(Order(1U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 10U)));
    static_cast<void>(
        engine.submit_order(Order(2U, 1U, Side::Sell, OrderType::Limit, 10060, 150U, 20U)));
    static_cast<void>(
        engine.submit_order(Order(3U, 1U, Side::Sell, OrderType::Limit, 10070, 200U, 30U)));

    const OrderResult buy_res =
        engine.submit_order(Order(4U, 1U, Side::Buy, OrderType::Limit, 10065, 300U, 40U));

    ASSERT_EQ(buy_res.trades.size(), 2U);
    EXPECT_EQ(buy_res.trades[0].price, 10050);
    EXPECT_EQ(buy_res.trades[0].quantity, 100U);
    EXPECT_EQ(buy_res.trades[1].price, 10060);
    EXPECT_EQ(buy_res.trades[1].quantity, 150U);

    EXPECT_EQ(buy_res.final_order.status, OrderStatus::PartiallyFilled);
    EXPECT_EQ(buy_res.final_order.filled_quantity(), 250U);
    EXPECT_EQ(buy_res.final_order.remaining_quantity, 50U);

    EXPECT_EQ(engine.book().best_bid(), 10065);
    EXPECT_EQ(engine.book().best_bid_quantity(), 50U);
    EXPECT_EQ(engine.book().best_ask(), 10070);
    EXPECT_EQ(engine.book().best_ask_quantity(), 200U);
}

TEST(MatchingEngineTest, MarketOrdersSweepLiquidityAndNeverRest) {
    MatchingEngine engine(1U);

    // Market Buy on empty book cancels immediately with zero trades
    const OrderResult empty_mkt = engine.submit_order(
        Order(1U, 1U, Side::Buy, OrderType::Market, kMarketOrderPrice, 100U, 10U));
    EXPECT_TRUE(empty_mkt.trades.empty());
    EXPECT_EQ(empty_mkt.final_order.status, OrderStatus::Cancelled);
    EXPECT_TRUE(engine.book().empty());

    // Resting Bids across 2 levels totaling 300
    static_cast<void>(
        engine.submit_order(Order(2U, 1U, Side::Buy, OrderType::Limit, 10050, 100U, 20U)));
    static_cast<void>(
        engine.submit_order(Order(3U, 1U, Side::Buy, OrderType::Limit, 10040, 200U, 30U)));

    // Market Sell for 500 sweeps all 300 and cancels remaining 200 without resting
    const OrderResult mkt_sell = engine.submit_order(
        Order(4U, 1U, Side::Sell, OrderType::Market, kMarketOrderPrice, 500U, 40U));
    ASSERT_EQ(mkt_sell.trades.size(), 2U);
    EXPECT_EQ(mkt_sell.trades[0].price, 10050);
    EXPECT_EQ(mkt_sell.trades[1].price, 10040);
    EXPECT_EQ(mkt_sell.final_order.status, OrderStatus::Cancelled);
    EXPECT_EQ(mkt_sell.final_order.filled_quantity(), 300U);
    EXPECT_EQ(mkt_sell.final_order.remaining_quantity, 200U);
    EXPECT_TRUE(engine.book().empty());

    // Market Buy fully filled against resting Ask
    static_cast<void>(
        engine.submit_order(Order(5U, 1U, Side::Sell, OrderType::Limit, 10060, 200U, 50U)));
    const OrderResult mkt_buy = engine.submit_order(
        Order(6U, 1U, Side::Buy, OrderType::Market, kMarketOrderPrice, 80U, 60U));
    ASSERT_EQ(mkt_buy.trades.size(), 1U);
    EXPECT_EQ(mkt_buy.final_order.status, OrderStatus::Filled);
    EXPECT_EQ(engine.book().best_ask_quantity(), 120U);
}

TEST(MatchingEngineTest, CancellationAndRejectEdgeCases) {
    MatchingEngine engine(1U);

    static_cast<void>(
        engine.submit_order(Order(1U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 10U)));
    static_cast<void>(
        engine.submit_order(Order(2U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 20U)));
    static_cast<void>(
        engine.submit_order(Order(3U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 30U)));

    const auto cancelled_mid = engine.cancel_order(2U);
    ASSERT_TRUE(cancelled_mid.has_value());
    EXPECT_EQ(cancelled_mid->id, 2U);
    EXPECT_EQ(cancelled_mid->status, OrderStatus::Cancelled);

    EXPECT_EQ(engine.cancel_order(2U), std::nullopt);
    EXPECT_EQ(engine.cancel_order(999U), std::nullopt);

    const OrderResult buy_res =
        engine.submit_order(Order(4U, 1U, Side::Buy, OrderType::Limit, 10050, 150U, 40U));
    ASSERT_EQ(buy_res.trades.size(), 2U);
    EXPECT_EQ(buy_res.trades[0].seller_order_id, 1U);
    EXPECT_EQ(buy_res.trades[1].seller_order_id, 3U);
    EXPECT_EQ(engine.cancel_order(1U), std::nullopt);

    // Invalid / duplicate order rejections do not mutate book or produce trades
    const auto reject_wrong_inst =
        engine.submit_order(Order(10U, 2U, Side::Buy, OrderType::Limit, 10000, 10U, 50U));
    const auto reject_zero_id = engine.submit_order(
        Order(kInvalidOrderId, 1U, Side::Buy, OrderType::Limit, 10000, 10U, 51U));
    const auto reject_dup_id =
        engine.submit_order(Order(3U, 1U, Side::Buy, OrderType::Limit, 10000, 10U, 52U));
    const auto reject_nonpos_price =
        engine.submit_order(Order(11U, 1U, Side::Buy, OrderType::Limit, 0, 10U, 53U));
    const auto reject_zero_qty =
        engine.submit_order(Order(12U, 1U, Side::Buy, OrderType::Limit, 10000, 0U, 54U));

    EXPECT_EQ(reject_wrong_inst.final_order.status, OrderStatus::Rejected);
    EXPECT_EQ(reject_zero_id.final_order.status, OrderStatus::Rejected);
    EXPECT_EQ(reject_dup_id.final_order.status, OrderStatus::Rejected);
    EXPECT_EQ(reject_nonpos_price.final_order.status, OrderStatus::Rejected);
    EXPECT_EQ(reject_zero_qty.final_order.status, OrderStatus::Rejected);
    EXPECT_EQ(engine.book().active_order_count(), 1U);
    EXPECT_EQ(engine.book().best_ask_quantity(), 50U);
}

TEST(MatchingEngineTest, DeterministicTenThousandCommandSimulation) {
    struct Command {
        bool is_cancel{false};
        Order order{};
        OrderId cancel_id{kInvalidOrderId};
    };

    constexpr std::size_t kNumCommands = 10000U;
    std::mt19937_64 rng(42ULL);
    std::uniform_int_distribution<int> action_dist(0, 99);
    std::uniform_int_distribution<Price> price_dist(9990, 10010);
    std::uniform_int_distribution<Quantity> qty_dist(1U, 100U);

    std::vector<Command> commands;
    commands.reserve(kNumCommands);
    std::vector<OrderId> submitted_ids;
    submitted_ids.reserve(kNumCommands);

    OrderId next_id = 1U;
    for (std::size_t i = 0; i < kNumCommands; ++i) {
        const int action = action_dist(rng);
        if (action < 10 && !submitted_ids.empty()) {
            std::uniform_int_distribution<std::size_t> id_dist(0U, submitted_ids.size() - 1U);
            commands.push_back(Command{true, Order{}, submitted_ids[id_dist(rng)]});
            continue;
        }

        const Side side = (action_dist(rng) < 50) ? Side::Buy : Side::Sell;
        const OrderType type = (action < 25) ? OrderType::Market : OrderType::Limit;
        const Price price = (type == OrderType::Market) ? kMarketOrderPrice : price_dist(rng);
        const Quantity qty = qty_dist(rng);
        const Timestamp ts = static_cast<Timestamp>(i + 1U) * 1000U;

        const OrderId oid = next_id++;
        submitted_ids.push_back(oid);
        commands.push_back(Command{false, Order(oid, 1U, side, type, price, qty, ts), kInvalidOrderId});
    }

    MatchingEngine engine_a(1U);
    MatchingEngine engine_b(1U);

    for (const auto& cmd : commands) {
        if (cmd.is_cancel) {
            EXPECT_EQ(engine_a.cancel_order(cmd.cancel_id), engine_b.cancel_order(cmd.cancel_id));
        } else {
            const auto res_a = engine_a.submit_order(cmd.order);
            const auto res_b = engine_b.submit_order(cmd.order);
            EXPECT_EQ(res_a.final_order, res_b.final_order);
            EXPECT_EQ(res_a.trades, res_b.trades);
            EXPECT_EQ(res_a.sequence_number, res_b.sequence_number);
        }
    }

    EXPECT_GT(engine_a.trades().size(), 1000U);
    EXPECT_EQ(engine_a.trades(), engine_b.trades());
    EXPECT_EQ(engine_a.next_sequence_number(), engine_b.next_sequence_number());
    EXPECT_EQ(engine_a.next_trade_id(), engine_b.next_trade_id());
    EXPECT_EQ(engine_a.book().active_order_count(), engine_b.book().active_order_count());
    EXPECT_EQ(engine_a.book().get_depth(Side::Buy, 1000U),
              engine_b.book().get_depth(Side::Buy, 1000U));
    EXPECT_EQ(engine_a.book().get_depth(Side::Sell, 1000U),
              engine_b.book().get_depth(Side::Sell, 1000U));
}

template <typename EngineType>
void verify_buffer_reuse_for_engine() {
    EngineType engine(1U);
    std::vector<Trade> trade_buf;
    trade_buf.reserve(16U);
    const Trade* const initial_data = trade_buf.data();
    const std::size_t initial_cap = trade_buf.capacity();

    const auto r1 = engine.submit_order(
        Order(1U, 1U, Side::Sell, OrderType::Limit, 10050, 50U, 10U), trade_buf);
    EXPECT_EQ(r1.trade_count, 0U);
    EXPECT_TRUE(trade_buf.empty());
    EXPECT_EQ(trade_buf.data(), initial_data);
    EXPECT_EQ(trade_buf.capacity(), initial_cap);

    const auto r2 = engine.submit_order(
        Order(2U, 1U, Side::Sell, OrderType::Limit, 10060, 50U, 20U), trade_buf);
    EXPECT_EQ(r2.trade_count, 0U);
    EXPECT_TRUE(trade_buf.empty());
    EXPECT_EQ(trade_buf.data(), initial_data);
    EXPECT_EQ(trade_buf.capacity(), initial_cap);

    const auto cross_res = engine.submit_order(
        Order(3U, 1U, Side::Buy, OrderType::Limit, 10060, 75U, 30U), trade_buf);
    ASSERT_EQ(cross_res.trade_count, 2U);
    ASSERT_EQ(trade_buf.size(), 2U);
    EXPECT_EQ(trade_buf[0].price, 10050);
    EXPECT_EQ(trade_buf[0].quantity, 50U);
    EXPECT_EQ(trade_buf[1].price, 10060);
    EXPECT_EQ(trade_buf[1].quantity, 25U);
    EXPECT_EQ(cross_res.final_order.status, OrderStatus::Filled);
    EXPECT_EQ(trade_buf.data(), initial_data);
    EXPECT_EQ(trade_buf.capacity(), initial_cap);

    // Non-crossing resting order clears previous trades from trade_buf without reallocating.
    const auto rest_res = engine.submit_order(
        Order(4U, 1U, Side::Buy, OrderType::Limit, 9990, 20U, 40U), trade_buf);
    EXPECT_EQ(rest_res.trade_count, 0U);
    EXPECT_TRUE(trade_buf.empty());
    EXPECT_EQ(rest_res.final_order.status, OrderStatus::New);
    EXPECT_EQ(trade_buf.data(), initial_data);
    EXPECT_EQ(trade_buf.capacity(), initial_cap);

    // Populate trade_buf again, then verify unknown-instrument rejection clears it.
    const auto fill2 = engine.submit_order(
        Order(5U, 1U, Side::Buy, OrderType::Limit, 10060, 25U, 50U), trade_buf);
    ASSERT_EQ(fill2.trade_count, 1U);
    ASSERT_EQ(trade_buf.size(), 1U);

    const auto rej_inst = engine.submit_order(
        Order(10U, 99U, Side::Buy, OrderType::Limit, 10000, 10U, 60U), trade_buf);
    EXPECT_EQ(rej_inst.final_order.status, OrderStatus::Rejected);
    EXPECT_EQ(rej_inst.trade_count, 0U);
    EXPECT_TRUE(trade_buf.empty());
    EXPECT_EQ(trade_buf.data(), initial_data);
    EXPECT_EQ(trade_buf.capacity(), initial_cap);

    // Populate trade_buf again, then verify invalid-order rejection clears it.
    const auto fill3 = engine.submit_order(
        Order(6U, 1U, Side::Sell, OrderType::Limit, 9990, 10U, 70U), trade_buf);
    ASSERT_EQ(fill3.trade_count, 1U);
    ASSERT_EQ(trade_buf.size(), 1U);

    const auto rej_qty = engine.submit_order(
        Order(11U, 1U, Side::Buy, OrderType::Limit, 10000, 0U, 80U), trade_buf);
    EXPECT_EQ(rej_qty.final_order.status, OrderStatus::Rejected);
    EXPECT_EQ(rej_qty.trade_count, 0U);
    EXPECT_TRUE(trade_buf.empty());
    EXPECT_EQ(trade_buf.data(), initial_data);
    EXPECT_EQ(trade_buf.capacity(), initial_cap);
}

TEST(MatchingEngineTest, BufferReusingSubmitOrderAvoidsReallocationAndClearsStaleTrades) {
    static_assert(std::is_trivially_copyable_v<OrderExecutionResult>);
    verify_buffer_reuse_for_engine<MatchingEngine>();
    verify_buffer_reuse_for_engine<FastMatchingEngine>();
}

TEST(MatchingEngineTest, BufferReusingSubmitOrderMatchesAllocatingOverloadBitForBit) {
    struct Command {
        bool is_cancel{false};
        Order order{};
        OrderId cancel_id{kInvalidOrderId};
    };

    constexpr std::size_t kNumCommands = 2000U;
    std::mt19937_64 rng(777ULL);
    std::uniform_int_distribution<int> action_dist(0, 99);
    std::uniform_int_distribution<Price> price_dist(9990, 10010);
    std::uniform_int_distribution<Quantity> qty_dist(1U, 100U);

    std::vector<Command> commands;
    commands.reserve(kNumCommands);
    std::vector<OrderId> submitted_ids;
    submitted_ids.reserve(kNumCommands);

    OrderId next_id = 1U;
    for (std::size_t i = 0U; i < kNumCommands; ++i) {
        const int action = action_dist(rng);
        if (action < 10 && !submitted_ids.empty()) {
            std::uniform_int_distribution<std::size_t> id_dist(0U, submitted_ids.size() - 1U);
            commands.push_back(Command{true, Order{}, submitted_ids[id_dist(rng)]});
            continue;
        }
        const Side side = (action_dist(rng) < 50) ? Side::Buy : Side::Sell;
        const OrderType type = (action < 25) ? OrderType::Market : OrderType::Limit;
        const Price price = (type == OrderType::Market) ? kMarketOrderPrice : price_dist(rng);
        const Quantity qty = qty_dist(rng);
        const Timestamp ts = static_cast<Timestamp>(i + 1U) * 1000U;

        const OrderId oid = next_id++;
        submitted_ids.push_back(oid);
        commands.push_back(Command{false, Order(oid, 1U, side, type, price, qty, ts), kInvalidOrderId});
    }

    MatchingEngine stl_alloc(1U);
    MatchingEngine stl_reuse(1U);
    FastMatchingEngine fast_reuse(1U);
    stl_reuse.reserve_trades(1024U);
    fast_reuse.reserve_trades(1024U);

    std::vector<Trade> stl_buf;
    std::vector<Trade> fast_buf;
    stl_buf.reserve(64U);
    fast_buf.reserve(64U);

    for (const auto& cmd : commands) {
        if (cmd.is_cancel) {
            const auto alloc_cancel = stl_alloc.cancel_order(cmd.cancel_id);
            EXPECT_EQ(stl_reuse.cancel_order(cmd.cancel_id), alloc_cancel);
            EXPECT_EQ(fast_reuse.cancel_order(cmd.cancel_id), alloc_cancel);
        } else {
            const auto alloc_res = stl_alloc.submit_order(cmd.order);
            const auto stl_exec = stl_reuse.submit_order(cmd.order, stl_buf);
            const auto fast_exec = fast_reuse.submit_order(cmd.order, fast_buf);

            EXPECT_EQ(stl_exec.final_order, alloc_res.final_order);
            EXPECT_EQ(fast_exec.final_order, alloc_res.final_order);
            EXPECT_EQ(stl_exec.sequence_number, alloc_res.sequence_number);
            EXPECT_EQ(fast_exec.sequence_number, alloc_res.sequence_number);
            EXPECT_EQ(stl_exec.trade_count, alloc_res.trades.size());
            EXPECT_EQ(fast_exec.trade_count, alloc_res.trades.size());
            EXPECT_EQ(stl_buf, alloc_res.trades);
            EXPECT_EQ(fast_buf, alloc_res.trades);
        }
    }

    EXPECT_GT(stl_reuse.trades().size(), 100U);
    EXPECT_EQ(stl_reuse.trades(), stl_alloc.trades());
    EXPECT_EQ(fast_reuse.trades(), stl_alloc.trades());
    EXPECT_EQ(stl_reuse.next_sequence_number(), stl_alloc.next_sequence_number());
    EXPECT_EQ(fast_reuse.next_sequence_number(), stl_alloc.next_sequence_number());
    EXPECT_EQ(stl_reuse.next_trade_id(), stl_alloc.next_trade_id());
    EXPECT_EQ(fast_reuse.next_trade_id(), stl_alloc.next_trade_id());
    EXPECT_EQ(stl_reuse.book().get_depth(Side::Buy, 1000U),
              stl_alloc.book().get_depth(Side::Buy, 1000U));
    EXPECT_EQ(fast_reuse.book().get_depth(Side::Buy, 1000U),
              stl_alloc.book().get_depth(Side::Buy, 1000U));
    EXPECT_EQ(stl_reuse.book().get_depth(Side::Sell, 1000U),
              stl_alloc.book().get_depth(Side::Sell, 1000U));
    EXPECT_EQ(fast_reuse.book().get_depth(Side::Sell, 1000U),
              stl_alloc.book().get_depth(Side::Sell, 1000U));
}

TEST(MatchingEngineTest, UnretainedTradeHistoryBoundsMemoryAndTracksTotalCount) {
    FastMatchingEngine engine(1U);
    EXPECT_TRUE(engine.retain_trade_history());
    engine.set_retain_trade_history(false);
    EXPECT_FALSE(engine.retain_trade_history());

    std::vector<Trade> trades_out;
    static_cast<void>(engine.submit_order(
        Order(1U, 1U, Side::Sell, OrderType::Limit, 10050, 50U, 10U), trades_out));
    static_cast<void>(engine.submit_order(
        Order(2U, 1U, Side::Sell, OrderType::Limit, 10060, 50U, 20U), trades_out));
    const auto exec = engine.submit_order(
        Order(3U, 1U, Side::Buy, OrderType::Limit, 10060, 80U, 30U), trades_out);

    EXPECT_EQ(exec.trade_count, 2U);
    EXPECT_EQ(trades_out.size(), 2U);
    EXPECT_TRUE(engine.trades().empty());
    EXPECT_EQ(engine.total_trade_count(), 2U);

    // Re-enable retention, record one trade, and verify clear_trades() preserves total_trade_count().
    engine.set_retain_trade_history(true);
    const auto exec2 = engine.submit_order(
        Order(4U, 1U, Side::Buy, OrderType::Limit, 10060, 20U, 40U), trades_out);
    EXPECT_EQ(exec2.trade_count, 1U);
    EXPECT_EQ(engine.trades().size(), 1U);
    EXPECT_EQ(engine.total_trade_count(), 3U);

    engine.clear_trades();
    EXPECT_TRUE(engine.trades().empty());
    EXPECT_EQ(engine.total_trade_count(), 3U);
}

template <typename EngineType>
void verify_non_new_status_rejection() {
    EngineType engine(1U);
    ASSERT_EQ(engine.submit_order(Order(1U, 1U, Side::Sell, OrderType::Limit, 10050, 50U, 10U))
                  .final_order.status,
              OrderStatus::New);

    const OrderStatus bad_statuses[] = {
        OrderStatus::Cancelled,
        OrderStatus::Filled,
        OrderStatus::PartiallyFilled,
        OrderStatus::Rejected,
    };

    OrderId next_id = 10U;
    for (const OrderStatus bad_status : bad_statuses) {
        Order registered_order(next_id++, 1U, Side::Buy, OrderType::Limit, 10050, 10U, 20U);
        registered_order.status = bad_status;
        OrderResult res_reg{};
        EXPECT_NO_THROW(res_reg = engine.submit_order(registered_order));
        EXPECT_EQ(res_reg.final_order.status, OrderStatus::Rejected);
        EXPECT_TRUE(res_reg.trades.empty());

        Order unknown_inst_order(next_id++, 99U, Side::Buy, OrderType::Limit, 10050, 10U, 21U);
        unknown_inst_order.status = bad_status;
        OrderResult res_unk{};
        EXPECT_NO_THROW(res_unk = engine.submit_order(unknown_inst_order));
        EXPECT_EQ(res_unk.final_order.status, OrderStatus::Rejected);
        EXPECT_TRUE(res_unk.trades.empty());
    }

    EXPECT_EQ(engine.book().active_order_count(), 1U);
    EXPECT_EQ(engine.book().best_ask_quantity(), 50U);
    EXPECT_TRUE(engine.trades().empty());
}

TEST(MatchingEngineTest, RejectsNonNewStatusOrdersWithoutThrowing) {
    verify_non_new_status_rejection<MatchingEngine>();
    verify_non_new_status_rejection<FastMatchingEngine>();
}

}  // namespace martingale::tests
