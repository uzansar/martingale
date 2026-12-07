#include <gtest/gtest.h>
#include <martingale/server/exchange_daemon.hpp>

#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace martingale::tests {
namespace {

bool contains_substr(const std::vector<std::string>& lines, std::string_view needle) {
    return std::any_of(lines.begin(), lines.end(), [needle](const std::string& s) {
        return s.find(needle) != std::string::npos;
    });
}

std::string extract_json_fragment(std::string_view json, std::string_view key,
                                  char open_delim, char close_delim) {
    const std::string pattern = "\"" + std::string{key} + "\":" + open_delim;
    const std::size_t start = json.find(pattern);
    if (start == std::string_view::npos) {
        return {};
    }
    std::size_t depth = 0U;
    for (std::size_t i = start + pattern.size() - 1U; i < json.size(); ++i) {
        if (json[i] == open_delim) {
            ++depth;
        } else if (json[i] == close_delim) {
            --depth;
            if (depth == 0U) {
                return std::string{json.substr(start, i - start + 1U)};
            }
        }
    }
    return {};
}

std::string extract_scalar_field(std::string_view json, std::string_view key) {
    const std::string pattern = "\"" + std::string{key} + "\":";
    const std::size_t start = json.find(pattern);
    if (start == std::string_view::npos) {
        return {};
    }
    const std::size_t val_start = start + pattern.size();
    const std::size_t val_end = json.find_first_of(",}", val_start);
    if (val_end == std::string_view::npos) {
        return {};
    }
    return std::string{json.substr(val_start, val_end - val_start)};
}

struct ChildProcess {
    pid_t pid{-1};
    int stdin_fd{-1};
    int stdout_fd{-1};
    std::string read_buffer{};
};

ChildProcess spawn_server(const std::filesystem::path& wal_path) {
    std::array<int, 2> in_pipe{};
    std::array<int, 2> out_pipe{};
    if (::pipe(in_pipe.data()) != 0 || ::pipe(out_pipe.data()) != 0) {
        ADD_FAILURE() << "pipe() failed";
        return {};
    }

    const pid_t pid = ::fork();
    if (pid == 0) {
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);

        std::string bin = MARTINGALE_SERVER_BIN;
        std::string flag_tick = "--tick-ms";
        std::string val_tick = "0";
        std::string flag_wal = "--wal-path";
        std::string val_wal = wal_path.string();
        std::string flag_seed = "--seed";
        std::string val_seed = "2026";
        std::array<char*, 8> argv{
            bin.data(),       flag_tick.data(), val_tick.data(), flag_wal.data(),
            val_wal.data(),   flag_seed.data(), val_seed.data(), nullptr};
        ::execv(bin.c_str(), argv.data());
        ::_exit(127);
    }

    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    return ChildProcess{pid, in_pipe[1], out_pipe[0], {}};
}

std::string read_line_with_timeout(ChildProcess& proc, int timeout_ms = 5000) {
    std::array<char, 4096> buf{};
    while (true) {
        const std::size_t nl = proc.read_buffer.find('\n');
        if (nl != std::string::npos) {
            std::string line = proc.read_buffer.substr(0U, nl);
            proc.read_buffer.erase(0U, nl + 1U);
            return line;
        }
        pollfd pfd{};
        pfd.fd = proc.stdout_fd;
        pfd.events = POLLIN;
        const int rc = ::poll(&pfd, 1U, timeout_ms);
        if (rc <= 0) {
            return {};
        }
        const ssize_t n = ::read(proc.stdout_fd, buf.data(), buf.size());
        if (n <= 0) {
            return {};
        }
        proc.read_buffer.append(buf.data(), static_cast<std::size_t>(n));
    }
}

void write_command(const ChildProcess& proc, std::string_view cmd_line) {
    std::string payload{cmd_line};
    payload.push_back('\n');
    std::size_t written = 0U;
    while (written < payload.size()) {
        const ssize_t n =
            ::write(proc.stdin_fd, payload.data() + written, payload.size() - written);
        if (n <= 0) {
            break;
        }
        written += static_cast<std::size_t>(n);
    }
}

void close_and_reap(ChildProcess& proc, bool send_sigkill = false) {
    if (proc.stdin_fd >= 0) {
        ::close(proc.stdin_fd);
        proc.stdin_fd = -1;
    }
    if (proc.stdout_fd >= 0) {
        ::close(proc.stdout_fd);
        proc.stdout_fd = -1;
    }
    if (proc.pid > 0) {
        if (send_sigkill) {
            ::kill(proc.pid, SIGKILL);
        }
        int status = 0;
        ::waitpid(proc.pid, &status, 0);
        proc.pid = -1;
    }
}

}  // namespace

