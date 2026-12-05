#include <gtest/gtest.h>
#include <martingale/engine/matching_engine.hpp>
#include <martingale/gateway/order_gateway.hpp>
#include <martingale/journal/event_journal.hpp>
#include <martingale/market_data/market_data_publisher.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace martingale::tests {

TEST(JournalAndMarketDataTest, EventJournalRecordsCommandsTradesAndLifecycleEvents) {
    static_assert(std::is_trivially_copyable_v<JournalRecord>);

    EventJournal journal;
    EXPECT_TRUE(journal.empty());
    EXPECT_EQ(journal.size(), 0U);

    MatchingEngine engine(1U);
    ASSERT_TRUE(engine.register_instrument(2U));
    journal.record_register_instrument(2U, 100U);

    const Order o1(1U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 200U);
    const auto r1 = engine.submit_order(o1);
    journal.record_submission(o1, r1);

    const Order o2(2U, 1U, Side::Buy, OrderType::Limit, 10050, 40U, 300U);
    const auto r2 = engine.submit_order(o2);
    journal.record_submission(o2, r2);

    const auto c1 = engine.cancel_order(1U, 1U);
    journal.record_cancellation(1U, 1U, c1, engine.next_sequence_number() - 1U, 400U);

    ASSERT_EQ(journal.size(), 8U);
    EXPECT_EQ(journal.records()[0].type, JournalEventType::RegisterInstrument);
    EXPECT_EQ(journal.records()[1].type, JournalEventType::SubmitOrder);
    EXPECT_EQ(journal.records()[2].type, JournalEventType::OrderAccepted);
    EXPECT_EQ(journal.records()[3].type, JournalEventType::SubmitOrder);
    EXPECT_EQ(journal.records()[4].type, JournalEventType::OrderAccepted);
    EXPECT_EQ(journal.records()[5].type, JournalEventType::TradeExecuted);
    EXPECT_EQ(journal.records()[6].type, JournalEventType::CancelOrder);
    EXPECT_EQ(journal.records()[7].type, JournalEventType::OrderCancelled);

    for (std::size_t i = 0; i < journal.size(); ++i) {
        EXPECT_EQ(journal.records()[i].journal_sequence, i + 1U);
    }
}

TEST(JournalAndMarketDataTest, EventJournalBinarySerializationRoundTrip) {
    EventJournal original;
    original.record_register_instrument(2U, 50U);

    const Order o1(10U, 1U, Side::Buy, OrderType::Limit, 9950, 75U, 100U);
    MatchingEngine engine(1U);
    const auto res = engine.submit_order(o1);
    original.record_submission(o1, res);

    std::stringstream ss(std::ios::in | std::ios::out | std::ios::binary);
    original.save_to_stream(ss);

    ss.seekg(0);
    const EventJournal loaded = EventJournal::load_from_stream(ss);
    ASSERT_EQ(loaded.size(), original.size());
    for (std::size_t i = 0; i < original.size(); ++i) {
        EXPECT_EQ(loaded.records()[i], original.records()[i]);
    }

    std::stringstream bad_stream("BADMAGIC12345678", std::ios::in | std::ios::binary);
    EXPECT_THROW(static_cast<void>(EventJournal::load_from_stream(bad_stream)), std::runtime_error);
}

