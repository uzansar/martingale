#ifndef MARTINGALE_JOURNAL_EVENT_JOURNAL_HPP
#define MARTINGALE_JOURNAL_EVENT_JOURNAL_HPP

#include <martingale/core/order.hpp>
#include <martingale/core/trade.hpp>
#include <martingale/core/types.hpp>
#include <martingale/engine/matching_engine.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <istream>
#include <limits>
#include <optional>
#include <ostream>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace martingale {

/// Discriminator for entries stored in the sequential EventJournal.
enum class JournalEventType : std::uint8_t {
    RegisterInstrument = 0,
    SubmitOrder = 1,
    CancelOrder = 2,
    OrderAccepted = 3,
    OrderCancelled = 4,
    TradeExecuted = 5,
};

inline constexpr std::uint8_t kJournalFlagUserOrder{0x01U};
inline constexpr std::uint8_t kJournalFlagGatewayRejected{0x02U};

/// Checks whether a JournalEventType value matches one of the defined enumerators.
[[nodiscard]] constexpr bool is_valid_journal_event_type(JournalEventType type) noexcept {
    switch (type) {
        case JournalEventType::RegisterInstrument:
        case JournalEventType::SubmitOrder:
        case JournalEventType::CancelOrder:
        case JournalEventType::OrderAccepted:
        case JournalEventType::OrderCancelled:
        case JournalEventType::TradeExecuted:
            return true;
    }
    return false;
}

/// Checks whether an OrderStatus value matches one of the defined enumerators.
[[nodiscard]] constexpr bool is_valid_journal_order_status(OrderStatus status) noexcept {
    switch (status) {
        case OrderStatus::New:
        case OrderStatus::PartiallyFilled:
        case OrderStatus::Filled:
        case OrderStatus::Cancelled:
        case OrderStatus::Rejected:
            return true;
    }
    return false;
}

/// Fixed-layout, trivially copyable record stored sequentially in EventJournal.
struct alignas(kCacheLineSize) JournalRecord {
    SequenceNumber journal_sequence{0};
    SequenceNumber engine_sequence{0};
    Timestamp timestamp{0};
    InstrumentId instrument_id{kInvalidInstrumentId};
    JournalEventType type{JournalEventType::SubmitOrder};
    std::uint8_t flags{0U};
    Order order{};
    Trade trade{};

    [[nodiscard]] constexpr bool operator==(const JournalRecord&) const noexcept = default;
};

static_assert(std::is_trivially_copyable_v<JournalRecord>);

/// Append-only sequential command and event journal supporting binary stream
/// serialization and deterministic replay verification.
class EventJournal {
public:
    void record_register_instrument(InstrumentId instrument_id, Timestamp ts = 0U) {
        JournalRecord rec{};
        rec.journal_sequence = next_journal_sequence_++;
        rec.timestamp = ts;
        rec.instrument_id = instrument_id;
        rec.type = JournalEventType::RegisterInstrument;
        records_.push_back(rec);
    }

    void record_submit_order(const Order& order, std::uint8_t flags = 0U) {
        JournalRecord rec{};
        rec.journal_sequence = next_journal_sequence_++;
        rec.timestamp = order.timestamp;
        rec.instrument_id = order.instrument_id;
        rec.type = JournalEventType::SubmitOrder;
        rec.flags = flags;
        rec.order = order;
        records_.push_back(rec);
    }

    void record_cancel_command(InstrumentId instrument_id, OrderId order_id, Timestamp ts = 0U) {
        JournalRecord rec{};
        rec.journal_sequence = next_journal_sequence_++;
        rec.timestamp = ts;
        rec.instrument_id = instrument_id;
        rec.type = JournalEventType::CancelOrder;
        rec.order.id = order_id;
        rec.order.instrument_id = instrument_id;
        records_.push_back(rec);
    }