TEST(ExchangeDaemonTest, NdjsonSubmitCancelAndUserFillLifecycle) {
    ExchangeDaemon daemon;

    const auto bad_json = daemon.handle_command_line("{not valid json");
    ASSERT_EQ(bad_json.size(), 1U);
    EXPECT_NE(bad_json[0].find("\"reason\":\"MalformedJson\""), std::string::npos);

    const auto bad_cmd = daemon.handle_command_line(R"({"cmd":"does_not_exist"})");
    ASSERT_EQ(bad_cmd.size(), 1U);
    EXPECT_NE(bad_cmd[0].find("\"reason\":\"UnknownCommand\""), std::string::npos);

    const auto bad_price = daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"BUY","order_type":"LIMIT","price":0,"qty":10,"client_order_id":"c0"})");
    ASSERT_EQ(bad_price.size(), 1U);
    EXPECT_NE(bad_price[0].find("\"reason\":\"InvalidPrice\""), std::string::npos);

    // Submit resting user bid
    const auto rest_res = daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"BUY","order_type":"LIMIT","price":10000,"qty":50,"client_order_id":"u1"})");
    EXPECT_TRUE(contains_substr(rest_res, R"("type":"ack","cmd":"submit_order","order_id":1,"client_order_id":"u1","status":"New")"));
    EXPECT_TRUE(contains_substr(rest_res, R"("type":"book_snapshot")"));

    // Cross resting user bid with an aggressive sell -> emits trade + user_fill for both orders
    const auto cross_res = daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"SELL","order_type":"MARKET","qty":30,"client_order_id":"u2"})");
    EXPECT_TRUE(contains_substr(cross_res, R"("type":"trade")"));
    EXPECT_TRUE(contains_substr(cross_res, R"("type":"user_fill","order_id":1,"client_order_id":"u1","side":"Buy","price":10000,"qty":30,"remaining_qty":20)"));
    EXPECT_TRUE(contains_substr(cross_res, R"("type":"user_fill","order_id":2,"client_order_id":"u2","side":"Sell","price":10000,"qty":30,"remaining_qty":0)"));

    // Cancel remaining resting user bid
    const auto cancel_res = daemon.handle_command_line(R"({"cmd":"cancel_order","order_id":1})");
    EXPECT_TRUE(contains_substr(cancel_res, R"("type":"ack","cmd":"cancel_order","order_id":1,"client_order_id":"u1","status":"Cancelled")"));
    EXPECT_TRUE(daemon.engine().book().empty());

    const auto snap_res = daemon.handle_command_line(R"({"cmd":"snapshot"})");
    EXPECT_TRUE(contains_substr(snap_res, R"("type":"book_snapshot")"));
    EXPECT_TRUE(contains_substr(snap_res, R"("type":"stats")"));
}

TEST(ExchangeDaemonTest, RegimeSwitchingAndReset) {
    ExchangeDaemon daemon;

    const auto tick_res = daemon.handle_command_line(R"({"cmd":"tick"})");
    EXPECT_TRUE(contains_substr(tick_res, R"("type":"book_snapshot")"));
    EXPECT_TRUE(contains_substr(tick_res, R"("type":"stats")"));

    for (const std::string_view regime :
         {"calm", "flash_crash", "whale_order", "liquidity_drought"}) {
        const std::string cmd = R"({"cmd":"set_regime","regime":")" + std::string{regime} + R"("})";
        const auto res = daemon.handle_command_line(cmd);
        EXPECT_TRUE(contains_substr(res, R"("type":"ack","cmd":"set_regime")"));
        EXPECT_TRUE(contains_substr(res, R"("type":"book_snapshot")"));
    }

    const auto reset_res = daemon.handle_command_line(R"({"cmd":"reset"})");
    EXPECT_TRUE(contains_substr(reset_res, R"("type":"ack","cmd":"reset")"));
    EXPECT_EQ(daemon.regime(), MarketRegime::Calm);
    EXPECT_TRUE(daemon.engine().book().empty());
}