TEST(JournalAndMarketDataTest, DeterministicStateReconstructionViaReplayEngine) {
    MatchingEngine live_engine(1U);
    EventJournal journal;

    ASSERT_TRUE(live_engine.register_instrument(2U));
    journal.record_register_instrument(2U, 10U);

    const std::vector<Order> orders = {
        Order(1U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 100U),
        Order(2U, 1U, Side::Sell, OrderType::Limit, 10060, 150U, 200U),
        Order(3U, 1U, Side::Buy, OrderType::Limit, 10055, 120U, 300U),
        Order(4U, 2U, Side::Buy, OrderType::Limit, 5000, 80U, 400U),
        Order(5U, 2U, Side::Sell, OrderType::Market, kMarketOrderPrice, 50U, 500U),
        Order(6U, 1U, Side::Buy, OrderType::Market, kMarketOrderPrice, 50U, 600U),
    };

    for (const auto& order : orders) {
        const auto res = live_engine.submit_order(order);
        journal.record_submission(order, res);
    }

    const auto cancel_res = live_engine.cancel_order(2U, 4U);
    journal.record_cancellation(2U, 4U, cancel_res, live_engine.next_sequence_number() - 1U, 700U);

    // Serialize + reload before replaying to verify full disk/stream reconstruction
    std::stringstream wire(std::ios::in | std::ios::out | std::ios::binary);
    journal.save_to_stream(wire);
    wire.seekg(0);
    const EventJournal reloaded = EventJournal::load_from_stream(wire);

    MatchingEngine replayed_engine(1U);
    const ReplayVerificationResult replay_status = ReplayEngine::replay_into(reloaded, replayed_engine);

    EXPECT_TRUE(replay_status.matches_recorded_events);
    EXPECT_EQ(replay_status.commands_replayed, 8U);
    EXPECT_EQ(replay_status.trades_replayed, live_engine.trades().size());
    EXPECT_EQ(replayed_engine.trades(), live_engine.trades());
    EXPECT_EQ(replayed_engine.next_sequence_number(), live_engine.next_sequence_number());
    EXPECT_EQ(replayed_engine.next_trade_id(), live_engine.next_trade_id());
    EXPECT_EQ(replayed_engine.book(1U).get_depth(Side::Buy, 100U),
              live_engine.book(1U).get_depth(Side::Buy, 100U));
    EXPECT_EQ(replayed_engine.book(1U).get_depth(Side::Sell, 100U),
              live_engine.book(1U).get_depth(Side::Sell, 100U));
    EXPECT_EQ(replayed_engine.book(2U).get_depth(Side::Buy, 100U),
              live_engine.book(2U).get_depth(Side::Buy, 100U));
    EXPECT_EQ(replayed_engine.book(2U).get_depth(Side::Sell, 100U),
              live_engine.book(2U).get_depth(Side::Sell, 100U));
}

TEST(JournalAndMarketDataTest, MarketDataPublisherEmitsOrderTradeAndBboDeltaEvents) {
    MatchingEngine engine(1U);
    MarketDataPublisher publisher;

    // 1. Best ask set at 10050 -> emits OrderAccepted + BestBidOfferUpdate
    const Order o1(1U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 10U);
    publisher.on_order_processed(engine.submit_order(o1), engine.book(1U));

    ASSERT_EQ(publisher.events().size(), 2U);
    EXPECT_EQ(publisher.events()[0].type, MarketDataEventType::OrderAccepted);
    EXPECT_EQ(publisher.events()[1].type, MarketDataEventType::BestBidOfferUpdate);
    EXPECT_EQ(publisher.events()[1].bbo.best_ask, 10050);
    EXPECT_EQ(publisher.events()[1].bbo.best_ask_quantity, 100U);

    // 2. Deeper ask at 10075 does NOT change BBO -> emits OrderAccepted only
    const Order o2(2U, 1U, Side::Sell, OrderType::Limit, 10075, 50U, 20U);
    publisher.on_order_processed(engine.submit_order(o2), engine.book(1U));

    ASSERT_EQ(publisher.events().size(), 3U);
    EXPECT_EQ(publisher.events()[2].type, MarketDataEventType::OrderAccepted);

    // 3. Aggressive buy fills o1 completely -> emits OrderAccepted + TradeExecuted + BboUpdate (10075)
    const Order o3(3U, 1U, Side::Buy, OrderType::Limit, 10050, 100U, 30U);
    publisher.on_order_processed(engine.submit_order(o3), engine.book(1U));

    ASSERT_EQ(publisher.events().size(), 6U);
    EXPECT_EQ(publisher.events()[3].type, MarketDataEventType::OrderAccepted);
    EXPECT_EQ(publisher.events()[4].type, MarketDataEventType::TradeExecuted);
    EXPECT_EQ(publisher.events()[4].trade.price, 10050);
    EXPECT_EQ(publisher.events()[5].type, MarketDataEventType::BestBidOfferUpdate);
    EXPECT_EQ(publisher.events()[5].bbo.best_ask, 10075);
    EXPECT_EQ(publisher.events()[5].bbo.best_ask_quantity, 50U);

    ASSERT_TRUE(publisher.last_bbo(1U).has_value());
    EXPECT_EQ(publisher.last_bbo(1U)->best_ask, 10075);
}