    void record_order_accepted(const Order& final_order, SequenceNumber engine_seq) {
        JournalRecord rec{};
        rec.journal_sequence = next_journal_sequence_++;
        rec.engine_sequence = engine_seq;
        rec.timestamp = final_order.timestamp;
        rec.instrument_id = final_order.instrument_id;
        rec.type = JournalEventType::OrderAccepted;
        rec.order = final_order;
        records_.push_back(rec);
    }

    void record_order_cancelled(const Order& cancelled_order, SequenceNumber engine_seq,
                                Timestamp ts = 0U) {
        JournalRecord rec{};
        rec.journal_sequence = next_journal_sequence_++;
        rec.engine_sequence = engine_seq;
        rec.timestamp = ts;
        rec.instrument_id = cancelled_order.instrument_id;
        rec.type = JournalEventType::OrderCancelled;
        rec.order = cancelled_order;
        records_.push_back(rec);
    }

    void record_trade(const Trade& trade) {
        JournalRecord rec{};
        rec.journal_sequence = next_journal_sequence_++;
        rec.engine_sequence = trade.sequence_number;
        rec.timestamp = trade.timestamp;
        rec.instrument_id = trade.instrument_id;
        rec.type = JournalEventType::TradeExecuted;
        rec.trade = trade;
        records_.push_back(rec);
    }

    /// Convenience helper recording an incoming order command plus resulting accepted/trade events.
    void record_submission(const Order& raw_order, const OrderResult& result,
                           std::uint8_t flags = 0U) {
        const bool gateway_rejected =
            (result.final_order.status == OrderStatus::Rejected && result.sequence_number == 0U);
        const std::uint8_t combined_flags =
            gateway_rejected ? static_cast<std::uint8_t>(flags | kJournalFlagGatewayRejected)
                             : flags;
        record_submit_order(raw_order, combined_flags);
        if (result.final_order.status != OrderStatus::Rejected) {
            record_order_accepted(result.final_order, result.sequence_number);
            for (const auto& trade : result.trades) {
                record_trade(trade);
            }
        }
    }

    /// Convenience helper recording an incoming order command plus resulting accepted/trade events
    /// from a buffer-reusing OrderExecutionResult.
    void record_submission(const Order& raw_order, const OrderExecutionResult& result,
                           std::span<const Trade> trades, std::uint8_t flags = 0U) {
        const bool gateway_rejected =
            (result.final_order.status == OrderStatus::Rejected && result.sequence_number == 0U);
        const std::uint8_t combined_flags =
            gateway_rejected ? static_cast<std::uint8_t>(flags | kJournalFlagGatewayRejected)
                             : flags;
        record_submit_order(raw_order, combined_flags);
        if (result.final_order.status != OrderStatus::Rejected) {
            record_order_accepted(result.final_order, result.sequence_number);
            for (const auto& trade : trades) {
                record_trade(trade);
            }
        }
    }

    /// Convenience helper recording a cancel command plus optional OrderCancelled outcome.
    void record_cancellation(InstrumentId instrument_id, OrderId order_id,
                             const std::optional<Order>& cancelled, SequenceNumber engine_seq,
                             Timestamp ts = 0U) {
        record_cancel_command(instrument_id, order_id, ts);
        if (cancelled.has_value()) {
            record_order_cancelled(*cancelled, engine_seq, ts);
        }
    }

    static constexpr std::uint64_t kAppendOnlySentinelCount =
        std::numeric_limits<std::uint64_t>::max();
    static constexpr std::uint64_t kMaxRecordCount = 10'000'000ULL;

    /// Writes the MTGLJRN1 append-only WAL header (using kAppendOnlySentinelCount).
    static void write_append_header(std::ostream& out) {
        out.write(kMagic.data(), static_cast<std::streamsize>(kMagic.size()));
        constexpr std::uint64_t sentinel = kAppendOnlySentinelCount;
        out.write(reinterpret_cast<const char*>(&sentinel),
                  static_cast<std::streamsize>(sizeof(sentinel)));
        if (!out) {
            throw std::runtime_error("Failed writing EventJournal append header");
        }
    }

