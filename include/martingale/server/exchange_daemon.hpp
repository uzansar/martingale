#ifndef MARTINGALE_SERVER_EXCHANGE_DAEMON_HPP
#define MARTINGALE_SERVER_EXCHANGE_DAEMON_HPP

#include <martingale/book/flat_order_book.hpp>
#include <martingale/core/order.hpp>
#include <martingale/core/trade.hpp>
#include <martingale/core/types.hpp>
#include <martingale/engine/matching_engine.hpp>
#include <martingale/gateway/order_gateway.hpp>
#include <martingale/journal/event_journal.hpp>
#include <martingale/simulator/agents.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace martingale {

/// Live agent regime presets selectable via NDJSON set_regime commands.
enum class MarketRegime : std::uint8_t {
    Calm = 0,
    FlashCrash = 1,
    WhaleOrder = 2,
    LiquidityDrought = 3,
};

/// Converts MarketRegime to a lowercase protocol string view.
[[nodiscard]] constexpr std::string_view to_string_view(MarketRegime regime) noexcept {
    switch (regime) {
        case MarketRegime::Calm:
            return "calm";
        case MarketRegime::FlashCrash:
            return "flash_crash";
        case MarketRegime::WhaleOrder:
            return "whale_order";
        case MarketRegime::LiquidityDrought:
            return "liquidity_drought";
    }
    return "calm";
}

/// Parses a protocol regime name into MarketRegime, returning std::nullopt if unknown.
[[nodiscard]] constexpr std::optional<MarketRegime> parse_market_regime(
    std::string_view name) noexcept {
    if (name == "calm") {
        return MarketRegime::Calm;
    }
    if (name == "flash_crash") {
        return MarketRegime::FlashCrash;
    }
    if (name == "whale_order") {
        return MarketRegime::WhaleOrder;
    }
    if (name == "liquidity_drought") {
        return MarketRegime::LiquidityDrought;
    }
    return std::nullopt;
}

/// Configuration for ExchangeDaemon.
struct ExchangeDaemonConfig {
    InstrumentId instrument_id{1U};
    std::uint64_t seed{2026ULL};
    Price initial_mid_price{10000};
    std::size_t snapshot_depth{10U};
    Timestamp tick_duration_ns{100'000'000ULL};
    std::filesystem::path wal_path{};
};

/// Persistent single-threaded exchange daemon driving FastMatchingEngine, FastOrderGateway,
/// EventJournal WAL persistence/recovery, synthetic market agents, and NDJSON I/O.
class ExchangeDaemon {
public:
    explicit ExchangeDaemon(ExchangeDaemonConfig config = {})
        : config_(std::move(config)),
          reference_mid_(config_.initial_mid_price),
          rng_(config_.seed) {
        trade_buf_.reserve(64U);
        init_engine_and_gateway();
        recover_wal_if_present();
        rebuild_agents_for_regime(regime_);
    }

    ExchangeDaemon(const ExchangeDaemon&) = delete;
    ExchangeDaemon& operator=(const ExchangeDaemon&) = delete;

    /// Returns startup NDJSON events (initial book_snapshot and stats).
    [[nodiscard]] std::vector<std::string> initial_events() const {
        std::vector<std::string> out;
        out.reserve(2U);
        out.push_back(format_book_snapshot());
        out.push_back(format_stats());
        return out;
    }

    /// Parses and executes one inbound NDJSON command line, returning zero or more NDJSON events.
    [[nodiscard]] std::vector<std::string> handle_command_line(std::string_view line) {
        std::vector<std::string> out;
        const auto parsed = parse_flat_json(line);
        if (!parsed.has_value()) {
            out.push_back(format_reject("", 0U, "", "MalformedJson"));
            return out;
        }

        const auto cmd = parsed->get_string("cmd");
        if (!cmd.has_value()) {
            out.push_back(format_reject("", 0U, "", "MissingCommand"));
            return out;
        }

        if (*cmd == "submit_order") {
            handle_submit_order(*parsed, out);
        } else if (*cmd == "cancel_order") {
            handle_cancel_order(*parsed, out);
        } else if (*cmd == "track_user_order") {
            handle_track_user_order(*parsed, out);
        } else if (*cmd == "set_regime") {
            handle_set_regime(*parsed, out);
        } else if (*cmd == "snapshot") {
            out.push_back(format_book_snapshot());
            out.push_back(format_stats());
        } else if (*cmd == "reset") {
            handle_reset(out);
        } else if (*cmd == "pause_ticks") {
            ticks_paused_ = true;
            out.push_back(format_ack("pause_ticks", 0U, "", "Paused",
                                     engine_->next_sequence_number() - 1U));
            out.push_back(format_book_snapshot());
        } else if (*cmd == "resume_ticks") {
            ticks_paused_ = false;
            out.push_back(format_ack("resume_ticks", 0U, "", "Resumed",
                                     engine_->next_sequence_number() - 1U));
            out.push_back(format_book_snapshot());
        } else if (*cmd == "tick") {
            return step_bots();
        } else {
            out.push_back(format_reject(*cmd, 0U, parsed->get_string("client_order_id").value_or(""),
                                        "UnknownCommand"));
        }

        if (const auto req_id = parsed->get_string("req_id"); req_id.has_value() && !req_id->empty()) {
            std::ostringstream suffix_os;
            suffix_os << ",\"req_id\":\"";
            write_json_escaped(suffix_os, *req_id);
            suffix_os << "\"}";
            const std::string suffix = suffix_os.str();
            for (auto& msg : out) {
                if (!msg.empty() && msg.back() == '}') {
                    msg.pop_back();
                    msg.append(suffix);
                }
            }
        }
        return out;
    }