TEST(JournalAndMarketDataTest, MarketDataPublisherCancellationUpdatesBbo) {
    MatchingEngine engine(1U);
    MarketDataPublisher publisher;

    const Order o1(1U, 1U, Side::Buy, OrderType::Limit, 10000, 100U, 10U);
    const Order o2(2U, 1U, Side::Buy, OrderType::Limit, 9990, 200U, 20U);
    publisher.on_order_processed(engine.submit_order(o1), engine.book(1U));
    publisher.on_order_processed(engine.submit_order(o2), engine.book(1U));
    const std::size_t count_before = publisher.events().size();

    // Cancelling deeper level o2 emits OrderCancelled without BestBidOfferUpdate
    const auto c2 = engine.cancel_order(1U, 2U);
    ASSERT_TRUE(c2.has_value());
    publisher.on_order_cancelled(*c2, engine.book(1U), 30U);
    ASSERT_EQ(publisher.events().size(), count_before + 1U);
    EXPECT_EQ(publisher.events().back().type, MarketDataEventType::OrderCancelled);

    // Cancelling best bid o1 emits OrderCancelled + BestBidOfferUpdate (empty bid)
    const auto c1 = engine.cancel_order(1U, 1U);
    ASSERT_TRUE(c1.has_value());
    publisher.on_order_cancelled(*c1, engine.book(1U), 40U);
    ASSERT_EQ(publisher.events().size(), count_before + 3U);
    EXPECT_EQ(publisher.events()[count_before + 1U].type, MarketDataEventType::OrderCancelled);
    EXPECT_EQ(publisher.events()[count_before + 2U].type, MarketDataEventType::BestBidOfferUpdate);
    EXPECT_EQ(publisher.events()[count_before + 2U].bbo.best_bid, std::nullopt);
}

TEST(JournalAndMarketDataTest, MarketDataPublisherGeneratesConfigurableL2Snapshots) {
    MatchingEngine engine(1U);
    std::vector<MarketDataEvent> callback_log;
    MarketDataPublisher publisher(
        [&callback_log](const MarketDataEvent& event) { callback_log.push_back(event); });

    static_cast<void>(engine.submit_order(Order(1U, 1U, Side::Buy, OrderType::Limit, 10000, 10U, 1U)));
    static_cast<void>(engine.submit_order(Order(2U, 1U, Side::Buy, OrderType::Limit, 9990, 20U, 2U)));
    static_cast<void>(engine.submit_order(Order(3U, 1U, Side::Buy, OrderType::Limit, 9980, 30U, 3U)));
    static_cast<void>(engine.submit_order(Order(4U, 1U, Side::Sell, OrderType::Limit, 10010, 15U, 4U)));
    static_cast<void>(engine.submit_order(Order(5U, 1U, Side::Sell, OrderType::Limit, 10020, 25U, 5U)));

    const OrderBookSnapshot snap = publisher.capture_snapshot(engine.book(1U), 2U, 9999U);

    EXPECT_EQ(snap.instrument_id, 1U);
    EXPECT_EQ(snap.timestamp, 9999U);
    EXPECT_EQ(snap.bids.size(), 2U);
    EXPECT_EQ(snap.asks.size(), 2U);
    EXPECT_EQ(snap.bids[0], (DepthLevel{10000, 10U, 1U}));
    EXPECT_EQ(snap.bids[1], (DepthLevel{9990, 20U, 1U}));
    EXPECT_EQ(snap.asks[0], (DepthLevel{10010, 15U, 1U}));
    EXPECT_EQ(snap.asks[1], (DepthLevel{10020, 25U, 1U}));

    ASSERT_EQ(callback_log.size(), 1U);
    EXPECT_EQ(callback_log[0].type, MarketDataEventType::BookSnapshot);
    EXPECT_EQ(callback_log[0].md_sequence, snap.md_sequence);
}