    /// Appends records in [from_index, size()) to a binary stream, returning size().
    std::size_t append_records_to_stream(std::ostream& out, std::size_t from_index = 0U) const {
        if (from_index >= records_.size()) {
            return records_.size();
        }
        JournalRecord clean{};
        for (std::size_t i = from_index; i < records_.size(); ++i) {
            sanitize_for_serialization(records_[i], clean);
            out.write(reinterpret_cast<const char*>(&clean),
                      static_cast<std::streamsize>(sizeof(JournalRecord)));
            if (!out) {
                throw std::runtime_error("Failed appending EventJournal records to stream");
            }
        }
        return records_.size();
    }

    /// Frees retained in-memory records after WAL flush while preserving next_journal_sequence().
    void discard_records_keep_sequence() noexcept { records_.clear(); }

    void save_to_stream(std::ostream& out) const {
        out.write(kMagic.data(), static_cast<std::streamsize>(kMagic.size()));
        const std::uint64_t count = records_.size();
        out.write(reinterpret_cast<const char*>(&count),
                  static_cast<std::streamsize>(sizeof(count)));
        if (!out) {
            throw std::runtime_error("Failed writing EventJournal to binary stream");
        }
        JournalRecord clean{};
        for (const auto& rec : records_) {
            sanitize_for_serialization(rec, clean);
            out.write(reinterpret_cast<const char*>(&clean),
                      static_cast<std::streamsize>(sizeof(JournalRecord)));
            if (!out) {
                throw std::runtime_error("Failed writing EventJournal to binary stream");
            }
        }
    }

    [[nodiscard]] static EventJournal load_from_stream(std::istream& in) {
        std::array<char, 8> magic{};
        in.read(magic.data(), static_cast<std::streamsize>(magic.size()));
        if (!in || magic != kMagic) {
            throw std::runtime_error("Invalid EventJournal magic header");
        }

        std::uint64_t count{0};
        in.read(reinterpret_cast<char*>(&count), static_cast<std::streamsize>(sizeof(count)));
        if (!in) {
            throw std::runtime_error("Failed reading EventJournal record count");
        }

        EventJournal journal;
        if (count == kAppendOnlySentinelCount) {
            JournalRecord rec{};
            while (in.read(reinterpret_cast<char*>(&rec),
                           static_cast<std::streamsize>(sizeof(JournalRecord))) ||
                   in.gcount() > 0) {
                if (in.gcount() != static_cast<std::streamsize>(sizeof(JournalRecord))) {
                    // Tolerate a truncated trailing partial record after an abrupt crash.
                    break;
                }
                if (journal.records_.size() >= kMaxRecordCount) {
                    throw std::runtime_error(
                        "EventJournal record count exceeds maximum allowed bound");
                }
                validate_loaded_record(rec);
                journal.records_.push_back(rec);
            }
            if (!journal.records_.empty()) {
                journal.next_journal_sequence_ = journal.records_.back().journal_sequence + 1U;
            }
            return journal;
        }

        if (count > kMaxRecordCount) {
            throw std::runtime_error("EventJournal record count exceeds maximum allowed bound");
        }

        if (count > 0U) {
            const std::istream::pos_type cur_pos = in.tellg();
            if (cur_pos != std::istream::pos_type(-1)) {
                in.seekg(0, std::ios::end);
                const std::istream::pos_type end_pos = in.tellg();
                in.seekg(cur_pos);
                if (end_pos != std::istream::pos_type(-1) && end_pos >= cur_pos) {
                    const auto remaining_bytes = static_cast<std::uint64_t>(end_pos - cur_pos);
                    if (count > remaining_bytes / sizeof(JournalRecord)) {
                        throw std::runtime_error("Truncated EventJournal binary stream");
                    }
                }
            }

            journal.records_.reserve(std::min<std::size_t>(static_cast<std::size_t>(count), 4096U));
            JournalRecord rec{};
            for (std::uint64_t i = 0U; i < count; ++i) {
                in.read(reinterpret_cast<char*>(&rec),
                        static_cast<std::streamsize>(sizeof(JournalRecord)));
                if (!in || in.gcount() != static_cast<std::streamsize>(sizeof(JournalRecord))) {
                    throw std::runtime_error("Truncated EventJournal binary stream");
                }
                validate_loaded_record(rec);
                journal.records_.push_back(rec);
            }
            journal.next_journal_sequence_ = journal.records_.back().journal_sequence + 1U;
        }
        return journal;
    }