TEST(ExchangeDaemonTest, WalCrashRecoveryParityAfterSigkill) {
    const std::filesystem::path wal_path =
        std::filesystem::temp_directory_path() /
        ("martingale_wal_test_" + std::to_string(::getpid()) + ".jrn");
    std::error_code ec;
    std::filesystem::remove(wal_path, ec);

    ChildProcess p1 = spawn_server(wal_path);
    ASSERT_GT(p1.pid, 0);

    const std::string init_snap = read_line_with_timeout(p1);
    const std::string init_stats = read_line_with_timeout(p1);
    ASSERT_NE(init_snap.find("\"type\":\"book_snapshot\""), std::string::npos);
    ASSERT_NE(init_stats.find("\"recovered_from_wal\":false"), std::string::npos);

    write_command(p1, R"({"cmd":"tick"})");
    write_command(p1, R"({"cmd":"submit_order","side":"BUY","order_type":"LIMIT","price":9995,"qty":40,"client_order_id":"wal-1"})");
    write_command(p1, R"({"cmd":"submit_order","side":"SELL","order_type":"LIMIT","price":10005,"qty":25,"client_order_id":"wal-2"})");
    write_command(p1, R"({"cmd":"snapshot"})");

    // Drain cleanly until the stats line from the final `snapshot` command arrives.
    std::string pre_crash_snap;
    int stats_seen = 0;
    while (stats_seen < 2) {
        const std::string line = read_line_with_timeout(p1);
        ASSERT_FALSE(line.empty());
        if (line.find("\"type\":\"book_snapshot\"") != std::string::npos) {
            pre_crash_snap = line;
        } else if (line.find("\"type\":\"stats\"") != std::string::npos) {
            ++stats_seen;
        }
    }
    ASSERT_FALSE(pre_crash_snap.empty());

    // Simulate hard process crash via SIGKILL
    close_and_reap(p1, true);

    // Restart daemon on the same MTGLJRN1 WAL file
    ChildProcess p2 = spawn_server(wal_path);
    ASSERT_GT(p2.pid, 0);

    const std::string recovered_snap = read_line_with_timeout(p2);
    const std::string recovered_stats = read_line_with_timeout(p2);
    close_and_reap(p2, false);
    std::filesystem::remove(wal_path, ec);

    ASSERT_NE(recovered_snap.find("\"type\":\"book_snapshot\""), std::string::npos);
    ASSERT_NE(recovered_stats.find("\"recovered_from_wal\":true"), std::string::npos);

    EXPECT_EQ(extract_json_fragment(recovered_snap, "bids", '[', ']'),
              extract_json_fragment(pre_crash_snap, "bids", '[', ']'));
    EXPECT_EQ(extract_json_fragment(recovered_snap, "asks", '[', ']'),
              extract_json_fragment(pre_crash_snap, "asks", '[', ']'));
    EXPECT_EQ(extract_scalar_field(recovered_snap, "sequence"),
              extract_scalar_field(pre_crash_snap, "sequence"));
}

TEST(ExchangeDaemonTest, MultiFillSweepEmitsAllUserFillsWithRunningRemainingQty) {
    ExchangeDaemon daemon;

    // Seed 3 resting SELL levels totaling 100 shares (40 + 40 + 20)
    static_cast<void>(daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"SELL","order_type":"LIMIT","price":10010,"qty":40,"client_order_id":"s1"})"));
    static_cast<void>(daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"SELL","order_type":"LIMIT","price":10020,"qty":40,"client_order_id":"s2"})"));
    static_cast<void>(daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"SELL","order_type":"LIMIT","price":10030,"qty":20,"client_order_id":"s3"})"));

    const auto sweep_res = daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"BUY","order_type":"MARKET","qty":100,"client_order_id":"sweep-1"})");

    EXPECT_TRUE(contains_substr(
        sweep_res,
        R"("type":"user_fill","order_id":4,"client_order_id":"sweep-1","side":"Buy","price":10010,"qty":40,"remaining_qty":60)"));
    EXPECT_TRUE(contains_substr(
        sweep_res,
        R"("type":"user_fill","order_id":4,"client_order_id":"sweep-1","side":"Buy","price":10020,"qty":40,"remaining_qty":20)"));
    EXPECT_TRUE(contains_substr(
        sweep_res,
        R"("type":"user_fill","order_id":4,"client_order_id":"sweep-1","side":"Buy","price":10030,"qty":20,"remaining_qty":0)"));
    EXPECT_TRUE(daemon.engine().book().empty());

    // Partially-filled crossing LIMIT BUY (70 qty) sweeping 2 levels (30 + 20) then resting 20
    static_cast<void>(daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"SELL","order_type":"LIMIT","price":10010,"qty":30,"client_order_id":"p1"})"));
    static_cast<void>(daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"SELL","order_type":"LIMIT","price":10020,"qty":20,"client_order_id":"p2"})"));

    const auto partial_res = daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"BUY","order_type":"LIMIT","price":10020,"qty":70,"client_order_id":"cross-rest"})");

    EXPECT_TRUE(contains_substr(
        partial_res,
        R"("type":"user_fill","order_id":7,"client_order_id":"cross-rest","side":"Buy","price":10010,"qty":30,"remaining_qty":40)"));
    EXPECT_TRUE(contains_substr(
        partial_res,
        R"("type":"user_fill","order_id":7,"client_order_id":"cross-rest","side":"Buy","price":10020,"qty":20,"remaining_qty":20)"));

    // Subsequent aggressive SELL hitting the resting 20 still emits user_fill with remaining_qty:0
    const auto rest_fill = daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"SELL","order_type":"MARKET","qty":20,"client_order_id":"take-rest"})");
    EXPECT_TRUE(contains_substr(
        rest_fill,
        R"("type":"user_fill","order_id":7,"client_order_id":"cross-rest","side":"Buy","price":10020,"qty":20,"remaining_qty":0)"));
    EXPECT_TRUE(daemon.engine().book().empty());
}

