#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#if !defined(_WIN32)
#include <stdlib.h>
#endif

namespace QuantXCore::utils {

struct BinanceCredentials {
    std::string api_key;
    std::string api_secret;

    [[nodiscard]] bool is_complete() const noexcept {
        return !api_key.empty() && !api_secret.empty();
    }
};

class ConfigLoader {
public:
    static constexpr const char* kBinanceTestnetApiKeyEnv = "BINANCE_TESTNET_API_KEY";
    static constexpr const char* kBinanceTestnetApiSecretEnv = "BINANCE_TESTNET_API_SECRET";
    static constexpr const char* kLegacyBinanceTestnetSecretKeyEnv = "BINANCE_TESTNET_SECRET_KEY";
    static constexpr const char* kEnvFileOverrideEnv = "QUANTXCORE_ENV_FILE";

    // Trims leading and trailing ASCII whitespace without allocating.
    [[nodiscard]] static std::string_view trim_view(std::string_view str) noexcept {
        while (!str.empty() && is_ascii_space(str.front())) {
            str.remove_prefix(1);
        }
        while (!str.empty() && is_ascii_space(str.back())) {
            str.remove_suffix(1);
        }
        return str;
    }

    // Trims whitespace from both ends of a string.
    [[nodiscard]] static std::string trim(std::string_view str) {
        return std::string(trim_view(str));
    }

    // Validates POSIX/dotenv environment variable identifiers: [A-Za-z_][A-Za-z0-9_]*
    [[nodiscard]] static bool is_valid_env_key(std::string_view key) noexcept {
        if (key.empty()) {
            return false;
        }
        const auto first = static_cast<unsigned char>(key.front());
        if (!(std::isalpha(first) || first == '_')) {
            return false;
        }
        for (std::size_t i = 1; i < key.size(); ++i) {
            const auto ch = static_cast<unsigned char>(key[i]);
            if (!(std::isalnum(ch) || ch == '_')) {
                return false;
            }
        }
        return true;
    }

    // Parses .env text into key/value pairs with consistent last-wins intra-file semantics.
    // Handles UTF-8 BOM, CRLF/LF endings, optional `export` prefix, single/double quotes
    // (including standard double-quote escapes), and inline comments.
    [[nodiscard]] static std::map<std::string, std::string>
    parse_env_content(std::string_view content) {
        std::map<std::string, std::string> parsed;

        // Strip UTF-8 BOM if present at start of content.
        if (content.size() >= 3 &&
            static_cast<unsigned char>(content[0]) == 0xEF &&
            static_cast<unsigned char>(content[1]) == 0xBB &&
            static_cast<unsigned char>(content[2]) == 0xBF) {
            content.remove_prefix(3);
        }

        std::size_t pos = 0;
        while (pos < content.size()) {
            const std::size_t nl_pos = content.find('\n', pos);
            std::string_view line = (nl_pos == std::string_view::npos)
                                        ? content.substr(pos)
                                        : content.substr(pos, nl_pos - pos);
            pos = (nl_pos == std::string_view::npos) ? content.size() : nl_pos + 1;

            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }

            const std::string_view ltrimmed = ltrim_view(line);
            if (ltrimmed.empty() || ltrimmed.front() == '#') {
                continue;
            }

            const std::size_t eq_pos = ltrimmed.find('=');
            if (eq_pos == std::string_view::npos) {
                continue;
            }

            std::string_view raw_key = ltrimmed.substr(0, eq_pos);
            if (raw_key.size() > 6 && raw_key.compare(0, 6, "export") == 0 &&
                is_ascii_space(raw_key[6])) {
                raw_key = trim_view(raw_key.substr(6));
            } else {
                raw_key = trim_view(raw_key);
            }

            if (!is_valid_env_key(raw_key)) {
                continue;
            }

            const std::string_view raw_value = ltrim_view(ltrimmed.substr(eq_pos + 1));
            std::optional<std::string> parsed_value = parse_env_value(raw_value);
            if (!parsed_value.has_value()) {
                continue;
            }

            parsed[std::string(raw_key)] = std::move(*parsed_value);
        }

        return parsed;
    }

    // Resolves the .env file path using the unified discovery order shared with Python:
    // 1. QUANTXCORE_ENV_FILE environment override (returned as-is if non-empty)
    // 2. start_dir/.env (defaults to current working directory)
    // 3. Nearest .env walking upward from start_dir bounded by the repository root
    // 4. anchor_dir/.env or nearest .env walking upward from anchor_dir bounded by repo root
    [[nodiscard]] static std::optional<std::filesystem::path> resolve_env_file_path(
        const std::optional<std::filesystem::path>& start_dir = std::nullopt,
        const std::optional<std::filesystem::path>& anchor_dir = std::nullopt) {
        const std::string override_path = trim(get_env(kEnvFileOverrideEnv));
        if (!override_path.empty()) {
            return std::filesystem::path(override_path);
        }

        std::error_code ec;
        const std::filesystem::path cwd =
            start_dir.has_value() ? *start_dir : std::filesystem::current_path(ec);
        if (!ec && !cwd.empty()) {
            const auto cwd_env = cwd / ".env";
            if (std::filesystem::is_regular_file(cwd_env, ec)) {
                return cwd_env;
            }
            if (auto found = find_env_in_project_ancestors(cwd); found.has_value()) {
                return found;
            }
        }

        if (anchor_dir.has_value() && !anchor_dir->empty()) {
            ec.clear();
            const auto anchor_env = *anchor_dir / ".env";
            if (std::filesystem::is_regular_file(anchor_env, ec)) {
                return anchor_env;
            }
            if (auto found = find_env_in_project_ancestors(*anchor_dir); found.has_value()) {
                return found;
            }
        }

        return std::nullopt;
    }