    [[nodiscard]] const std::vector<JournalRecord>& records() const noexcept { return records_; }
    [[nodiscard]] std::size_t size() const noexcept { return records_.size(); }
    [[nodiscard]] bool empty() const noexcept { return records_.empty(); }

    void clear() noexcept {
        records_.clear();
        next_journal_sequence_ = 1U;
    }

private:
    static constexpr std::array<char, 8> kMagic{'M', 'T', 'G', 'L', 'J', 'R', 'N', '1'};

    static void sanitize_for_serialization(const JournalRecord& src, JournalRecord& dst) noexcept {
        std::memset(static_cast<void*>(&dst), 0, sizeof(JournalRecord));
        dst.journal_sequence = src.journal_sequence;
        dst.engine_sequence = src.engine_sequence;
        dst.timestamp = src.timestamp;
        dst.instrument_id = src.instrument_id;
        dst.type = src.type;
        dst.flags = src.flags;

        dst.order.id = src.order.id;
        dst.order.price = src.order.price;
        dst.order.initial_quantity = src.order.initial_quantity;
        dst.order.remaining_quantity = src.order.remaining_quantity;
        dst.order.timestamp = src.order.timestamp;
        dst.order.instrument_id = src.order.instrument_id;
        dst.order.side = src.order.side;
        dst.order.type = src.order.type;
        dst.order.status = src.order.status;

        dst.trade.trade_id = src.trade.trade_id;
        dst.trade.price = src.trade.price;
        dst.trade.quantity = src.trade.quantity;
        dst.trade.buyer_order_id = src.trade.buyer_order_id;
        dst.trade.seller_order_id = src.trade.seller_order_id;
        dst.trade.sequence_number = src.trade.sequence_number;
        dst.trade.timestamp = src.trade.timestamp;
        dst.trade.instrument_id = src.trade.instrument_id;
        dst.trade.aggressor_side = src.trade.aggressor_side;
    }

    static void validate_loaded_record(const JournalRecord& rec) {
        if (!is_valid_journal_event_type(rec.type)) {
            throw std::runtime_error("Corrupted EventJournal record: invalid enum value");
        }
        switch (rec.type) {
            case JournalEventType::SubmitOrder:
                if ((rec.flags & kJournalFlagGatewayRejected) == 0U &&
                    (!is_valid_side(rec.order.side) || !is_valid_order_type(rec.order.type) ||
                     !is_valid_journal_order_status(rec.order.status))) {
                    throw std::runtime_error("Corrupted EventJournal record: invalid enum value");
                }
                break;
            case JournalEventType::OrderAccepted:
            case JournalEventType::OrderCancelled:
                if (!is_valid_side(rec.order.side) || !is_valid_order_type(rec.order.type) ||
                    !is_valid_journal_order_status(rec.order.status)) {
                    throw std::runtime_error("Corrupted EventJournal record: invalid enum value");
                }
                break;
            case JournalEventType::TradeExecuted:
                if (!is_valid_side(rec.trade.aggressor_side)) {
                    throw std::runtime_error("Corrupted EventJournal record: invalid enum value");
                }
                break;
            case JournalEventType::RegisterInstrument:
            case JournalEventType::CancelOrder:
                break;
        }
    }

