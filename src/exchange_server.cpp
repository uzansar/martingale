#include <martingale/server/exchange_daemon.hpp>

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

void handle_signal(int /*sig*/) {
    g_stop_requested = 1;
}

struct ServerCliOptions {
    std::uint64_t tick_ms{100U};
    std::uint64_t seed{2026ULL};
    std::size_t depth{10U};
    std::filesystem::path wal_path{};
    bool show_help{false};
};

template <typename IntType>
IntType parse_uint_arg(std::string_view flag, std::string_view value_str) {
    IntType value{};
    const char* begin = value_str.data();
    const char* end = begin + value_str.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        throw std::invalid_argument("Invalid integer argument for " + std::string{flag} + ": " +
                                    std::string{value_str});
    }
    return value;
}

std::string_view next_arg_value(std::span<const char* const> args, std::size_t& idx,
                                std::string_view flag) {
    if (idx + 1U >= args.size()) {
        throw std::invalid_argument(std::string{flag} + " requires a value argument");
    }
    return std::string_view{args[++idx]};
}

ServerCliOptions parse_cli(std::span<const char* const> args) {
    ServerCliOptions opts;
    for (std::size_t i = 1U; i < args.size(); ++i) {
        const std::string_view arg{args[i]};
        if (arg == "--tick-ms") {
            opts.tick_ms = parse_uint_arg<std::uint64_t>(arg, next_arg_value(args, i, arg));
        } else if (arg == "--wal-path") {
            opts.wal_path = next_arg_value(args, i, arg);
        } else if (arg == "--seed") {
            opts.seed = parse_uint_arg<std::uint64_t>(arg, next_arg_value(args, i, arg));
        } else if (arg == "--depth") {
            opts.depth = parse_uint_arg<std::size_t>(arg, next_arg_value(args, i, arg));
        } else if (arg == "--help" || arg == "-h") {
            opts.show_help = true;
        } else {
            throw std::invalid_argument("Unknown option: " + std::string{arg});
        }
    }
    return opts;
}

void emit_lines(const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        std::cout << line << '\n';
    }
    std::cout.flush();
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const ServerCliOptions opts = parse_cli(
            std::span<const char* const>{argv, static_cast<std::size_t>(argc)});
        if (opts.show_help) {
            std::cout
                << "Usage: martingale_server [--tick-ms <ms>] [--wal-path <path>] [--seed <u64>] "
                   "[--depth <n>]\n";
            return 0;
        }

        std::signal(SIGINT, handle_signal);
        std::signal(SIGTERM, handle_signal);

        martingale::ExchangeDaemonConfig cfg;
        cfg.seed = opts.seed;
        cfg.snapshot_depth = opts.depth;
        cfg.wal_path = opts.wal_path;
        if (opts.tick_ms > 0U) {
            cfg.tick_duration_ns = opts.tick_ms * 1'000'000ULL;
        }

        martingale::ExchangeDaemon daemon(std::move(cfg));
        emit_lines(daemon.initial_events());

        std::string input_buffer;
        std::array<char, 4096> read_buf{};
        bool stdin_eof = false;

        auto next_tick = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(opts.tick_ms);

        while (g_stop_requested == 0 && !stdin_eof) {
            int timeout_ms = -1;
            if (opts.tick_ms > 0U) {
                const auto now = std::chrono::steady_clock::now();
                const auto remaining_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(next_tick - now).count();
                timeout_ms = static_cast<int>(std::max<std::int64_t>(0, remaining_ms));
            }

            pollfd pfd{};
            pfd.fd = STDIN_FILENO;
            pfd.events = POLLIN;

            const int poll_rc = ::poll(&pfd, 1U, timeout_ms);
            if (poll_rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }

            if (poll_rc > 0 && (pfd.revents & (POLLIN | POLLHUP)) != 0) {
                const ssize_t n = ::read(STDIN_FILENO, read_buf.data(), read_buf.size());
                if (n > 0) {
                    input_buffer.append(read_buf.data(), static_cast<std::size_t>(n));
                    std::size_t nl_pos = std::string::npos;
                    while ((nl_pos = input_buffer.find('\n')) != std::string::npos) {
                        std::string line = input_buffer.substr(0U, nl_pos);
                        input_buffer.erase(0U, nl_pos + 1U);
                        if (!line.empty() && line.back() == '\r') {
                            line.pop_back();
                        }
                        if (!line.empty()) {
                            emit_lines(daemon.handle_command_line(line));
                        }
                    }
                } else if (n == 0) {
                    if (!input_buffer.empty()) {
                        emit_lines(daemon.handle_command_line(input_buffer));
                        input_buffer.clear();
                    }
                    stdin_eof = true;
                } else if (errno != EINTR && errno != EAGAIN) {
                    break;
                }
            }

            if (opts.tick_ms > 0U) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= next_tick) {
                    emit_lines(daemon.step_bots());
                    next_tick = now + std::chrono::milliseconds(opts.tick_ms);
                }
            }
        }
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "martingale_server error: " << ex.what() << '\n';
        return 1;
    }
}