TEST(JournalAndMarketDataTest, AppendOnlyWalRoundTripAndPartialTailTolerance) {
    FastMatchingEngine live_engine(1U);
    EventJournal writer_journal;
    std::vector<Trade> trade_buf;

    std::stringstream wal_stream(std::ios::in | std::ios::out | std::ios::binary);
    EventJournal::write_append_header(wal_stream);

    const Order o1(1U, 1U, Side::Sell, OrderType::Limit, 10050, 100U, 10U);
    const auto r1 = live_engine.submit_order(o1, trade_buf);
    writer_journal.record_submission(o1, r1, trade_buf);
    static_cast<void>(writer_journal.append_records_to_stream(wal_stream, 0U));
    writer_journal.discard_records_keep_sequence();

    const Order o2(2U, 1U, Side::Buy, OrderType::Limit, 10050, 40U, 20U);
    const auto r2 = live_engine.submit_order(o2, trade_buf);
    writer_journal.record_submission(o2, r2, trade_buf);
    static_cast<void>(writer_journal.append_records_to_stream(wal_stream, 0U));
    writer_journal.discard_records_keep_sequence();

    // Append truncated partial bytes simulating an abrupt SIGKILL mid-write
    const std::string truncated_tail(16U, '\x5A');
    wal_stream.write(truncated_tail.data(), static_cast<std::streamsize>(truncated_tail.size()));

    wal_stream.seekg(0);
    const EventJournal loaded = EventJournal::load_from_stream(wal_stream);
    EXPECT_EQ(loaded.size(), 5U);  // Submit(o1), Accepted(o1), Submit(o2), Accepted(o2), Trade

    FastMatchingEngine replayed_engine(1U);
    const ReplayVerificationResult replay_status = ReplayEngine::replay_into(loaded, replayed_engine);
    EXPECT_TRUE(replay_status.matches_recorded_events);
    EXPECT_EQ(replay_status.commands_replayed, 2U);
    EXPECT_EQ(replay_status.trades_replayed, 1U);
    EXPECT_EQ(replayed_engine.book().best_ask(), 10050);
    EXPECT_EQ(replayed_engine.book().best_ask_quantity(), 60U);
}