    // Loads environment variables from an explicit .env file.
    // Duplicate keys inside the file follow last-wins semantics; when overwrite is false,
    // pre-existing process environment variables take precedence over the entire file.
    // Thread-safety: mutates the process environment (setenv/_putenv_s) and must only be
    // called single-threaded during startup before worker threads access std::getenv.
    static bool load_env_file(const std::filesystem::path& filepath,
                              bool overwrite = false,
                              std::string* error_message = nullptr) {
        if (error_message != nullptr) {
            error_message->clear();
        }

        std::error_code ec;
        if (!std::filesystem::exists(filepath, ec)) {
            return false; // Missing .env is allowed; fall back to process environment.
        }
        if (ec || !std::filesystem::is_regular_file(filepath, ec)) {
            if (error_message != nullptr) {
                *error_message = "Environment file path is not a regular file.";
            }
            return false;
        }

        std::ifstream file(filepath, std::ios::in | std::ios::binary);
        if (!file.is_open()) {
            if (error_message != nullptr) {
                *error_message = "Failed to open environment file.";
            }
            return false;
        }

        std::string content((std::istreambuf_iterator<char>(file)),
                            std::istreambuf_iterator<char>());
        if (file.bad()) {
            if (error_message != nullptr) {
                *error_message = "Failed to read environment file.";
            }
            return false;
        }

        const auto parsed = parse_env_content(content);
        for (const auto& [key, value] : parsed) {
            if (!set_process_env(key, value, overwrite)) {
                if (error_message != nullptr) {
                    *error_message = "Failed to apply environment variable '" + key + "'.";
                }
                return false;
            }
        }

        return true;
    }

    // Discovers a .env file using resolve_env_file_path() and loads it if found.
    // Returns the loaded file path when a file was loaded, or std::nullopt otherwise.
    static std::optional<std::filesystem::path> load_default_env_file(
        bool overwrite = false,
        const std::optional<std::filesystem::path>& start_dir = std::nullopt,
        const std::optional<std::filesystem::path>& anchor_dir = std::nullopt,
        std::string* error_message = nullptr) {
        if (error_message != nullptr) {
            error_message->clear();
        }
        const auto resolved = resolve_env_file_path(start_dir, anchor_dir);
        if (!resolved.has_value()) {
            return std::nullopt;
        }
        if (!load_env_file(*resolved, overwrite, error_message)) {
            return std::nullopt;
        }
        return resolved;
    }

    // Convenience overload matching legacy zero-argument call sites using unified discovery.
    static bool load_env_file() {
        return load_default_env_file(false).has_value();
    }

    // Retrieves an environment variable or a default value if not set.
    [[nodiscard]] static std::string get_env(const std::string& key,
                                             const std::string& default_val = "") {
        const char* val = std::getenv(key.c_str());
        return val ? std::string(val) : default_val;
    }

    // Returns true if the value is empty, whitespace-only, or a known template placeholder.
    [[nodiscard]] static bool is_placeholder_value(std::string_view value) {
        const std::string_view trimmed = trim_view(value);
        if (trimmed.empty()) {
            return true;
        }

        std::string normalized(trimmed);
        std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

        return normalized == "your_binance_testnet_api_key_here" ||
               normalized == "your_binance_testnet_api_secret_here" ||
               normalized == "your_binance_testnet_secret_key_here" ||
               normalized == "your_binance_testnet_api_key" ||
               normalized == "your_binance_testnet_api_secret" ||
               normalized == "your_api_key" ||
               normalized == "your_secret_key";
    }

    // Loads and validates unified Binance Spot Testnet credentials from the environment.
    // Never includes credential values in error_message. Clears *error_message on success.
    [[nodiscard]] static std::optional<BinanceCredentials>
    load_binance_testnet_credentials(std::string* error_message = nullptr) {
        if (error_message != nullptr) {
            error_message->clear();
        }

        const std::string api_key = trim(get_env(kBinanceTestnetApiKeyEnv));
        const std::string api_secret = trim(get_env(kBinanceTestnetApiSecretEnv));

        const bool missing_key = is_placeholder_value(api_key);
        const bool missing_secret = is_placeholder_value(api_secret);

        if (!missing_key && !missing_secret) {
            return BinanceCredentials{api_key, api_secret};
        }

        if (error_message != nullptr) {
            std::string msg = "Missing or placeholder Binance Spot Testnet credentials:";
            if (missing_key) {
                msg += " ";
                msg += kBinanceTestnetApiKeyEnv;
            }
            if (missing_secret) {
                if (missing_key) {
                    msg += ",";
                }
                msg += " ";
                msg += kBinanceTestnetApiSecretEnv;
            }
            msg += ".";

            const std::string legacy_secret = trim(get_env(kLegacyBinanceTestnetSecretKeyEnv));
            if (missing_secret && !legacy_secret.empty()) {
                msg += " Legacy environment variable ";
                msg += kLegacyBinanceTestnetSecretKeyEnv;
                msg += " is set; rename it to ";
                msg += kBinanceTestnetApiSecretEnv;
                msg += ".";
            }

            *error_message = std::move(msg);
        }

        return std::nullopt;
    }

private:
    [[nodiscard]] static bool is_ascii_space(char ch) noexcept {
        return std::isspace(static_cast<unsigned char>(ch)) != 0;
    }