TEST(ExchangeDaemonTest, RegimeSwitchCancelsOrphanedBotOrdersWithoutTouchingUserOrders) {
    ExchangeDaemon daemon;

    static_cast<void>(daemon.handle_command_line(R"({"cmd":"tick"})"));
    ASSERT_GT(daemon.engine().book().active_order_count(), 0U);

    // Submit a resting user order far below the market so it is not filled by bots
    const auto user_ack = daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"BUY","order_type":"LIMIT","price":9900,"qty":25,"client_order_id":"keep-me"})");
    ASSERT_TRUE(contains_substr(user_ack, R"("status":"New")"));

    static_cast<void>(daemon.handle_command_line(R"({"cmd":"set_regime","regime":"flash_crash"})"));
    static_cast<void>(
        daemon.handle_command_line(R"({"cmd":"set_regime","regime":"liquidity_drought"})"));

    EXPECT_EQ(daemon.engine().book().active_order_count(), 1U);
    EXPECT_EQ(daemon.engine().book().best_bid(), 9900);
}

TEST(ExchangeDaemonTest, WalRecoveryRestoresUserOrderTrackingAndEmitsPostRestartUserFill) {
    const std::filesystem::path wal_path =
        std::filesystem::temp_directory_path() /
        ("martingale_user_wal_" + std::to_string(::getpid()) + ".jrn");
    std::error_code ec;
    std::filesystem::remove(wal_path, ec);

    {
        ExchangeDaemonConfig cfg;
        cfg.wal_path = wal_path;
        ExchangeDaemon d1(cfg);

        const auto ack = d1.handle_command_line(
            R"({"cmd":"submit_order","side":"BUY","order_type":"LIMIT","price":9950,"qty":40,"client_order_id":"survive-crash"})");
        ASSERT_TRUE(contains_substr(ack, R"("status":"New")"));
    }

    {
        ExchangeDaemonConfig cfg;
        cfg.wal_path = wal_path;
        ExchangeDaemon d2(cfg);
        EXPECT_TRUE(d2.recovered_from_wal());

        const auto track_ack = d2.handle_command_line(
            R"({"cmd":"track_user_order","order_id":1,"client_order_id":"survive-crash"})");
        ASSERT_TRUE(contains_substr(track_ack, R"("type":"ack","cmd":"track_user_order","order_id":1)"));

        const auto fill_res = d2.handle_command_line(
            R"({"cmd":"submit_order","side":"SELL","order_type":"LIMIT","price":9950,"qty":15,"client_order_id":"cross-after-restart"})");
        EXPECT_TRUE(contains_substr(
            fill_res,
            R"("type":"user_fill","order_id":1,"client_order_id":"survive-crash","side":"Buy","price":9950,"qty":15,"remaining_qty":25)"));
    }

    std::filesystem::remove(wal_path, ec);
}

TEST(ExchangeDaemonTest, JsonEscapingHandlesAllControlCharacters) {
    ExchangeDaemon daemon;
    std::string cmd =
        "{\"cmd\":\"submit_order\",\"side\":\"BUY\",\"order_type\":\"LIMIT\","
        "\"price\":10000,\"qty\":10,\"client_order_id\":\"id";
    cmd.push_back('\x01');
    cmd.push_back('\x1f');
    cmd.push_back('\b');
    cmd.push_back('\f');
    cmd.append("\\t\"}");

    const auto lines = daemon.handle_command_line(cmd);
    ASSERT_FALSE(lines.empty());
    EXPECT_TRUE(contains_substr(lines, R"("client_order_id":"id\u0001\u001f\b\f\t")"));
    for (const auto& line : lines) {
        for (const char ch : line) {
            EXPECT_GE(static_cast<unsigned char>(ch), 0x20U);
        }
    }
}