TEST(JournalAndMarketDataTest, EventJournalLoadRejectsCorruptedHeaderCountAndInvalidEnums) {
    const auto make_header = [](std::uint64_t count) {
        std::string raw("MTGLJRN1", 8U);
        raw.append(reinterpret_cast<const char*>(&count), sizeof(count));
        return raw;
    };

    // Count exceeding kMaxRecordCount and near-UINT64_MAX must throw instead of OOMing.
    for (const std::uint64_t bad_count :
         {EventJournal::kMaxRecordCount + 1U, std::numeric_limits<std::uint64_t>::max() - 1U}) {
        std::stringstream ss(make_header(bad_count), std::ios::in | std::ios::binary);
        EXPECT_THROW(static_cast<void>(EventJournal::load_from_stream(ss)), std::runtime_error);
    }

    // Truncated stream (count = 5 with only 1 record of payload) must throw.
    {
        std::string raw = make_header(5U);
        JournalRecord rec{};
        rec.journal_sequence = 1U;
        rec.type = JournalEventType::RegisterInstrument;
        rec.instrument_id = 2U;
        raw.append(reinterpret_cast<const char*>(&rec), sizeof(rec));
        std::stringstream ss(raw, std::ios::in | std::ios::binary);
        EXPECT_THROW(static_cast<void>(EventJournal::load_from_stream(ss)), std::runtime_error);
    }

    // Invalid JournalEventType (99) must throw in both counted and append-only streams.
    {
        JournalRecord bad_type{};
        bad_type.journal_sequence = 1U;
        bad_type.type = static_cast<JournalEventType>(99U);

        std::string counted = make_header(1U);
        counted.append(reinterpret_cast<const char*>(&bad_type), sizeof(bad_type));
        std::stringstream ss_counted(counted, std::ios::in | std::ios::binary);
        EXPECT_THROW(static_cast<void>(EventJournal::load_from_stream(ss_counted)),
                     std::runtime_error);

        std::string append = make_header(EventJournal::kAppendOnlySentinelCount);
        append.append(reinterpret_cast<const char*>(&bad_type), sizeof(bad_type));
        std::stringstream ss_append(append, std::ios::in | std::ios::binary);
        EXPECT_THROW(static_cast<void>(EventJournal::load_from_stream(ss_append)),
                     std::runtime_error);
    }

    // Invalid OrderStatus (99) in OrderAccepted must throw.
    {
        JournalRecord bad_status{};
        bad_status.journal_sequence = 1U;
        bad_status.type = JournalEventType::OrderAccepted;
        bad_status.order = Order(1U, 1U, Side::Buy, OrderType::Limit, 10000, 10U, 1U);
        bad_status.order.status = static_cast<OrderStatus>(99U);

        std::string raw = make_header(1U);
        raw.append(reinterpret_cast<const char*>(&bad_status), sizeof(bad_status));
        std::stringstream ss(raw, std::ios::in | std::ios::binary);
        EXPECT_THROW(static_cast<void>(EventJournal::load_from_stream(ss)), std::runtime_error);
    }
}

TEST(JournalAndMarketDataTest, EventJournalSerializationZeroesPaddingBytes) {
    // Dirty the stack representation of an Order with 0xAB before populating fields.
    Order dirty_order;
    std::memset(static_cast<void*>(&dirty_order), 0xAB, sizeof(dirty_order));
    dirty_order.id = 1U;
    dirty_order.price = 10000;
    dirty_order.initial_quantity = 25U;
    dirty_order.remaining_quantity = 25U;
    dirty_order.timestamp = 100U;
    dirty_order.instrument_id = 1U;
    dirty_order.side = Side::Buy;
    dirty_order.type = OrderType::Limit;
    dirty_order.status = OrderStatus::New;

    EventJournal journal;
    journal.record_submit_order(dirty_order);

    const auto check_zero_padding = [](const std::string& bytes, std::size_t header_bytes) {
        ASSERT_EQ(bytes.size(), header_bytes + sizeof(JournalRecord));
        const char* const rec_bytes = bytes.data() + header_bytes;
        const std::size_t order_off = offsetof(JournalRecord, order);
        const std::size_t flags_end = offsetof(JournalRecord, flags) + sizeof(std::uint8_t);
        for (std::size_t i = flags_end; i < order_off; ++i) {
            EXPECT_EQ(static_cast<unsigned char>(rec_bytes[i]), 0U);
        }
        const std::size_t order_end = order_off + sizeof(Order);
        const std::size_t trade_off = offsetof(JournalRecord, trade);
        for (std::size_t i = order_end; i < trade_off; ++i) {
            EXPECT_EQ(static_cast<unsigned char>(rec_bytes[i]), 0U);
        }
        const std::size_t status_end =
            order_off + offsetof(Order, status) + sizeof(OrderStatus);
        for (std::size_t i = status_end; i < order_end; ++i) {
            EXPECT_EQ(static_cast<unsigned char>(rec_bytes[i]), 0U);
        }
    };

    std::stringstream counted_ss(std::ios::in | std::ios::out | std::ios::binary);
    journal.save_to_stream(counted_ss);
    check_zero_padding(counted_ss.str(), 16U);

    std::stringstream append_ss(std::ios::in | std::ios::out | std::ios::binary);
    EventJournal::write_append_header(append_ss);
    static_cast<void>(journal.append_records_to_stream(append_ss, 0U));
    check_zero_padding(append_ss.str(), 16U);
}

