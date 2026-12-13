#include <gtest/gtest.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef QUANTXCORE_EXE_PATH
#error "QUANTXCORE_EXE_PATH must be defined by CMake for main_cli_test."
#endif

namespace {

struct ProcessResult {
    int exit_code{-1};
    int term_signal{0};
    bool exited_normally{false};
    std::string stdout_text;
    std::string stderr_text;
};

std::string format_abnormal_exit(const ProcessResult& res) {
    std::string msg = "Subprocess did not exit normally";
    if (res.term_signal != 0) {
        msg += " (terminated by signal " + std::to_string(res.term_signal) + ")";
    }
    if (!res.stderr_text.empty()) {
        msg += "; stderr: " + res.stderr_text;
    }
    return msg;
}

class ScopedTempDir {
public:
    ScopedTempDir() {
        const auto base = std::filesystem::temp_directory_path();
        std::string tmpl = (base / "quantxcore_main_cli_test_XXXXXX").string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char* created = ::mkdtemp(buf.data());
        if (created == nullptr) {
            throw std::runtime_error("Failed to create temporary directory for main_cli_test.");
        }
        path_ = std::filesystem::path(created);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

void drain_pipes_concurrently(int stdout_fd, int stderr_fd,
                              std::string& stdout_out, std::string& stderr_out) {
    struct pollfd fds[2]{};
    fds[0].fd = stdout_fd;
    fds[0].events = POLLIN;
    fds[1].fd = stderr_fd;
    fds[1].events = POLLIN;

    int open_count = 2;
    char buffer[4096];

    while (open_count > 0) {
        const int ready = ::poll(fds, 2, -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        for (int i = 0; i < 2; ++i) {
            if (fds[i].fd < 0 || fds[i].revents == 0) {
                continue;
            }

            if ((fds[i].revents & (POLLIN | POLLHUP)) != 0) {
                const ssize_t n = ::read(fds[i].fd, buffer, sizeof(buffer));
                if (n > 0) {
                    std::string& target = (i == 0) ? stdout_out : stderr_out;
                    target.append(buffer, static_cast<std::size_t>(n));
                    continue;
                }
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                // EOF (n == 0) or fatal read error: stop polling this descriptor.
                fds[i].fd = -1;
                --open_count;
            } else if ((fds[i].revents & (POLLERR | POLLNVAL)) != 0) {
                fds[i].fd = -1;
                --open_count;
            }
        }
    }
}

std::vector<std::string> build_isolated_env(const std::map<std::string, std::string>& overrides) {
    std::map<std::string, std::string> env_map;

    // Preserve only runtime loader / sanitizer / basic system vars so child processes
    // run cleanly under Release and ASan/UBSan without inheriting developer QUANTXCORE_*
    // or BINANCE_* environment variables.
    static constexpr const char* kPassthroughVars[] = {
        "PATH",
        "LD_LIBRARY_PATH",
        "ASAN_OPTIONS",
        "UBSAN_OPTIONS",
        "LSAN_OPTIONS",
        "TSAN_OPTIONS",
        "TMPDIR",
    };

    for (const char* name : kPassthroughVars) {
        if (const char* val = std::getenv(name); val != nullptr) {
            env_map[name] = val;
        }
    }

    for (const auto& [k, v] : overrides) {
        env_map[k] = v;
    }

    std::vector<std::string> env_strings;
    env_strings.reserve(env_map.size());
    for (const auto& [k, v] : env_map) {
        env_strings.push_back(k + "=" + v);
    }
    return env_strings;
}

ProcessResult run_quantxcore(
    const std::vector<std::string>& args,
    const std::map<std::string, std::string>& env_overrides = {},
    const std::filesystem::path& working_dir = {}) {
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    if (::pipe(stdout_pipe) != 0) {
        ADD_FAILURE() << "pipe(stdout) failed: " << std::strerror(errno);
        return {};
    }
    if (::pipe(stderr_pipe) != 0) {
        ::close(stdout_pipe[0]);
        ::close(stdout_pipe[1]);
        ADD_FAILURE() << "pipe(stderr) failed: " << std::strerror(errno);
        return {};
    }

    const std::string exe_path = QUANTXCORE_EXE_PATH;
    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(exe_path);
    for (const auto& arg : args) {
        argv_storage.push_back(arg);
    }

    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1);
    for (auto& s : argv_storage) {
        argv_ptrs.push_back(s.data());
    }
    argv_ptrs.push_back(nullptr);

    std::vector<std::string> env_storage = build_isolated_env(env_overrides);
    std::vector<char*> env_ptrs;
    env_ptrs.reserve(env_storage.size() + 1);
    for (auto& s : env_storage) {
        env_ptrs.push_back(s.data());
    }
    env_ptrs.push_back(nullptr);

    const std::string cwd_str = working_dir.empty() ? std::string{} : working_dir.string();

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(stdout_pipe[0]);
        ::close(stdout_pipe[1]);
        ::close(stderr_pipe[0]);
        ::close(stderr_pipe[1]);
        ADD_FAILURE() << "fork() failed: " << std::strerror(errno);
        return {};
    }

    if (pid == 0) {
        ::close(stdout_pipe[0]);
        ::close(stderr_pipe[0]);

        if (::dup2(stdout_pipe[1], STDOUT_FILENO) < 0 ||
            ::dup2(stderr_pipe[1], STDERR_FILENO) < 0) {
            ::_exit(126);
        }
        ::close(stdout_pipe[1]);
        ::close(stderr_pipe[1]);

        const int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::close(devnull);
        }

        if (!cwd_str.empty() && ::chdir(cwd_str.c_str()) != 0) {
            ::_exit(125);
        }

        ::execve(exe_path.c_str(), argv_ptrs.data(), env_ptrs.data());
        ::_exit(127);
    }