TEST(ExchangeDaemonTest, SubprocessRejectsOversizedNdjsonLineAndStaysResponsive) {
    const std::filesystem::path wal_path =
        std::filesystem::temp_directory_path() /
        ("martingale_oversize_wal_" + std::to_string(::getpid()) + ".jrn");
    std::error_code ec;
    std::filesystem::remove(wal_path, ec);

    ChildProcess proc = spawn_server(wal_path);
    ASSERT_GT(proc.pid, 0);

    // Consume initial book_snapshot + stats lines
    ASSERT_NE(read_line_with_timeout(proc).find("\"type\":\"book_snapshot\""), std::string::npos);
    ASSERT_NE(read_line_with_timeout(proc).find("\"type\":\"stats\""), std::string::npos);

    const std::string payload =
        std::string(70U * 1024U, 'x') + "\n{\"cmd\":\"snapshot\"}\n";
    std::size_t written = 0U;
    while (written < payload.size()) {
        const ssize_t n =
            ::write(proc.stdin_fd, payload.data() + written, payload.size() - written);
        if (n > 0) {
            written += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            FAIL() << "write() to martingale_server stdin failed";
            break;
        }
    }

    const std::string reject_line = read_line_with_timeout(proc);
    const std::string snap_line = read_line_with_timeout(proc);
    close_and_reap(proc, false);
    std::filesystem::remove(wal_path, ec);

    EXPECT_NE(reject_line.find("\"reason\":\"LineTooLong\""), std::string::npos);
    EXPECT_NE(snap_line.find("\"type\":\"book_snapshot\""), std::string::npos);
}

TEST(ExchangeDaemonTest, EchoesReqIdAcrossCommandEventsAndNotOnUnsolicitedTicks) {
    ExchangeDaemon daemon;
    static_cast<void>(daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"SELL","order_type":"LIMIT","price":10010,"qty":20,"client_order_id":"m1","req_id":"req-1"})"));

    const auto buy_lines = daemon.handle_command_line(
        R"({"cmd":"submit_order","side":"BUY","order_type":"MARKET","qty":10,"client_order_id":"t1","req_id":"req-2"})");
    ASSERT_FALSE(buy_lines.empty());
    EXPECT_TRUE(contains_substr(buy_lines, R"("type":"ack")"));
    EXPECT_TRUE(contains_substr(buy_lines, R"("type":"trade")"));
    EXPECT_TRUE(contains_substr(buy_lines, R"("type":"user_fill")"));
    EXPECT_TRUE(contains_substr(buy_lines, R"("type":"book_snapshot")"));
    for (const auto& line : buy_lines) {
        EXPECT_NE(line.find(R"("req_id":"req-2")"), std::string::npos);
    }

    const auto snap_lines = daemon.handle_command_line(R"({"cmd":"snapshot","req_id":"req-3"})");
    ASSERT_FALSE(snap_lines.empty());
    for (const auto& line : snap_lines) {
        EXPECT_NE(line.find(R"("req_id":"req-3")"), std::string::npos);
    }

    const auto tick_lines = daemon.step_bots();
    ASSERT_FALSE(tick_lines.empty());
    for (const auto& line : tick_lines) {
        EXPECT_EQ(line.find(R"("req_id")"), std::string::npos);
    }
}

TEST(ExchangeDaemonTest, PauseAndResumeTicksTogglePausedFlagAndEmitBookSnapshot) {
    ExchangeDaemon daemon;
    EXPECT_FALSE(daemon.ticks_paused());

    const auto pause_out =
        daemon.handle_command_line(R"({"cmd":"pause_ticks","req_id":"p1"})");
    EXPECT_TRUE(daemon.ticks_paused());
    EXPECT_TRUE(contains_substr(pause_out, R"("type":"ack","cmd":"pause_ticks")"));
    EXPECT_TRUE(contains_substr(pause_out, R"("status":"Paused")"));
    EXPECT_TRUE(contains_substr(pause_out, R"("type":"book_snapshot")"));

    const auto resume_out =
        daemon.handle_command_line(R"({"cmd":"resume_ticks","req_id":"r1"})");
    EXPECT_FALSE(daemon.ticks_paused());
    EXPECT_TRUE(contains_substr(resume_out, R"("type":"ack","cmd":"resume_ticks")"));
    EXPECT_TRUE(contains_substr(resume_out, R"("status":"Resumed")"));
    EXPECT_TRUE(contains_substr(resume_out, R"("type":"book_snapshot")"));
}

}  // namespace martingale::tests