    /// Advances the synthetic market agents by one deterministic tick and persists accepted WAL commands.
    [[nodiscard]] std::vector<std::string> step_bots() {
        const auto start = std::chrono::steady_clock::now();
        std::vector<std::string> out;

        ++tick_count_;
        current_time_ += config_.tick_duration_ns;
        advance_reference_mid();

        bool wal_dirty = false;
        AgentSink sink(*this, out, wal_dirty);
        for (auto& agent : agents_) {
            const auto& book = engine_->book(config_.instrument_id);
            const SimulationContext ctx{
                .step_index = static_cast<std::size_t>(tick_count_ - 1U),
                .instrument_id = config_.instrument_id,
                .current_time = current_time_,
                .reference_mid_price = reference_mid_,
                .best_bid = book.best_bid(),
                .best_bid_quantity = book.best_bid_quantity(),
                .best_ask = book.best_ask(),
                .best_ask_quantity = book.best_ask_quantity(),
            };
            agent->on_step(ctx, sink);
        }

        if (wal_dirty) {
            persist_wal();
        }

        const auto end = std::chrono::steady_clock::now();
        last_tick_latency_ns_ = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());

        out.push_back(format_book_snapshot());
        out.push_back(format_stats());
        return out;
    }

    [[nodiscard]] const FastMatchingEngine& engine() const noexcept { return *engine_; }
    [[nodiscard]] MarketRegime regime() const noexcept { return regime_; }
    [[nodiscard]] bool recovered_from_wal() const noexcept { return recovered_from_wal_; }
    [[nodiscard]] std::size_t wal_commands_replayed() const noexcept {
        return wal_commands_replayed_;
    }
    [[nodiscard]] bool ticks_paused() const noexcept { return ticks_paused_; }