    ::close(stdout_pipe[1]);
    ::close(stderr_pipe[1]);

    ProcessResult result;
    drain_pipes_concurrently(stdout_pipe[0], stderr_pipe[0],
                             result.stdout_text, result.stderr_text);
    ::close(stdout_pipe[0]);
    ::close(stderr_pipe[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            ADD_FAILURE() << "waitpid() failed: " << std::strerror(errno);
            return result;
        }
    }

    if (WIFEXITED(status)) {
        result.exited_normally = true;
        result.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.term_signal = WTERMSIG(status);
    }
    return result;
}

void write_text_file(const std::filesystem::path& path, std::string_view content) {
    std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << "Failed to write file: " << path;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    ASSERT_TRUE(out.good());
}

TEST(MainCliIntegrationTest, HelpFlagExitsZeroPrintsUsageToStdoutAndCreatesNoDb) {
    ScopedTempDir tmp;
    const auto db_path = tmp.path() / "help_should_not_exist.db";

    const auto res = run_quantxcore(
        {"--help"},
        {{"QUANTXCORE_DB_PATH", db_path.string()}},
        tmp.path());

    ASSERT_TRUE(res.exited_normally) << format_abnormal_exit(res);
    EXPECT_EQ(res.exit_code, 0);
    EXPECT_TRUE(res.stderr_text.empty()) << "Unexpected stderr: " << res.stderr_text;
    EXPECT_NE(res.stdout_text.find("Usage:"), std::string::npos);
    EXPECT_NE(res.stdout_text.find("--market"), std::string::npos);
    EXPECT_NE(res.stdout_text.find("--env"), std::string::npos);
    EXPECT_NE(res.stdout_text.find("--mode"), std::string::npos);
    EXPECT_NE(res.stdout_text.find("--capital"), std::string::npos);
    EXPECT_NE(res.stdout_text.find("--db-path"), std::string::npos);
    EXPECT_NE(res.stdout_text.find("--allow-live-trading"), std::string::npos);
    EXPECT_NE(res.stdout_text.find("QUANTXCORE_MARKET"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(db_path));
}

TEST(MainCliIntegrationTest, UnknownFlagAndInvalidValuesFailClosedWithStderrOnlyAndNoDb) {
    ScopedTempDir tmp;
    const auto db_path = tmp.path() / "invalid_cli.db";

    const std::vector<std::vector<std::string>> bad_invocations = {
        {"--not-a-real-flag", "--db-path", db_path.string()},
        {"--market", "margin", "--db-path", db_path.string()},
        {"--capital", "-50", "--db-path", db_path.string()},
        {"--market", "spot", "--env", "futures-testnet", "--db-path", db_path.string()},
        {"--mode", "live", "--db-path", db_path.string()},
    };

    for (const auto& args : bad_invocations) {
        const auto res = run_quantxcore(args, {}, tmp.path());
        ASSERT_TRUE(res.exited_normally) << format_abnormal_exit(res);
        EXPECT_EQ(res.exit_code, 1);
        EXPECT_TRUE(res.stdout_text.empty()) << "Unexpected stdout: " << res.stdout_text;
        EXPECT_NE(res.stderr_text.find("[CONFIG]"), std::string::npos)
            << "Expected [CONFIG] in stderr, got: " << res.stderr_text;
        EXPECT_NE(res.stderr_text.find("--help"), std::string::npos);
        EXPECT_FALSE(std::filesystem::exists(db_path));
    }
}

TEST(MainCliIntegrationTest, ProcessEnvLiveModeRequiresCliAllowLiveTradingFlag) {
    ScopedTempDir tmp;
    const auto db_path = tmp.path() / "env_live_rejected.db";

    const auto res = run_quantxcore(
        {"--db-path", db_path.string()},
        {
            {"QUANTXCORE_MODE", "live"},
            {"QUANTXCORE_ALLOW_LIVE_TRADING", "1"},
        },
        tmp.path());

    ASSERT_TRUE(res.exited_normally) << format_abnormal_exit(res);
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_TRUE(res.stdout_text.empty());
    EXPECT_NE(res.stderr_text.find("[CONFIG]"), std::string::npos);
    EXPECT_NE(res.stderr_text.find("--allow-live-trading"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(db_path));
}

TEST(MainCliIntegrationTest, CliArgumentsOverrideProcessEnvironmentVariables) {
    ScopedTempDir tmp;
    const auto db_dir = tmp.path() / "db_is_a_directory";
    std::filesystem::create_directory(db_dir);

    // 1) Process env requests LIVE without --allow-live-trading, but CLI overrides to PAPER
    //    and points --db-path to a directory. Reaching DatabaseInitFailed proves CLI overrode
    //    QUANTXCORE_MODE=live and QUANTXCORE_DB_PATH.
    const auto paper_override = run_quantxcore(
        {"--mode", "paper", "--db-path", db_dir.string()},
        {
            {"QUANTXCORE_MODE", "live"},
            {"QUANTXCORE_DB_PATH", (tmp.path() / "unused.db").string()},
        },
        tmp.path());

    ASSERT_TRUE(paper_override.exited_normally) << format_abnormal_exit(paper_override);
    EXPECT_EQ(paper_override.exit_code, 1);
    EXPECT_TRUE(paper_override.stdout_text.empty());
    EXPECT_NE(paper_override.stderr_text.find("[BOOTSTRAP:DatabaseInitFailed]"), std::string::npos)
        << "stderr: " << paper_override.stderr_text;
    EXPECT_FALSE(std::filesystem::exists(tmp.path() / "unused.db"));

    // 2) Process env selects futures/futures-testnet, but CLI overrides to spot/production
    //    with --mode live --allow-live-trading. Rejection must report Production live orders
    //    disabled (not Futures unsupported), proving CLI precedence.
    const auto db_path = tmp.path() / "prod_override.db";
    const auto market_override = run_quantxcore(
        {"--market", "spot", "--env", "production", "--mode", "live", "--allow-live-trading",
         "--db-path", db_path.string()},
        {
            {"QUANTXCORE_MARKET", "futures"},
            {"QUANTXCORE_ENVIRONMENT", "futures-testnet"},
        },
        tmp.path());

    ASSERT_TRUE(market_override.exited_normally) << format_abnormal_exit(market_override);
    EXPECT_EQ(market_override.exit_code, 1);
    EXPECT_TRUE(market_override.stdout_text.empty());
    EXPECT_NE(market_override.stderr_text.find("[BOOTSTRAP:OmsStartupRejected]"), std::string::npos)
        << "stderr: " << market_override.stderr_text;
    EXPECT_NE(market_override.stderr_text.find("Production live orders are disabled"),
              std::string::npos)
        << "stderr: " << market_override.stderr_text;
    EXPECT_FALSE(std::filesystem::exists(db_path));
}

TEST(MainCliIntegrationTest, UnsupportedLiveTargetsFailBeforeDbCreationWithoutBanner) {
    ScopedTempDir tmp;
    const auto db_path = tmp.path() / "unsupported_live.db";

    struct Case {
        std::vector<std::string> args;
        std::string expected_substring;
    };

    const std::vector<Case> cases = {
        {{"--market", "spot", "--env", "production", "--mode", "live", "--allow-live-trading",
          "--db-path", db_path.string()},
         "Production live orders are disabled"},
        {{"--market", "futures", "--env", "futures-testnet", "--mode", "live",
          "--allow-live-trading", "--db-path", db_path.string()},
         "USD-M Futures live execution is not supported"},
        {{"--market", "futures", "--env", "production", "--mode", "live", "--allow-live-trading",
          "--db-path", db_path.string()},
         "USD-M Futures live execution is not supported"},
    };

    for (const auto& tc : cases) {
        const auto res = run_quantxcore(tc.args, {}, tmp.path());
        ASSERT_TRUE(res.exited_normally) << format_abnormal_exit(res);
        EXPECT_EQ(res.exit_code, 1);
        EXPECT_TRUE(res.stdout_text.empty()) << "Unexpected stdout: " << res.stdout_text;
        EXPECT_NE(res.stderr_text.find("[BOOTSTRAP:OmsStartupRejected]"), std::string::npos);
        EXPECT_NE(res.stderr_text.find(tc.expected_substring), std::string::npos);
        EXPECT_FALSE(std::filesystem::exists(db_path));
    }
}

TEST(MainCliIntegrationTest, DotEnvNeverInfluencesAppConfigAndLiveMissingCredentialsFailClosed) {
    ScopedTempDir tmp;
    const auto db_dir = tmp.path() / "paper_db_dir";
    std::filesystem::create_directory(db_dir);
    const auto dotenv_path = tmp.path() / ".env";

    // Write invalid QUANTXCORE_* values into .env; they must never be read into AppConfig.
    write_text_file(
        dotenv_path,
        "QUANTXCORE_MARKET=invalid_market\n"
        "QUANTXCORE_MODE=live\n"
        "QUANTXCORE_CAPITAL=-999\n"
        "BINANCE_TESTNET_API_KEY=your_binance_testnet_api_key_here\n"
        "BINANCE_TESTNET_API_SECRET=your_binance_testnet_api_secret_here\n");

    // In paper mode, .env is completely ignored and bootstrap proceeds to DB init.
    const auto paper_res = run_quantxcore(
        {"--db-path", db_dir.string()},
        {{"QUANTXCORE_ENV_FILE", dotenv_path.string()}},
        tmp.path());
    ASSERT_TRUE(paper_res.exited_normally) << format_abnormal_exit(paper_res);
    EXPECT_EQ(paper_res.exit_code, 1);
    EXPECT_TRUE(paper_res.stdout_text.empty());
    EXPECT_NE(paper_res.stderr_text.find("[BOOTSTRAP:DatabaseInitFailed]"), std::string::npos)
        << "stderr: " << paper_res.stderr_text;

    // In Spot Testnet LIVE mode with placeholder creds, bootstrap rejects without creating DB
    // and never prints [CONFIG CONFIRMED].
    const auto live_db = tmp.path() / "live_missing_creds.db";
    const auto live_res = run_quantxcore(
        {"--market", "spot", "--env", "spot-testnet", "--mode", "live", "--allow-live-trading",
         "--db-path", live_db.string()},
        {{"QUANTXCORE_ENV_FILE", dotenv_path.string()}},
        tmp.path());
    ASSERT_TRUE(live_res.exited_normally) << format_abnormal_exit(live_res);
    EXPECT_EQ(live_res.exit_code, 1);
    EXPECT_TRUE(live_res.stdout_text.empty());
    EXPECT_NE(live_res.stderr_text.find("[BOOTSTRAP:OmsStartupRejected]"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(live_db));
}

TEST(MainCliIntegrationTest, EnvFileLoadFailureReportedAsBootstrapErrorWithoutDbCreation) {
    ScopedTempDir tmp;
    const auto env_dir = tmp.path() / "env_is_a_directory";
    std::filesystem::create_directory(env_dir);
    const auto db_path = tmp.path() / "env_fail.db";

    const auto res = run_quantxcore(
        {"--market", "spot", "--env", "spot-testnet", "--mode", "live", "--allow-live-trading",
         "--db-path", db_path.string()},
        {{"QUANTXCORE_ENV_FILE", env_dir.string()}},
        tmp.path());

    ASSERT_TRUE(res.exited_normally) << format_abnormal_exit(res);
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_TRUE(res.stdout_text.empty());
    EXPECT_NE(res.stderr_text.find("[BOOTSTRAP:EnvFileLoadFailed]"), std::string::npos)
        << "stderr: " << res.stderr_text;
    EXPECT_FALSE(std::filesystem::exists(db_path));
}

TEST(MainCliIntegrationTest, PropertyFailClosedInvariantsAcrossGeneratedInvalidAndRejectedInputs) {
    ScopedTempDir tmp;
    std::mt19937 rng(0x1063C11u);

    const std::vector<std::string> invalid_markets = {"", "margin", "options", "spot\n"};
    const std::vector<std::string> invalid_envs = {"", "devnet", "staging", "testnet"};
    const std::vector<std::string> invalid_capitals = {"0", "-100", "nan", "inf", "abc"};
    const std::string sentinel_secret = "SYNTHETIC_SENTINEL_SECRET_DO_NOT_LEAK_987654321";

    for (int trial = 0; trial < 20; ++trial) {
        const auto db_path = tmp.path() / ("prop_fail_" + std::to_string(trial) + ".db");
        std::vector<std::string> args;
        std::map<std::string, std::string> env;

        const int category = trial % 5;
        if (category == 0) {
            // Invalid CLI market
            args = {"--market", invalid_markets[rng() % invalid_markets.size()],
                    "--db-path", db_path.string()};
        } else if (category == 1) {
            // Invalid env var
            env["QUANTXCORE_ENVIRONMENT"] = invalid_envs[rng() % invalid_envs.size()];
            args = {"--db-path", db_path.string()};
        } else if (category == 2) {
            // Invalid capital via CLI or env
            if (rng() % 2 == 0) {
                args = {"--capital", invalid_capitals[rng() % invalid_capitals.size()],
                        "--db-path", db_path.string()};
            } else {
                env["QUANTXCORE_CAPITAL"] = invalid_capitals[rng() % invalid_capitals.size()];
                args = {"--db-path", db_path.string()};
            }
        } else if (category == 3) {
            // Incompatible market/env pair
            const bool spot_with_fut = (rng() % 2 == 0);
            args = {"--market", spot_with_fut ? "spot" : "futures",
                    "--env", spot_with_fut ? "futures-testnet" : "spot-testnet",
                    "--db-path", db_path.string()};
        } else {
            // Spot Testnet LIVE with malformed/partial credentials containing sentinel secret.
            // Isolate from any real repository .env via a non-existent temporary QUANTXCORE_ENV_FILE.
            env["QUANTXCORE_ENV_FILE"] = (tmp.path() / "nonexistent.env").string();
            env["BINANCE_TESTNET_API_KEY"] = "   ";
            env["BINANCE_TESTNET_API_SECRET"] = sentinel_secret;
            args = {"--market", "spot", "--env", "spot-testnet",
                    "--mode", "live", "--allow-live-trading",
                    "--db-path", db_path.string()};
        }

        const auto res = run_quantxcore(args, env, tmp.path());
        ASSERT_TRUE(res.exited_normally) << "Trial " << trial << ": " << format_abnormal_exit(res);
        EXPECT_EQ(res.exit_code, 1) << "Trial " << trial << " expected exit 1";
        EXPECT_TRUE(res.stdout_text.empty())
            << "Trial " << trial << " wrote unexpected stdout: " << res.stdout_text;
        EXPECT_FALSE(res.stderr_text.empty())
            << "Trial " << trial << " produced empty stderr";
        EXPECT_TRUE(res.stderr_text.find("[CONFIG]") != std::string::npos ||
                    res.stderr_text.find("[BOOTSTRAP:") != std::string::npos)
            << "Trial " << trial << " missing error prefix: " << res.stderr_text;
        EXPECT_EQ(res.stdout_text.find(sentinel_secret), std::string::npos)
            << "Trial " << trial << " leaked secret to stdout";
        EXPECT_EQ(res.stderr_text.find(sentinel_secret), std::string::npos)
            << "Trial " << trial << " leaked secret to stderr";
        EXPECT_FALSE(std::filesystem::exists(db_path))
            << "Trial " << trial << " created DB file on rejected startup";
    }
}

} // namespace