    std::vector<JournalRecord> records_{};
    SequenceNumber next_journal_sequence_{1};
};

/// Summary returned by ReplayEngine::replay_into().
struct ReplayVerificationResult {
    std::size_t commands_replayed{0};
    std::size_t trades_replayed{0};
    bool matches_recorded_events{true};
};

/// Reconstructs exchange state deterministically from an EventJournal and verifies
/// that replayed outputs match all recorded lifecycle and trade events.
class ReplayEngine {
public:
    template <typename BookType>
    [[nodiscard]] static ReplayVerificationResult replay_into(
        const EventJournal& journal, BasicMatchingEngine<BookType>& target_engine) {
        ReplayVerificationResult verification;
        std::optional<OrderResult> last_order_result;
        std::size_t trade_cursor{0};
        std::optional<Order> last_cancel_result;
        SequenceNumber last_cancel_seq{0};
        bool expecting_order_accepted{false};
        bool expecting_order_cancelled{false};

        const auto finalize_previous_command = [&]() noexcept {
            if (last_order_result.has_value()) {
                if (expecting_order_accepted || trade_cursor != last_order_result->trades.size()) {
                    verification.matches_recorded_events = false;
                }
            }
            if (expecting_order_cancelled) {
                verification.matches_recorded_events = false;
            }
            last_order_result.reset();
            last_cancel_result.reset();
            expecting_order_accepted = false;
            expecting_order_cancelled = false;
            trade_cursor = 0U;
        };

        for (const auto& rec : journal.records()) {
            switch (rec.type) {
                case JournalEventType::RegisterInstrument:
                    finalize_previous_command();
                    if (!target_engine.has_instrument(rec.instrument_id)) {
                        static_cast<void>(target_engine.register_instrument(rec.instrument_id));
                    }
                    ++verification.commands_replayed;
                    break;

                case JournalEventType::SubmitOrder:
                    finalize_previous_command();
                    if ((rec.flags & kJournalFlagGatewayRejected) == 0U) {
                        last_order_result = target_engine.submit_order(rec.order);
                        expecting_order_accepted =
                            (last_order_result->final_order.status != OrderStatus::Rejected);
                        trade_cursor = 0U;
                    }
                    ++verification.commands_replayed;
                    break;

                case JournalEventType::CancelOrder:
                    finalize_previous_command();
                    last_cancel_seq = target_engine.next_sequence_number();
                    last_cancel_result =
                        target_engine.cancel_order(rec.instrument_id, rec.order.id);
                    expecting_order_cancelled = last_cancel_result.has_value();
                    ++verification.commands_replayed;
                    break;

                case JournalEventType::OrderAccepted:
                    if (!last_order_result.has_value() || !expecting_order_accepted ||
                        last_order_result->final_order != rec.order ||
                        last_order_result->sequence_number != rec.engine_sequence) {
                        verification.matches_recorded_events = false;
                    } else {
                        expecting_order_accepted = false;
                    }
                    break;

                case JournalEventType::TradeExecuted:
                    if (!last_order_result.has_value() || expecting_order_accepted ||
                        trade_cursor >= last_order_result->trades.size() ||
                        last_order_result->trades[trade_cursor] != rec.trade) {
                        verification.matches_recorded_events = false;
                    } else {
                        ++trade_cursor;
                        ++verification.trades_replayed;
                    }
                    break;

                case JournalEventType::OrderCancelled:
                    if (!last_cancel_result.has_value() || !expecting_order_cancelled ||
                        *last_cancel_result != rec.order ||
                        last_cancel_seq != rec.engine_sequence) {
                        verification.matches_recorded_events = false;
                    } else {
                        expecting_order_cancelled = false;
                    }
                    break;

                default:
                    verification.matches_recorded_events = false;
                    break;
            }
        }
        finalize_previous_command();
        return verification;
    }
};

}  // namespace martingale

#endif  // MARTINGALE_JOURNAL_EVENT_JOURNAL_HPP