private:
    struct JsonObject {
        std::unordered_map<std::string, std::string> strings{};
        std::unordered_map<std::string, std::int64_t> ints{};

        [[nodiscard]] std::optional<std::string_view> get_string(std::string_view key) const {
            const auto it = strings.find(std::string{key});
            if (it == strings.end()) {
                return std::nullopt;
            }
            return it->second;
        }

        [[nodiscard]] std::optional<std::int64_t> get_i64(std::string_view key) const {
            const auto it = ints.find(std::string{key});
            if (it == ints.end()) {
                return std::nullopt;
            }
            return it->second;
        }

        [[nodiscard]] std::optional<std::uint64_t> get_u64(std::string_view key) const {
            const auto val = get_i64(key);
            if (!val.has_value() || *val < 0) {
                return std::nullopt;
            }
            return static_cast<std::uint64_t>(*val);
        }
    };

    class AgentSink final : public OrderSubmissionSink {
    public:
        AgentSink(ExchangeDaemon& daemon, std::vector<std::string>& out, bool& wal_dirty) noexcept
            : daemon_(daemon), out_(out), wal_dirty_(wal_dirty) {}

        OrderId submit_limit(std::size_t agent_index, Side side, Price price,
                             Quantity quantity) override {
            return submit_impl(agent_index, OrderType::Limit, side, price, quantity);
        }

        OrderId submit_market(std::size_t agent_index, Side side, Quantity quantity) override {
            return submit_impl(agent_index, OrderType::Market, side, kMarketOrderPrice, quantity);
        }

        void cancel(std::size_t agent_index, OrderId order_id) override {
            const auto gw_cancel =
                daemon_.gateway_->validate_and_cancel(daemon_.config_.instrument_id, order_id);
            if (gw_cancel.accepted && gw_cancel.cancelled_order.has_value()) {
                daemon_.agents_[agent_index]->record_cancel_submitted();
                daemon_.journal_.record_cancellation(
                    daemon_.config_.instrument_id, order_id, gw_cancel.cancelled_order,
                    daemon_.engine_->next_sequence_number() - 1U, daemon_.current_time_);
                daemon_.bot_order_owners_.erase(order_id);
                wal_dirty_ = true;
            }
        }

    private:
        OrderId submit_impl(std::size_t agent_index, OrderType type, Side side, Price price,
                            Quantity quantity) {
            const OrderId oid = daemon_.next_order_id_++;
            const Order order(oid, daemon_.config_.instrument_id, side, type, price, quantity,
                              daemon_.current_time_);
            const auto gw_res = daemon_.gateway_->validate_and_submit(order, daemon_.trade_buf_);
            if (!gw_res.accepted) {
                return oid;
            }

            daemon_.agents_[agent_index]->record_order_submitted();
            daemon_.bot_order_owners_.emplace(oid, agent_index);
            daemon_.journal_.record_submission(order, gw_res.engine_result, daemon_.trade_buf_);
            wal_dirty_ = true;

            daemon_.process_trades_for_events(daemon_.trade_buf_, out_);

            if (!gw_res.engine_result.final_order.is_active()) {
                daemon_.bot_order_owners_.erase(oid);
            }
            return oid;
        }

        ExchangeDaemon& daemon_;
        std::vector<std::string>& out_;
        bool& wal_dirty_;
    };

    void init_engine_and_gateway() {
        engine_ = std::make_unique<FastMatchingEngine>(config_.instrument_id);
        engine_->set_retain_trade_history(false);
        gateway_ = std::make_unique<FastOrderGateway>(*engine_);
    }

    void recover_wal_if_present() {
        if (config_.wal_path.empty() || !std::filesystem::exists(config_.wal_path)) {
            return;
        }
        bool is_append_format = false;
        EventJournal loaded;
        {
            std::ifstream in(config_.wal_path, std::ios::binary);
            if (!in) {
                return;
            }
            loaded = EventJournal::load_from_stream(in);
            in.clear();
            in.seekg(8, std::ios::beg);
            std::uint64_t hdr_count = 0U;
            if (in.read(reinterpret_cast<char*>(&hdr_count),
                        static_cast<std::streamsize>(sizeof(hdr_count)))) {
                is_append_format = (hdr_count == EventJournal::kAppendOnlySentinelCount);
            }
        }
        const ReplayVerificationResult verification = ReplayEngine::replay_into(loaded, *engine_);

        OrderId max_id = 0U;
        Timestamp max_ts = 0U;
        for (const auto& rec : loaded.records()) {
            max_id = std::max(max_id, rec.order.id);
            max_id = std::max(max_id, rec.trade.buyer_order_id);
            max_id = std::max(max_id, rec.trade.seller_order_id);
            max_ts = std::max(max_ts, rec.timestamp);
        }

        next_order_id_ = std::max(next_order_id_, max_id + 1U);
        current_time_ = std::max(current_time_, max_ts);

        const auto& book = engine_->book(config_.instrument_id);
        for (const auto& rec : loaded.records()) {
            if (rec.type == JournalEventType::SubmitOrder &&
                (rec.flags & kJournalFlagUserOrder) != 0U &&
                book.find_order(rec.order.id) != nullptr) {
                user_order_ids_.insert(rec.order.id);
            }
        }
        if (const auto mid = book.mid_price_ticks(); mid.has_value()) {
            reference_mid_ = *mid;
        }

        journal_ = std::move(loaded);
        if (is_append_format) {
            wal_stream_.open(config_.wal_path, std::ios::binary | std::ios::app);
        } else {
            wal_stream_.open(config_.wal_path, std::ios::binary | std::ios::trunc);
            EventJournal::write_append_header(wal_stream_);
            static_cast<void>(journal_.append_records_to_stream(wal_stream_, 0U));
            wal_stream_.flush();
        }
        journal_.discard_records_keep_sequence();
        recovered_from_wal_ = true;
        wal_commands_replayed_ = verification.commands_replayed;
    }

    void persist_wal() {
        if (config_.wal_path.empty() || journal_.empty()) {
            return;
        }
        if (!wal_stream_.is_open()) {
            if (config_.wal_path.has_parent_path()) {
                std::filesystem::create_directories(config_.wal_path.parent_path());
            }
            wal_stream_.open(config_.wal_path, std::ios::binary | std::ios::trunc);
            EventJournal::write_append_header(wal_stream_);
        }
        static_cast<void>(journal_.append_records_to_stream(wal_stream_, 0U));
        wal_stream_.flush();
        journal_.discard_records_keep_sequence();
    }

    void rebuild_agents_for_regime(MarketRegime target_regime) {
        bool wal_dirty = false;
        for (const auto& [oid, owner_idx] : bot_order_owners_) {
            static_cast<void>(owner_idx);
            const auto gw_cancel = gateway_->validate_and_cancel(config_.instrument_id, oid);
            if (gw_cancel.accepted && gw_cancel.cancelled_order.has_value()) {
                journal_.record_cancellation(config_.instrument_id, oid, gw_cancel.cancelled_order,
                                             engine_->next_sequence_number() - 1U, current_time_);
                wal_dirty = true;
            }
        }
        if (wal_dirty) {
            persist_wal();
        }
        agents_.clear();
        bot_order_owners_.clear();

        MarketMakerConfig mm_cfg;
        RandomTraderConfig rand_cfg;
        MomentumTraderConfig mom_cfg;
        std::size_t num_random = 4U;
        std::size_t num_momentum = 2U;

        switch (target_regime) {
            case MarketRegime::Calm:
                mm_cfg.half_spread_ticks = 2;
                mm_cfg.num_levels = 5U;
                mm_cfg.base_quantity = 60U;
                mm_cfg.level_quantity_step = 40U;
                break;
            case MarketRegime::FlashCrash:
                mm_cfg.half_spread_ticks = 5;
                mm_cfg.num_levels = 4U;
                mm_cfg.base_quantity = 30U;
                mm_cfg.level_quantity_step = 20U;
                rand_cfg.market_order_probability = 0.45;
                mom_cfg.breakout_threshold_ticks = 2;
                mom_cfg.order_quantity = 75U;
                num_momentum = 3U;
                break;
            case MarketRegime::WhaleOrder:
                mm_cfg.half_spread_ticks = 2;
                mm_cfg.num_levels = 5U;
                mm_cfg.base_quantity = 60U;
                mm_cfg.level_quantity_step = 40U;
                break;
            case MarketRegime::LiquidityDrought:
                mm_cfg.half_spread_ticks = 8;
                mm_cfg.num_levels = 2U;
                mm_cfg.base_quantity = 15U;
                mm_cfg.level_quantity_step = 10U;
                rand_cfg.min_quantity = 5U;
                rand_cfg.max_quantity = 20U;
                num_random = 2U;
                num_momentum = 1U;
                break;
        }

        agents_.push_back(std::make_unique<MarketMakerAgent>(0U, mm_cfg));
        for (std::size_t i = 0U; i < num_random; ++i) {
            rand_cfg.seed = config_.seed + i + 1U;
            agents_.push_back(std::make_unique<RandomTraderAgent>(agents_.size(), rand_cfg));
        }
        for (std::size_t i = 0U; i < num_momentum; ++i) {
            agents_.push_back(std::make_unique<MomentumTraderAgent>(agents_.size(), mom_cfg));
        }
    }

    void advance_reference_mid() {
        switch (regime_) {
            case MarketRegime::Calm: {
                std::uniform_int_distribution<Price> step_dist(-1, 1);
                reference_mid_ = std::max<Price>(10, reference_mid_ + step_dist(rng_));
                break;
            }
            case MarketRegime::FlashCrash: {
                std::uniform_int_distribution<Price> crash_dist(-4, -1);
                reference_mid_ = std::max<Price>(10, reference_mid_ + crash_dist(rng_));
                break;
            }
            case MarketRegime::WhaleOrder:
            case MarketRegime::LiquidityDrought: {
                std::uniform_int_distribution<Price> vol_dist(-2, 2);
                reference_mid_ = std::max<Price>(10, reference_mid_ + vol_dist(rng_));
                break;
            }
        }
    }

    void handle_submit_order(const JsonObject& obj, std::vector<std::string>& out) {
        const std::string client_id{obj.get_string("client_order_id").value_or("")};
        const auto side_str = obj.get_string("side");
        const auto type_str = obj.get_string("order_type");
        const auto qty_opt = obj.get_u64("qty");

        if (!side_str.has_value()) {
            out.push_back(format_reject("submit_order", 0U, client_id, "InvalidSide"));
            return;
        }
        const auto side = parse_side(*side_str);
        if (!side.has_value()) {
            out.push_back(format_reject("submit_order", 0U, client_id, "InvalidSide"));
            return;
        }

        if (!type_str.has_value()) {
            out.push_back(format_reject("submit_order", 0U, client_id, "InvalidOrderType"));
            return;
        }
        const auto order_type = parse_order_type(*type_str);
        if (!order_type.has_value()) {
            out.push_back(format_reject("submit_order", 0U, client_id, "InvalidOrderType"));
            return;
        }

        if (!qty_opt.has_value() || *qty_opt == 0U) {
            out.push_back(format_reject("submit_order", 0U, client_id, "InvalidQuantity"));
            return;
        }

        Price price = kMarketOrderPrice;
        if (*order_type == OrderType::Limit) {
            const auto price_opt = obj.get_i64("price");
            if (!price_opt.has_value() || *price_opt <= 0) {
                out.push_back(format_reject("submit_order", 0U, client_id, "InvalidPrice"));
                return;
            }
            price = *price_opt;
        }

        const OrderId oid = next_order_id_++;
        const Order order(oid, config_.instrument_id, *side, *order_type, price, *qty_opt,
                          current_time_);
        const auto gw_res = gateway_->validate_and_submit(order, trade_buf_);
        if (!gw_res.accepted) {
            out.push_back(format_reject("submit_order", oid, client_id,
                                        to_string_view(gw_res.reject_reason)));
            return;
        }

        journal_.record_submission(order, gw_res.engine_result, trade_buf_, kJournalFlagUserOrder);
        persist_wal();

        if (!client_id.empty()) {
            client_order_ids_.emplace(oid, client_id);
        }
        if (gw_res.engine_result.final_order.is_active()) {
            user_order_ids_.insert(oid);
        }

        out.push_back(format_ack("submit_order", oid, client_id,
                                 to_string_view(gw_res.engine_result.final_order.status),
                                 gw_res.engine_result.sequence_number));

        // Ensure aggressor user fills are emitted even for immediately filled orders.
        user_order_ids_.insert(oid);
        process_trades_for_events(trade_buf_, out, oid, order.initial_quantity);
        if (!gw_res.engine_result.final_order.is_active()) {
            user_order_ids_.erase(oid);
            client_order_ids_.erase(oid);
        }

        out.push_back(format_book_snapshot());
    }

    void handle_cancel_order(const JsonObject& obj, std::vector<std::string>& out) {
        const std::string client_id{obj.get_string("client_order_id").value_or("")};
        const auto oid_opt = obj.get_u64("order_id");
        if (!oid_opt.has_value() || *oid_opt == kInvalidOrderId) {
            out.push_back(format_reject("cancel_order", 0U, client_id, "InvalidOrderId"));
            return;
        }

        const OrderId oid = *oid_opt;
        const auto gw_cancel = gateway_->validate_and_cancel(config_.instrument_id, oid);
        if (!gw_cancel.accepted || !gw_cancel.cancelled_order.has_value()) {
            out.push_back(
                format_reject("cancel_order", oid, client_id, to_string_view(gw_cancel.reject_reason)));
            return;
        }

        const SequenceNumber cancel_seq = engine_->next_sequence_number() - 1U;
        journal_.record_cancellation(config_.instrument_id, oid, gw_cancel.cancelled_order,
                                     cancel_seq, current_time_);
        persist_wal();

        std::string resolved_cid = client_id;
        if (resolved_cid.empty()) {
            if (const auto it = client_order_ids_.find(oid); it != client_order_ids_.end()) {
                resolved_cid = it->second;
            }
        }
        user_order_ids_.erase(oid);
        client_order_ids_.erase(oid);

        out.push_back(format_ack("cancel_order", oid, resolved_cid, "Cancelled", cancel_seq));
        out.push_back(format_book_snapshot());
    }

    void handle_track_user_order(const JsonObject& obj, std::vector<std::string>& out) {
        const std::string client_id{obj.get_string("client_order_id").value_or("")};
        const auto oid_opt = obj.get_u64("order_id");
        if (!oid_opt.has_value() || *oid_opt == kInvalidOrderId) {
            out.push_back(format_reject("track_user_order", 0U, client_id, "InvalidOrderId"));
            return;
        }
        const OrderId oid = *oid_opt;
        const Order* active = engine_->book(config_.instrument_id).find_order(oid);
        if (active == nullptr) {
            out.push_back(format_reject("track_user_order", oid, client_id, "OrderNotFound"));
            return;
        }
        user_order_ids_.insert(oid);
        if (!client_id.empty()) {
            client_order_ids_.insert_or_assign(oid, client_id);
        }
        out.push_back(format_ack("track_user_order", oid, client_id,
                                 to_string_view(active->status),
                                 engine_->next_sequence_number() - 1U));
    }

    void handle_set_regime(const JsonObject& obj, std::vector<std::string>& out) {
        const auto regime_str = obj.get_string("regime");
        if (!regime_str.has_value()) {
            out.push_back(format_reject("set_regime", 0U, "", "InvalidRegime"));
            return;
        }
        const auto parsed = parse_market_regime(*regime_str);
        if (!parsed.has_value()) {
            out.push_back(format_reject("set_regime", 0U, "", "InvalidRegime"));
            return;
        }

        regime_ = *parsed;
        rebuild_agents_for_regime(regime_);
        out.push_back(format_regime_ack(regime_));

        if (regime_ == MarketRegime::WhaleOrder) {
            const OrderId whale_id = next_order_id_++;
            const Order whale(whale_id, config_.instrument_id, Side::Buy, OrderType::Market,
                              kMarketOrderPrice, 400U, current_time_);
            const auto gw_res = gateway_->validate_and_submit(whale, trade_buf_);
            if (gw_res.accepted) {
                journal_.record_submission(whale, gw_res.engine_result, trade_buf_);
                persist_wal();
                process_trades_for_events(trade_buf_, out);
            }
        }

        out.push_back(format_book_snapshot());
    }

    void handle_reset(std::vector<std::string>& out) {
        init_engine_and_gateway();
        journal_.clear();
        if (wal_stream_.is_open()) {
            wal_stream_.close();
        }
        if (!config_.wal_path.empty()) {
            std::error_code ec;
            std::filesystem::remove(config_.wal_path, ec);
        }
        user_order_ids_.clear();
        client_order_ids_.clear();
        bot_order_owners_.clear();
        next_order_id_ = 1U;
        tick_count_ = 0U;
        current_time_ = 0U;
        reference_mid_ = config_.initial_mid_price;
        regime_ = MarketRegime::Calm;
        last_tick_latency_ns_ = 0U;
        recovered_from_wal_ = false;
        wal_commands_replayed_ = 0U;
        ticks_paused_ = false;
        rng_.seed(config_.seed);
        rebuild_agents_for_regime(regime_);

        out.push_back(format_ack("reset", 0U, "", "Reset", 0U));
        out.push_back(format_book_snapshot());
    }

    void process_trades_for_events(std::span<const Trade> trades, std::vector<std::string>& out,
                                   OrderId aggressor_oid = kInvalidOrderId,
                                   Quantity aggressor_initial_qty = 0U) {
        const auto& book = engine_->book(config_.instrument_id);
        Quantity aggressor_remaining = aggressor_initial_qty;
        std::vector<OrderId> completed_user_orders;
        for (const auto& trade : trades) {
            out.push_back(format_trade(trade));

            const auto buyer_bot = bot_order_owners_.find(trade.buyer_order_id);
            if (buyer_bot != bot_order_owners_.end()) {
                agents_[buyer_bot->second]->on_fill(Side::Buy, trade.price, trade.quantity);
            }
            const auto seller_bot = bot_order_owners_.find(trade.seller_order_id);
            if (seller_bot != bot_order_owners_.end()) {
                agents_[seller_bot->second]->on_fill(Side::Sell, trade.price, trade.quantity);
            }

            emit_user_fill_if_tracked(trade.buyer_order_id, Side::Buy, trade, book, out,
                                      aggressor_oid, aggressor_remaining, completed_user_orders);
            emit_user_fill_if_tracked(trade.seller_order_id, Side::Sell, trade, book, out,
                                      aggressor_oid, aggressor_remaining, completed_user_orders);

            const OrderId resting_id =
                (trade.aggressor_side == Side::Buy) ? trade.seller_order_id : trade.buyer_order_id;
            if (book.find_order(resting_id) == nullptr) {
                bot_order_owners_.erase(resting_id);
            }
        }
        for (const OrderId done_oid : completed_user_orders) {
            user_order_ids_.erase(done_oid);
            client_order_ids_.erase(done_oid);
        }
    }

    void emit_user_fill_if_tracked(OrderId oid, Side side, const Trade& trade,
                                   const FlatOrderBook& book, std::vector<std::string>& out,
                                   OrderId aggressor_oid, Quantity& aggressor_remaining,
                                   std::vector<OrderId>& completed_user_orders) {
        if (!user_order_ids_.contains(oid)) {
            return;
        }
        const Order* active = book.find_order(oid);
        Quantity remaining = 0U;
        if (aggressor_oid != kInvalidOrderId && oid == aggressor_oid) {
            aggressor_remaining =
                (aggressor_remaining >= trade.quantity) ? (aggressor_remaining - trade.quantity)
                                                        : 0U;
            remaining = aggressor_remaining;
        } else {
            remaining = (active != nullptr) ? active->remaining_quantity : 0U;
        }

        std::string cid;
        if (const auto it = client_order_ids_.find(oid); it != client_order_ids_.end()) {
            cid = it->second;
        }
        out.push_back(format_user_fill(oid, cid, side, trade, remaining));
        if (active == nullptr) {
            completed_user_orders.push_back(oid);
        }
    }

    [[nodiscard]] std::string format_book_snapshot() const {
        const auto& book = engine_->book(config_.instrument_id);
        const auto bids = book.get_depth(Side::Buy, config_.snapshot_depth);
        const auto asks = book.get_depth(Side::Sell, config_.snapshot_depth);
        const auto best_bid = book.best_bid();
        const auto best_ask = book.best_ask();
        const auto mid = book.mid_price_ticks();

        std::ostringstream os;
        os << "{\"type\":\"book_snapshot\""
           << ",\"instrument_id\":" << config_.instrument_id
           << ",\"timestamp\":" << current_time_
           << ",\"sequence\":" << (engine_->next_sequence_number() - 1U)
           << ",\"regime\":\"" << to_string_view(regime_) << "\"";
        os << ",\"best_bid\":";
        if (best_bid.has_value()) {
            os << *best_bid;
        } else {
            os << "null";
        }
        os << ",\"best_ask\":";
        if (best_ask.has_value()) {
            os << *best_ask;
        } else {
            os << "null";
        }
        os << ",\"mid\":";
        if (mid.has_value()) {
            os << *mid;
        } else {
            os << "null";
        }
        os << ",\"bids\":[";
        for (std::size_t i = 0U; i < bids.size(); ++i) {
            if (i > 0U) {
                os << ',';
            }
            os << '[' << bids[i].price << ',' << bids[i].quantity << ',' << bids[i].order_count
               << ']';
        }
        os << "],\"asks\":[";
        for (std::size_t i = 0U; i < asks.size(); ++i) {
            if (i > 0U) {
                os << ',';
            }
            os << '[' << asks[i].price << ',' << asks[i].quantity << ',' << asks[i].order_count
               << ']';
        }
        os << "]}";
        return os.str();
    }

    [[nodiscard]] std::string format_stats() const {
        const auto& book = engine_->book(config_.instrument_id);
        std::ostringstream os;
        os << "{\"type\":\"stats\""
           << ",\"tick_count\":" << tick_count_
           << ",\"tick_latency_ns\":" << last_tick_latency_ns_
           << ",\"sequence\":" << (engine_->next_sequence_number() - 1U)
           << ",\"trade_count\":" << engine_->total_trade_count()
           << ",\"accepted_orders\":" << gateway_->accepted_order_count()
           << ",\"rejected_orders\":" << gateway_->rejected_order_count()
           << ",\"active_orders\":" << book.active_order_count()
           << ",\"regime\":\"" << to_string_view(regime_) << "\""
           << ",\"recovered_from_wal\":" << (recovered_from_wal_ ? "true" : "false")
           << ",\"wal_commands_replayed\":" << wal_commands_replayed_ << "}";
        return os.str();
    }

    [[nodiscard]] static std::string format_trade(const Trade& trade) {
        std::ostringstream os;
        os << "{\"type\":\"trade\""
           << ",\"trade_id\":" << trade.trade_id
           << ",\"price\":" << trade.price
           << ",\"qty\":" << trade.quantity
           << ",\"aggressor_side\":\"" << to_string_view(trade.aggressor_side) << "\""
           << ",\"sequence\":" << trade.sequence_number
           << ",\"timestamp\":" << trade.timestamp << "}";
        return os.str();
    }

    [[nodiscard]] static std::string format_user_fill(OrderId oid, std::string_view client_id,
                                                      Side side, const Trade& trade,
                                                      Quantity remaining_qty) {
        std::ostringstream os;
        os << "{\"type\":\"user_fill\""
           << ",\"order_id\":" << oid
           << ",\"client_order_id\":\"";
        write_json_escaped(os, client_id);
        os << "\",\"side\":\"" << to_string_view(side) << "\""
           << ",\"price\":" << trade.price
           << ",\"qty\":" << trade.quantity
           << ",\"remaining_qty\":" << remaining_qty
           << ",\"trade_id\":" << trade.trade_id
           << ",\"sequence\":" << trade.sequence_number
           << ",\"timestamp\":" << trade.timestamp << "}";
        return os.str();
    }

    [[nodiscard]] static std::string format_ack(std::string_view cmd, OrderId oid,
                                                std::string_view client_id, std::string_view status,
                                                SequenceNumber seq) {
        std::ostringstream os;
        os << "{\"type\":\"ack\""
           << ",\"cmd\":\"";
        write_json_escaped(os, cmd);
        os << "\",\"order_id\":" << oid
           << ",\"client_order_id\":\"";
        write_json_escaped(os, client_id);
        os << "\",\"status\":\"";
        write_json_escaped(os, status);
        os << "\",\"sequence\":" << seq << "}";
        return os.str();
    }

    [[nodiscard]] static std::string format_regime_ack(MarketRegime regime) {
        std::ostringstream os;
        os << "{\"type\":\"ack\",\"cmd\":\"set_regime\",\"regime\":\""
           << to_string_view(regime) << "\"}";
        return os.str();
    }

    [[nodiscard]] static std::string format_reject(std::string_view cmd, OrderId oid,
                                                   std::string_view client_id,
                                                   std::string_view reason) {
        std::ostringstream os;
        os << "{\"type\":\"reject\""
           << ",\"cmd\":\"";
        write_json_escaped(os, cmd);
        os << "\",\"order_id\":" << oid
           << ",\"client_order_id\":\"";
        write_json_escaped(os, client_id);
        os << "\",\"reason\":\"";
        write_json_escaped(os, reason);
        os << "\"}";
        return os.str();
    }

    static void write_json_escaped(std::ostringstream& os, std::string_view text) {
        static constexpr char kHexDigits[] = "0123456789abcdef";
        for (const char ch : text) {
            const auto byte = static_cast<unsigned char>(ch);
            switch (ch) {
                case '\"':
                    os << "\\\"";
                    break;
                case '\\':
                    os << "\\\\";
                    break;
                case '\b':
                    os << "\\b";
                    break;
                case '\f':
                    os << "\\f";
                    break;
                case '\n':
                    os << "\\n";
                    break;
                case '\r':
                    os << "\\r";
                    break;
                case '\t':
                    os << "\\t";
                    break;
                default:
                    if (byte < 0x20U) {
                        os << "\\u00" << kHexDigits[(byte >> 4U) & 0x0FU]
                           << kHexDigits[byte & 0x0FU];
                    } else {
                        os << ch;
                    }
                    break;
            }
        }
    }

    [[nodiscard]] static constexpr std::optional<Side> parse_side(std::string_view s) noexcept {
        if (s == "BUY" || s == "buy") {
            return Side::Buy;
        }
        if (s == "SELL" || s == "sell") {
            return Side::Sell;
        }
        return std::nullopt;
    }

    [[nodiscard]] static constexpr std::optional<OrderType> parse_order_type(
        std::string_view s) noexcept {
        if (s == "LIMIT" || s == "limit") {
            return OrderType::Limit;
        }
        if (s == "MARKET" || s == "market") {
            return OrderType::Market;
        }
        return std::nullopt;
    }

    static void skip_ws(std::string_view s, std::size_t& pos) noexcept {
        while (pos < s.size() &&
               (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
            ++pos;
        }
    }

    [[nodiscard]] static std::optional<std::string> parse_json_string(std::string_view s,
                                                                      std::size_t& pos) {
        if (pos >= s.size() || s[pos] != '\"') {
            return std::nullopt;
        }
        ++pos;
        std::string out;
        while (pos < s.size()) {
            const char ch = s[pos++];
            if (ch == '\"') {
                return out;
            }
            if (ch == '\\') {
                if (pos >= s.size()) {
                    return std::nullopt;
                }
                const char esc = s[pos++];
                switch (esc) {
                    case '\"':
                    case '\\':
                    case '/':
                        out.push_back(esc);
                        break;
                    case 'n':
                        out.push_back('\n');
                        break;
                    case 'r':
                        out.push_back('\r');
                        break;
                    case 't':
                        out.push_back('\t');
                        break;
                    default:
                        return std::nullopt;
                }
            } else {
                out.push_back(ch);
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] static std::optional<JsonObject> parse_flat_json(std::string_view s) {
        std::size_t pos = 0U;
        skip_ws(s, pos);
        if (pos >= s.size() || s[pos] != '{') {
            return std::nullopt;
        }
        ++pos;
        skip_ws(s, pos);

        JsonObject obj;
        if (pos < s.size() && s[pos] == '}') {
            ++pos;
            skip_ws(s, pos);
            return (pos == s.size()) ? std::optional<JsonObject>{std::move(obj)} : std::nullopt;
        }

        while (pos < s.size()) {
            auto key = parse_json_string(s, pos);
            if (!key.has_value()) {
                return std::nullopt;
            }
            skip_ws(s, pos);
            if (pos >= s.size() || s[pos] != ':') {
                return std::nullopt;
            }
            ++pos;
            skip_ws(s, pos);
            if (pos >= s.size()) {
                return std::nullopt;
            }

            if (s[pos] == '\"') {
                auto val = parse_json_string(s, pos);
                if (!val.has_value()) {
                    return std::nullopt;
                }
                obj.strings.insert_or_assign(std::move(*key), std::move(*val));
            } else if (s[pos] == '-' || (s[pos] >= '0' && s[pos] <= '9')) {
                const std::size_t start = pos;
                if (s[pos] == '-') {
                    ++pos;
                }
                while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
                    ++pos;
                }
                std::int64_t val = 0;
                const auto [ptr, ec] = std::from_chars(s.data() + start, s.data() + pos, val);
                if (ec != std::errc{} || ptr != s.data() + pos) {
                    return std::nullopt;
                }
                obj.ints.insert_or_assign(std::move(*key), val);
            } else if (s.substr(pos, 4U) == "true") {
                pos += 4U;
            } else if (s.substr(pos, 5U) == "false") {
                pos += 5U;
            } else if (s.substr(pos, 4U) == "null") {
                pos += 4U;
            } else {
                return std::nullopt;
            }

            skip_ws(s, pos);
            if (pos >= s.size()) {
                return std::nullopt;
            }
            if (s[pos] == ',') {
                ++pos;
                skip_ws(s, pos);
                continue;
            }
            if (s[pos] == '}') {
                ++pos;
                skip_ws(s, pos);
                return (pos == s.size()) ? std::optional<JsonObject>{std::move(obj)} : std::nullopt;
            }
            return std::nullopt;
        }
        return std::nullopt;
    }

    ExchangeDaemonConfig config_;
    std::unique_ptr<FastMatchingEngine> engine_{};
    std::unique_ptr<FastOrderGateway> gateway_{};
    EventJournal journal_{};
    std::ofstream wal_stream_{};
    std::vector<Trade> trade_buf_{};
    std::vector<std::unique_ptr<TradingAgent>> agents_{};
    std::unordered_map<OrderId, std::size_t> bot_order_owners_{};
    std::unordered_set<OrderId> user_order_ids_{};
    std::unordered_map<OrderId, std::string> client_order_ids_{};
    OrderId next_order_id_{1U};
    std::uint64_t tick_count_{0U};
    Timestamp current_time_{0U};
    Price reference_mid_{10000};
    std::mt19937_64 rng_{};
    MarketRegime regime_{MarketRegime::Calm};
    std::uint64_t last_tick_latency_ns_{0U};
    bool recovered_from_wal_{false};
    std::size_t wal_commands_replayed_{0U};
    bool ticks_paused_{false};
};

}  // namespace martingale

#endif  // MARTINGALE_SERVER_EXCHANGE_DAEMON_HPP