    [[nodiscard]] static std::string_view ltrim_view(std::string_view str) noexcept {
        while (!str.empty() && is_ascii_space(str.front())) {
            str.remove_prefix(1);
        }
        return str;
    }

    [[nodiscard]] static std::optional<std::string> parse_env_value(std::string_view raw_value) {
        if (raw_value.find('\0') != std::string_view::npos) {
            return std::nullopt;
        }
        if (raw_value.empty()) {
            return std::string();
        }

        if (raw_value.front() == '"') {
            std::string value;
            bool closed = false;
            std::size_t i = 1;
            for (; i < raw_value.size(); ++i) {
                const char ch = raw_value[i];
                if (ch == '\\' && i + 1 < raw_value.size()) {
                    const char next = raw_value[++i];
                    switch (next) {
                        case '"': value.push_back('"'); break;
                        case '\\': value.push_back('\\'); break;
                        case 'n': value.push_back('\n'); break;
                        case 'r': value.push_back('\r'); break;
                        case 't': value.push_back('\t'); break;
                        default:
                            value.push_back('\\');
                            value.push_back(next);
                            break;
                    }
                } else if (ch == '"') {
                    closed = true;
                    ++i;
                    break;
                } else {
                    value.push_back(ch);
                }
            }
            if (!closed) {
                return std::nullopt;
            }
            const std::string_view trailing = trim_view(raw_value.substr(i));
            if (!trailing.empty() && trailing.front() != '#') {
                return std::nullopt;
            }
            return value;
        }

        if (raw_value.front() == '\'') {
            const std::size_t close_pos = raw_value.find('\'', 1);
            if (close_pos == std::string_view::npos) {
                return std::nullopt;
            }
            const std::string_view trailing = trim_view(raw_value.substr(close_pos + 1));
            if (!trailing.empty() && trailing.front() != '#') {
                return std::nullopt;
            }
            return std::string(raw_value.substr(1, close_pos - 1));
        }

        std::string_view unquoted = raw_value;
        for (std::size_t i = 0; i < unquoted.size(); ++i) {
            if (unquoted[i] == '#' && (i == 0 || is_ascii_space(unquoted[i - 1]))) {
                unquoted = unquoted.substr(0, i);
                break;
            }
        }
        return std::string(trim_view(unquoted));
    }

    [[nodiscard]] static bool is_project_root(const std::filesystem::path& dir) noexcept {
        std::error_code ec;
        if (std::filesystem::exists(dir / ".git", ec)) {
            return true;
        }
        ec.clear();
        const bool has_cmake = std::filesystem::is_regular_file(dir / "CMakeLists.txt", ec);
        ec.clear();
        const bool has_env_example = std::filesystem::is_regular_file(dir / ".env.example", ec);
        return has_cmake && has_env_example;
    }

    [[nodiscard]] static std::optional<std::filesystem::path>
    find_env_in_project_ancestors(const std::filesystem::path& base_dir) {
        std::error_code ec;
        if (base_dir.empty() || !std::filesystem::is_directory(base_dir, ec)) {
            return std::nullopt;
        }

        std::filesystem::path dir = std::filesystem::weakly_canonical(base_dir, ec);
        if (ec) {
            dir = base_dir;
        }

        std::optional<std::filesystem::path> nearest_env;
        while (!dir.empty()) {
            ec.clear();
            const auto candidate = dir / ".env";
            if (!nearest_env.has_value() && std::filesystem::is_regular_file(candidate, ec)) {
                nearest_env = candidate;
            }
            if (is_project_root(dir)) {
                return nearest_env;
            }
            const auto parent = dir.parent_path();
            if (parent == dir) {
                break;
            }
            dir = parent;
        }

        return std::nullopt;
    }

    [[nodiscard]] static bool set_process_env(const std::string& key,
                                              const std::string& value,
                                              bool overwrite) noexcept {
#if defined(_WIN32)
        if (!overwrite && std::getenv(key.c_str()) != nullptr) {
            return true;
        }
        return _putenv_s(key.c_str(), value.c_str()) == 0;
#else
        return ::setenv(key.c_str(), value.c_str(), overwrite ? 1 : 0) == 0;
#endif
    }
};

} // namespace QuantXCore::utils
