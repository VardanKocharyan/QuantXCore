#include <gtest/gtest.h>

#include "QuantXCore/utils/ConfigLoader.hpp"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <stdlib.h>
#include <unistd.h>
#endif

namespace QuantXCore::utils {
namespace {

void set_test_env(const std::string& name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name.c_str(), value.c_str());
#else
    ::setenv(name.c_str(), value.c_str(), 1);
#endif
}

void unset_test_env(const std::string& name) {
#if defined(_WIN32)
    _putenv_s(name.c_str(), "");
#else
    ::unsetenv(name.c_str());
#endif
}

class ScopedEnvVar {
public:
    explicit ScopedEnvVar(std::string name) : name_(std::move(name)) {
        if (const char* current = std::getenv(name_.c_str()); current != nullptr) {
            original_ = std::string(current);
        }
    }

    ~ScopedEnvVar() {
        if (original_.has_value()) {
            set_test_env(name_, *original_);
        } else {
            unset_test_env(name_);
        }
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

    void set(const std::string& value) const { set_test_env(name_, value); }
    void unset() const { unset_test_env(name_); }

private:
    std::string name_;
    std::optional<std::string> original_;
};

std::filesystem::path make_unique_temp_dir() {
    static std::atomic<uint64_t> counter{0};
    const uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    const uint64_t pid = 0;
#else
    const uint64_t pid = static_cast<uint64_t>(::getpid());
#endif
    const auto dir = std::filesystem::temp_directory_path() /
                     ("quantxcore_config_loader_test_" + std::to_string(pid) + "_" +
                      std::to_string(seq));
    std::filesystem::create_directories(dir);
    return dir;
}

class ConfigLoaderTest : public ::testing::Test {
protected:
    void SetUp() override {
        temp_dir_ = make_unique_temp_dir();
        api_key_guard_.unset();
        api_secret_guard_.unset();
        legacy_secret_guard_.unset();
        env_override_guard_.unset();
        extra_var_guard_.unset();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    std::filesystem::path write_file(const std::filesystem::path& rel_path,
                                     const std::string& contents) {
        const auto full_path = temp_dir_ / rel_path;
        std::filesystem::create_directories(full_path.parent_path());
        std::ofstream out(full_path, std::ios::out | std::ios::binary | std::ios::trunc);
        EXPECT_TRUE(out.is_open());
        out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        out.flush();
        EXPECT_TRUE(out.good());
        return full_path;
    }

    std::filesystem::path temp_dir_;
    ScopedEnvVar api_key_guard_{ConfigLoader::kBinanceTestnetApiKeyEnv};
    ScopedEnvVar api_secret_guard_{ConfigLoader::kBinanceTestnetApiSecretEnv};
    ScopedEnvVar legacy_secret_guard_{ConfigLoader::kLegacyBinanceTestnetSecretKeyEnv};
    ScopedEnvVar env_override_guard_{ConfigLoader::kEnvFileOverrideEnv};
    ScopedEnvVar extra_var_guard_{"QUANTXCORE_TEST_CUSTOM_KEY"};
};

TEST_F(ConfigLoaderTest, LoadsUnifiedCredentialsFromEnvFile) {
    const auto env_path = write_file(
        "valid.env",
        "# comment line\n"
        "\n"
        "export BINANCE_TESTNET_API_KEY=\"synthetic_key_value\"\n"
        "BINANCE_TESTNET_API_SECRET='synthetic_secret=with_equals'\n"
        "QUANTXCORE_TEST_CUSTOM_KEY=   spaced_value   \r\n");

    std::string env_error = "stale_error";
    ASSERT_TRUE(ConfigLoader::load_env_file(env_path, false, &env_error)) << env_error;
    EXPECT_TRUE(env_error.empty());

    std::string error = "stale_credential_error";
    const auto creds = ConfigLoader::load_binance_testnet_credentials(&error);
    ASSERT_TRUE(creds.has_value()) << error;
    EXPECT_TRUE(creds->is_complete());
    EXPECT_EQ(creds->api_key, "synthetic_key_value");
    EXPECT_EQ(creds->api_secret, "synthetic_secret=with_equals");
    EXPECT_EQ(ConfigLoader::get_env("QUANTXCORE_TEST_CUSTOM_KEY"), "spaced_value");
    EXPECT_TRUE(error.empty());
}

TEST_F(ConfigLoaderTest, DuplicateKeysUseLastWinsWhileProcessEnvWinsByDefault) {
    const auto env_path = write_file(
        "duplicates.env",
        "BINANCE_TESTNET_API_KEY=first_file_key\n"
        "BINANCE_TESTNET_API_KEY=second_file_key\n"
        "BINANCE_TESTNET_API_SECRET=first_file_secret\n"
        "BINANCE_TESTNET_API_SECRET=second_file_secret\n");

    // Pre-existing process key wins; unset secret gets the LAST occurrence from .env.
    api_key_guard_.set("env_process_key");
    ASSERT_TRUE(ConfigLoader::load_env_file(env_path, /*overwrite=*/false));

    auto creds = ConfigLoader::load_binance_testnet_credentials();
    ASSERT_TRUE(creds.has_value());
    EXPECT_EQ(creds->api_key, "env_process_key");
    EXPECT_EQ(creds->api_secret, "second_file_secret");

    // With overwrite=true, last occurrence in .env overrides process env as well.
    ASSERT_TRUE(ConfigLoader::load_env_file(env_path, /*overwrite=*/true));
    creds = ConfigLoader::load_binance_testnet_credentials();
    ASSERT_TRUE(creds.has_value());
    EXPECT_EQ(creds->api_key, "second_file_key");
    EXPECT_EQ(creds->api_secret, "second_file_secret");
}

TEST_F(ConfigLoaderTest, HandlesUtf8BomInlineCommentsQuotingAndInvalidLines) {
    const std::string bom = "\xEF\xBB\xBF";
    const auto parsed_bom_key = ConfigLoader::parse_env_content(
        bom + "BINANCE_TESTNET_API_KEY=bom_key # trailing comment\n"
              "export\tBINANCE_TESTNET_API_SECRET=\"quoted # hash \\\"esc\\\" \\\\ slash\" # comment\n"
              "SINGLE_QUOTED='single # literal \\\"raw\\\"'   # trailing\n"
              "UNQUOTED_HASH=abc#123 # real comment\n"
              "EMPTY_QUOTED=\"\"\n"
              "EMPTY_COMMENT= # only comment\n"
              "export =should_ignore\n"
              "BAD KEY=should_ignore\n"
              "123BAD=should_ignore\n"
              "UNCLOSED_DOUBLE=\"unterminated\n"
              "UNCLOSED_SINGLE='unterminated\n"
              "TRAILING_JUNK=\"ok\" unexpected\n");

    ASSERT_EQ(parsed_bom_key.count("BINANCE_TESTNET_API_KEY"), 1u);
    EXPECT_EQ(parsed_bom_key.at("BINANCE_TESTNET_API_KEY"), "bom_key");
    ASSERT_EQ(parsed_bom_key.count("BINANCE_TESTNET_API_SECRET"), 1u);
    EXPECT_EQ(parsed_bom_key.at("BINANCE_TESTNET_API_SECRET"), "quoted # hash \"esc\" \\ slash");
    ASSERT_EQ(parsed_bom_key.count("SINGLE_QUOTED"), 1u);
    EXPECT_EQ(parsed_bom_key.at("SINGLE_QUOTED"), "single # literal \\\"raw\\\"");
    ASSERT_EQ(parsed_bom_key.count("UNQUOTED_HASH"), 1u);
    EXPECT_EQ(parsed_bom_key.at("UNQUOTED_HASH"), "abc#123");
    ASSERT_EQ(parsed_bom_key.count("EMPTY_QUOTED"), 1u);
    EXPECT_EQ(parsed_bom_key.at("EMPTY_QUOTED"), "");
    ASSERT_EQ(parsed_bom_key.count("EMPTY_COMMENT"), 1u);
    EXPECT_EQ(parsed_bom_key.at("EMPTY_COMMENT"), "");

    EXPECT_EQ(parsed_bom_key.count("export"), 0u);
    EXPECT_EQ(parsed_bom_key.count("BAD KEY"), 0u);
    EXPECT_EQ(parsed_bom_key.count("123BAD"), 0u);
    EXPECT_EQ(parsed_bom_key.count("UNCLOSED_DOUBLE"), 0u);
    EXPECT_EQ(parsed_bom_key.count("UNCLOSED_SINGLE"), 0u);
    EXPECT_EQ(parsed_bom_key.count("TRAILING_JUNK"), 0u);

    // BOM before a full-line comment and before export
    const auto parsed_bom_comment = ConfigLoader::parse_env_content(
        bom + "# comment with = sign\n"
              "export EXPORT_KEY=value_after_bom_comment\n");
    EXPECT_EQ(parsed_bom_comment.size(), 1u);
    EXPECT_EQ(parsed_bom_comment.at("EXPORT_KEY"), "value_after_bom_comment");

    // Embedded NUL byte in value is rejected safely.
    std::string nul_content = "NUL_KEY=before";
    nul_content.push_back('\0');
    nul_content += "after\nVALID_KEY=ok\n";
    const auto parsed_nul = ConfigLoader::parse_env_content(nul_content);
    EXPECT_EQ(parsed_nul.count("NUL_KEY"), 0u);
    EXPECT_EQ(parsed_nul.at("VALID_KEY"), "ok");
}

TEST_F(ConfigLoaderTest, UnifiedEnvDiscoveryOrderAndBoundaries) {
    // Build a synthetic project tree inside temp_dir_ (isolated from the real repo).
    const auto project_root = temp_dir_ / "fake_repo";
    const auto build_sub = project_root / "cmake-build-release" / "src";
    const auto outside_dir = temp_dir_ / "outside";
    std::filesystem::create_directories(build_sub);
    std::filesystem::create_directories(outside_dir);

    write_file("fake_repo/CMakeLists.txt", "project(Fake)\n");
    write_file("fake_repo/.env.example", "BINANCE_TESTNET_API_KEY=your_api_key\n");
    const auto root_env = write_file("fake_repo/.env", "QUANTXCORE_TEST_CUSTOM_KEY=from_root\n");

    // 1. Running from build subdir walks up to project root .env.
    const auto from_build = ConfigLoader::resolve_env_file_path(build_sub, std::nullopt);
    ASSERT_TRUE(from_build.has_value());
    EXPECT_EQ(std::filesystem::weakly_canonical(*from_build),
              std::filesystem::weakly_canonical(root_env));

    // 2. Running outside any project does not escape, but falls back to anchor_dir's project root.
    EXPECT_FALSE(ConfigLoader::resolve_env_file_path(outside_dir, std::nullopt).has_value());
    const auto from_anchor = ConfigLoader::resolve_env_file_path(outside_dir, build_sub);
    ASSERT_TRUE(from_anchor.has_value());
    EXPECT_EQ(std::filesystem::weakly_canonical(*from_anchor),
              std::filesystem::weakly_canonical(root_env));

    // 3. CWD .env wins over project root .env.
    const auto sub_env = write_file(
        "fake_repo/cmake-build-release/src/.env", "QUANTXCORE_TEST_CUSTOM_KEY=from_cwd\n");
    const auto cwd_wins = ConfigLoader::resolve_env_file_path(build_sub, project_root);
    ASSERT_TRUE(cwd_wins.has_value());
    EXPECT_EQ(std::filesystem::weakly_canonical(*cwd_wins),
              std::filesystem::weakly_canonical(sub_env));

    // 4. QUANTXCORE_ENV_FILE explicit override wins over everything.
    const auto custom_env = write_file("custom.env", "QUANTXCORE_TEST_CUSTOM_KEY=from_override\n");
    env_override_guard_.set(custom_env.string());
    const auto override_wins = ConfigLoader::resolve_env_file_path(build_sub, project_root);
    ASSERT_TRUE(override_wins.has_value());
    EXPECT_EQ(*override_wins, custom_env);
}

TEST_F(ConfigLoaderTest, MissingFileAndDirectoryPathHandledSafely) {
    std::string error = "stale";
    EXPECT_FALSE(ConfigLoader::load_env_file(temp_dir_ / "does_not_exist.env", false, &error));
    EXPECT_TRUE(error.empty());

    EXPECT_FALSE(ConfigLoader::load_env_file(temp_dir_, false, &error));
    EXPECT_FALSE(error.empty());
}

TEST_F(ConfigLoaderTest, RejectsMissingPartialAndPlaceholderCredentialsWithoutLeakingValues) {
    std::string error;
    EXPECT_FALSE(ConfigLoader::load_binance_testnet_credentials(&error).has_value());
    EXPECT_NE(error.find(ConfigLoader::kBinanceTestnetApiKeyEnv), std::string::npos);
    EXPECT_NE(error.find(ConfigLoader::kBinanceTestnetApiSecretEnv), std::string::npos);

    // Only secret missing: must name secret only and never leak api_key value.
    api_key_guard_.set("synthetic_secret_api_key_999");
    api_secret_guard_.unset();
    EXPECT_FALSE(ConfigLoader::load_binance_testnet_credentials(&error).has_value());
    EXPECT_EQ(error.find(ConfigLoader::kBinanceTestnetApiKeyEnv), std::string::npos);
    EXPECT_NE(error.find(ConfigLoader::kBinanceTestnetApiSecretEnv), std::string::npos);
    EXPECT_EQ(error.find("synthetic_secret_api_key_999"), std::string::npos);

    // Only key missing: must name key only and never leak api_secret value.
    api_key_guard_.unset();
    api_secret_guard_.set("synthetic_secret_api_secret_888");
    EXPECT_FALSE(ConfigLoader::load_binance_testnet_credentials(&error).has_value());
    EXPECT_NE(error.find(ConfigLoader::kBinanceTestnetApiKeyEnv), std::string::npos);
    EXPECT_EQ(error.find(ConfigLoader::kBinanceTestnetApiSecretEnv), std::string::npos);
    EXPECT_EQ(error.find("synthetic_secret_api_secret_888"), std::string::npos);

    // Template placeholders rejected.
    api_key_guard_.set("your_binance_testnet_api_key_here");
    api_secret_guard_.set("your_binance_testnet_api_secret_here");
    EXPECT_FALSE(ConfigLoader::load_binance_testnet_credentials(&error).has_value());
    EXPECT_NE(error.find(ConfigLoader::kBinanceTestnetApiKeyEnv), std::string::npos);
    EXPECT_NE(error.find(ConfigLoader::kBinanceTestnetApiSecretEnv), std::string::npos);

    api_key_guard_.set("YOUR_API_KEY");
    api_secret_guard_.set("YOUR_SECRET_KEY");
    EXPECT_FALSE(ConfigLoader::load_binance_testnet_credentials().has_value());

    BinanceCredentials incomplete{"only_key", ""};
    EXPECT_FALSE(incomplete.is_complete());
}

TEST_F(ConfigLoaderTest, ReportsMigrationHintForLegacySecretKeyWithoutLeakingValue) {
    api_key_guard_.set("synthetic_key_value");
    legacy_secret_guard_.set("do_not_leak_this_legacy_secret");

    std::string error;
    const auto creds = ConfigLoader::load_binance_testnet_credentials(&error);
    EXPECT_FALSE(creds.has_value());
    EXPECT_NE(error.find(ConfigLoader::kBinanceTestnetApiSecretEnv), std::string::npos);
    EXPECT_NE(error.find(ConfigLoader::kLegacyBinanceTestnetSecretKeyEnv), std::string::npos);
    EXPECT_EQ(error.find("do_not_leak_this_legacy_secret"), std::string::npos);
    EXPECT_EQ(error.find("synthetic_key_value"), std::string::npos);
}

TEST_F(ConfigLoaderTest, PropertyEnvParserRoundtripBomInvarianceAndLastWins) {
    std::mt19937_64 rng(0x5155414E54ULL);
    const std::vector<std::string> key_pool = {
        "KEY_ALPHA", "KEY_BETA", "KEY_GAMMA", "KEY_DELTA", "_UNDERSCORE_1"
    };
    const std::string val_chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_=+-/:#";

    auto gen_value = [&](bool allow_spaces) {
        std::uniform_int_distribution<std::size_t> len_dist(0, 18);
        const std::size_t len = len_dist(rng);
        std::string alphabet = allow_spaces ? (val_chars + " ") : val_chars;
        std::uniform_int_distribution<std::size_t> char_dist(0, alphabet.size() - 1);
        std::string out;
        out.reserve(len);
        for (std::size_t i = 0; i < len; ++i) {
            out.push_back(alphabet[char_dist(rng)]);
        }
        return out;
    };

    for (int trial = 0; trial < 150; ++trial) {
        std::map<std::string, std::string> expected;
        std::string doc;
        std::uniform_int_distribution<int> lines_dist(1, 12);
        std::uniform_int_distribution<std::size_t> key_dist(0, key_pool.size() - 1);
        std::uniform_int_distribution<int> style_dist(0, 2);
        std::uniform_int_distribution<int> bool_dist(0, 1);

        const int num_lines = lines_dist(rng);
        for (int i = 0; i < num_lines; ++i) {
            const std::string& key = key_pool[key_dist(rng)];
            const int style = style_dist(rng);
            const std::string prefix = bool_dist(rng) ? "export " : "";
            const std::string nl = bool_dist(rng) ? "\r\n" : "\n";

            if (style == 0) {
                // Single-quoted (no single quote in alphabet).
                const std::string val = gen_value(/*allow_spaces=*/true);
                expected[key] = val;
                doc += prefix + key + "='" + val + "'" + (bool_dist(rng) ? " # note" : "") + nl;
            } else if (style == 1) {
                // Double-quoted with escaped quotes/backslashes.
                std::string val = gen_value(/*allow_spaces=*/true);
                if (bool_dist(rng)) {
                    val += "\"\\";
                }
                std::string escaped;
                for (char ch : val) {
                    if (ch == '"' || ch == '\\') {
                        escaped.push_back('\\');
                    }
                    escaped.push_back(ch);
                }
                expected[key] = val;
                doc += prefix + key + "=\"" + escaped + "\"" + (bool_dist(rng) ? " # note" : "") +
                       nl;
            } else {
                // Unquoted (no spaces, non-leading '#').
                std::string val = gen_value(/*allow_spaces=*/false);
                if (!val.empty() && val.front() == '#') {
                    val.front() = 'X';
                }
                expected[key] = val;
                doc += prefix + key + "=" + val + (bool_dist(rng) ? "  # inline" : "") + nl;
            }
        }

        const auto parsed = ConfigLoader::parse_env_content(doc);
        ASSERT_EQ(parsed, expected) << "Failed on trial " << trial << " doc:\n" << doc;

        // BOM invariance property.
        const auto parsed_with_bom = ConfigLoader::parse_env_content("\xEF\xBB\xBF" + doc);
        EXPECT_EQ(parsed_with_bom, parsed);

        // Trim idempotence property on generated values.
        for (const auto& [k, v] : parsed) {
            (void)k;
            EXPECT_EQ(ConfigLoader::trim(ConfigLoader::trim(v)), ConfigLoader::trim(v));
        }
    }
}

} // namespace
} // namespace QuantXCore::utils