TEST(JournalAndMarketDataTest, ReplayEngineDetectsTruncatedTradesMissingEventsAndSkipsGatewayRejects) {
    // 1. Missing OrderAccepted
    {
        EventJournal j;
        j.record_submit_order(Order(1U, 1U, Side::Buy, OrderType::Limit, 10000, 10U, 1U));
        MatchingEngine replay_eng(1U);
        const auto res = ReplayEngine::replay_into(j, replay_eng);
        EXPECT_FALSE(res.matches_recorded_events);
    }

    // 2. Truncated 2nd TradeExecuted from a 2-fill sweep
    {
        MatchingEngine live(1U);
        EventJournal j;
        const Order s1(1U, 1U, Side::Sell, OrderType::Limit, 10050, 30U, 10U);
        const Order s2(2U, 1U, Side::Sell, OrderType::Limit, 10050, 30U, 20U);
        const Order b1(3U, 1U, Side::Buy, OrderType::Limit, 10050, 50U, 30U);
        j.record_submission(s1, live.submit_order(s1));
        j.record_submission(s2, live.submit_order(s2));
        const auto b1_res = live.submit_order(b1);
        ASSERT_EQ(b1_res.trades.size(), 2U);
        j.record_submit_order(b1);
        j.record_order_accepted(b1_res.final_order, b1_res.sequence_number);
        j.record_trade(b1_res.trades[0]);  // Intentionally omit b1_res.trades[1]

        MatchingEngine replay_eng(1U);
        const auto res = ReplayEngine::replay_into(j, replay_eng);
        EXPECT_FALSE(res.matches_recorded_events);
    }

    // 3. Missing OrderCancelled after cancelling an active order
    {
        MatchingEngine live(1U);
        EventJournal j;
        const Order o1(1U, 1U, Side::Buy, OrderType::Limit, 10000, 10U, 10U);
        j.record_submission(o1, live.submit_order(o1));
        j.record_cancel_command(1U, 1U, 20U);  // Intentionally omit OrderCancelled

        MatchingEngine replay_eng(1U);
        const auto res = ReplayEngine::replay_into(j, replay_eng);
        EXPECT_FALSE(res.matches_recorded_events);
    }

    // 4. Gateway-rejected order recorded via record_submission() skips engine submission on replay
    {
        MatchingEngine live(1U);
        OrderGateway gateway(live);
        EventJournal j;

        const Order bad_order(kInvalidOrderId, 1U, Side::Buy, OrderType::Limit, 10000, 10U, 10U);
        const auto bad_gw = gateway.validate_and_submit(bad_order);
        ASSERT_FALSE(bad_gw.accepted);
        j.record_submission(bad_order, bad_gw.engine_result);

        const Order good_order(1U, 1U, Side::Buy, OrderType::Limit, 10000, 25U, 20U);
        const auto good_gw = gateway.validate_and_submit(good_order);
        ASSERT_TRUE(good_gw.accepted);
        j.record_submission(good_order, good_gw.engine_result);

        MatchingEngine replay_eng(1U);
        const auto res = ReplayEngine::replay_into(j, replay_eng);
        EXPECT_TRUE(res.matches_recorded_events);
        EXPECT_EQ(res.commands_replayed, 2U);
        EXPECT_EQ(replay_eng.next_sequence_number(), live.next_sequence_number());
        EXPECT_EQ(replay_eng.book().best_bid(), 10000);
        EXPECT_EQ(replay_eng.book().best_bid_quantity(), 25U);
    }
}

}  // namespace martingale::tests
