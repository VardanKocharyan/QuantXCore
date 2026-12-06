"""Unit and property tests for check_balance.py credential handling and request signing."""

import io
import os
from pathlib import Path
import random
import re
import sys
import tempfile
import unittest
from unittest.mock import MagicMock, patch
import requests

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

import check_balance  # noqa: E402


class CheckBalanceTest(unittest.TestCase):
    def test_no_hardcoded_long_credentials_in_script(self) -> None:
        source = (REPO_ROOT / "check_balance.py").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"['\"][A-Za-z0-9]{48,}['\"]", source))

    def test_env_example_matches_canonical_env_names(self) -> None:
        env_example = (REPO_ROOT / ".env.example").read_text(encoding="utf-8")
        self.assertIn(f"{check_balance.BINANCE_TESTNET_API_KEY_ENV}=", env_example)
        self.assertIn(f"{check_balance.BINANCE_TESTNET_API_SECRET_ENV}=", env_example)
        self.assertNotIn(f"{check_balance.LEGACY_BINANCE_TESTNET_SECRET_KEY_ENV}=", env_example)

    def test_duplicate_keys_last_wins_and_process_env_precedence(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            env_file = Path(tmpdir) / ".env"
            env_file.write_text(
                "# comment\n"
                "BINANCE_TESTNET_API_KEY=first_file_key\n"
                "export BINANCE_TESTNET_API_KEY=\"second_file_key\"\n"
                "BINANCE_TESTNET_API_SECRET='first_secret'\n"
                "BINANCE_TESTNET_API_SECRET='second_secret=123'\n",
                encoding="utf-8",
            )

            env: dict[str, str] = {
                check_balance.BINANCE_TESTNET_API_KEY_ENV: "proc_key",
            }
            api_key, api_secret = check_balance.load_credentials(
                environ=env, env_path=env_file
            )
            self.assertEqual(api_key, "proc_key")
            self.assertEqual(api_secret, "second_secret=123")

            # overwrite=True replaces existing keys with the LAST occurrence in .env.
            self.assertTrue(
                check_balance.load_env_file(env_file, environ=env, overwrite=True)
            )
            self.assertEqual(env[check_balance.BINANCE_TESTNET_API_KEY_ENV], "second_file_key")
            self.assertEqual(env[check_balance.BINANCE_TESTNET_API_SECRET_ENV], "second_secret=123")

    def test_handles_utf8_bom_inline_comments_quoting_and_invalid_lines(self) -> None:
        content = (
            "\ufeffBINANCE_TESTNET_API_KEY=bom_key # trailing comment\r\n"
            "export\tBINANCE_TESTNET_API_SECRET=\"quoted # hash \\\"esc\\\" \\\\ slash\" # note\n"
            "SINGLE_QUOTED='single # literal \\\"raw\\\"' # trailing\n"
            "UNQUOTED_HASH=abc#123 # real comment\n"
            "EMPTY_QUOTED=\"\"\n"
            "EMPTY_COMMENT= # only comment\n"
            "export =should_ignore\n"
            "BAD KEY=should_ignore\n"
            "123BAD=should_ignore\n"
            "UNCLOSED_DOUBLE=\"unterminated\n"
            "UNCLOSED_SINGLE='unterminated\n"
            "TRAILING_JUNK=\"ok\" unexpected\n"
            "NUL_KEY=before\x00after\n"
        )
        parsed = check_balance.parse_env_content(content)
        self.assertEqual(parsed["BINANCE_TESTNET_API_KEY"], "bom_key")
        self.assertEqual(
            parsed["BINANCE_TESTNET_API_SECRET"], 'quoted # hash "esc" \\ slash'
        )
        self.assertEqual(parsed["SINGLE_QUOTED"], 'single # literal \\"raw\\"')
        self.assertEqual(parsed["UNQUOTED_HASH"], "abc#123")
        self.assertEqual(parsed["EMPTY_QUOTED"], "")
        self.assertEqual(parsed["EMPTY_COMMENT"], "")

        for bad_key in (
            "export",
            "BAD KEY",
            "123BAD",
            "UNCLOSED_DOUBLE",
            "UNCLOSED_SINGLE",
            "TRAILING_JUNK",
            "NUL_KEY",
        ):
            self.assertNotIn(bad_key, parsed)

        # BOM before a comment containing '=' must not produce a bogus key.
        parsed_bom_comment = check_balance.parse_env_content(
            "\ufeff# comment with = sign\nexport VALID_KEY=ok\n"
        )
        self.assertEqual(parsed_bom_comment, {"VALID_KEY": "ok"})

    def test_unified_env_discovery_and_file_error_handling(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            root = Path(tmpdir)
            project_root = root / "fake_repo"
            build_sub = project_root / "cmake-build-release" / "src"
            outside_dir = root / "outside"
            build_sub.mkdir(parents=True)
            outside_dir.mkdir(parents=True)

            (project_root / "CMakeLists.txt").write_text("project(Fake)\n", encoding="utf-8")
            (project_root / ".env.example").write_text(
                "BINANCE_TESTNET_API_KEY=your_api_key\n", encoding="utf-8"
            )
            root_env = project_root / ".env"
            root_env.write_text("QUANTXCORE_TEST_KEY=from_root\n", encoding="utf-8")

            # 1. Subdirectory inside repo walks up to repo root .env.
            found = check_balance.resolve_env_file_path(
                start_dir=build_sub, anchor_dir=None, environ={}
            )
            self.assertEqual(found.resolve(), root_env.resolve())

            # 2. Outside repo does not escape; falls back to anchor_dir's repo root.
            self.assertIsNone(
                check_balance.resolve_env_file_path(
                    start_dir=outside_dir, anchor_dir=None, environ={}
                )
            )
            found_anchor = check_balance.resolve_env_file_path(
                start_dir=outside_dir, anchor_dir=build_sub, environ={}
            )
            self.assertEqual(found_anchor.resolve(), root_env.resolve())

            # 3. CWD .env wins over repo root .env.
            sub_env = build_sub / ".env"
            sub_env.write_text("QUANTXCORE_TEST_KEY=from_cwd\n", encoding="utf-8")
            found_cwd = check_balance.resolve_env_file_path(
                start_dir=build_sub, anchor_dir=project_root, environ={}
            )
            self.assertEqual(found_cwd.resolve(), sub_env.resolve())

            # 4. QUANTXCORE_ENV_FILE override wins over all.
            override_env = root / "custom.env"
            override_env.write_text(
                "BINANCE_TESTNET_API_KEY=override_key\n"
                "BINANCE_TESTNET_API_SECRET=override_secret\n",
                encoding="utf-8",
            )
            found_override = check_balance.resolve_env_file_path(
                start_dir=build_sub,
                anchor_dir=project_root,
                environ={check_balance.QUANTXCORE_ENV_FILE_ENV: str(override_env)},
            )
            self.assertEqual(found_override, override_env)

            # Default environ=None path honors QUANTXCORE_ENV_FILE without touching repo .env.
            with patch.dict(
                os.environ,
                {check_balance.QUANTXCORE_ENV_FILE_ENV: str(override_env)},
                clear=True,
            ):
                api_key, api_secret = check_balance.load_credentials()
                self.assertEqual(api_key, "override_key")
                self.assertEqual(api_secret, "override_secret")

            # Missing file returns False cleanly.
            self.assertFalse(check_balance.load_env_file(root / "missing.env", environ={}))

            # Directory path raises sanitized RuntimeError.
            with self.assertRaises(RuntimeError):
                check_balance.load_env_file(outside_dir, environ={})

            # Non-UTF-8 file raises sanitized RuntimeError without leaking bytes.
            bad_utf8 = root / "bad_utf8.env"
            bad_utf8.write_bytes(b"\xff\xfeBINANCE_TESTNET_API_SECRET=secret_bytes")
            with self.assertRaises(RuntimeError) as ctx:
                check_balance.load_env_file(bad_utf8, environ={})
            self.assertNotIn("secret_bytes", str(ctx.exception))

    def test_rejects_missing_partial_and_placeholder_credentials_without_leaks(self) -> None:
        with self.assertRaises(RuntimeError) as ctx:
            check_balance.load_credentials(environ={})
        self.assertIn(check_balance.BINANCE_TESTNET_API_KEY_ENV, str(ctx.exception))
        self.assertIn(check_balance.BINANCE_TESTNET_API_SECRET_ENV, str(ctx.exception))

        # Only secret missing -> do not leak api_key.
        with self.assertRaises(RuntimeError) as ctx:
            check_balance.load_credentials(
                environ={check_balance.BINANCE_TESTNET_API_KEY_ENV: "synthetic_key_do_not_leak"}
            )
        self.assertNotIn(check_balance.BINANCE_TESTNET_API_KEY_ENV, str(ctx.exception))
        self.assertIn(check_balance.BINANCE_TESTNET_API_SECRET_ENV, str(ctx.exception))
        self.assertNotIn("synthetic_key_do_not_leak", str(ctx.exception))

        placeholder_env = {
            check_balance.BINANCE_TESTNET_API_KEY_ENV: "your_binance_testnet_api_key_here",
            check_balance.BINANCE_TESTNET_API_SECRET_ENV: "your_binance_testnet_api_secret_here",
        }
        with self.assertRaises(RuntimeError):
            check_balance.load_credentials(environ=placeholder_env)

    def test_legacy_secret_env_name_emits_migration_hint_without_value(self) -> None:
        env = {
            check_balance.BINANCE_TESTNET_API_KEY_ENV: "synthetic_key",
            check_balance.LEGACY_BINANCE_TESTNET_SECRET_KEY_ENV: "do_not_leak_secret",
        }
        with self.assertRaises(RuntimeError) as ctx:
            check_balance.load_credentials(environ=env)
        message = str(ctx.exception)
        self.assertIn(check_balance.LEGACY_BINANCE_TESTNET_SECRET_KEY_ENV, message)
        self.assertIn(check_balance.BINANCE_TESTNET_API_SECRET_ENV, message)
        self.assertNotIn("do_not_leak_secret", message)
        self.assertNotIn("synthetic_key", message)

    def test_build_account_request_and_fetch_balances(self) -> None:
        url, headers = check_balance.build_account_request(
            api_key="synthetic_key",
            api_secret="synthetic_secret",
            timestamp_ms=1700000000000,
        )
        expected_sig = check_balance.sign_query("timestamp=1700000000000", "synthetic_secret")
        self.assertEqual(
            url,
            f"https://testnet.binance.vision/api/v3/account?timestamp=1700000000000&signature={expected_sig}",
        )
        self.assertEqual(headers, {"X-MBX-APIKEY": "synthetic_key"})

        mock_response = MagicMock()
        mock_response.status_code = 200
        mock_response.json.return_value = {
            "balances": [
                {"asset": "BTC", "free": "0.5", "locked": "0.0"},
                {"asset": "ETH", "free": "0.0", "locked": "0.0"},
                {"asset": "USDT", "free": "0.0", "locked": "250.25"},
            ]
        }
        mock_session = MagicMock()
        mock_session.get.return_value = mock_response

        balances = check_balance.fetch_balances(
            api_key="synthetic_key",
            api_secret="synthetic_secret",
            session=mock_session,
        )
        self.assertEqual(balances, [("BTC", 0.5, 0.0), ("USDT", 0.0, 250.25)])
        self.assertEqual(
            mock_session.get.call_args.kwargs["timeout"],
            check_balance.REQUEST_TIMEOUT_SECONDS,
        )

    def test_fetch_balances_error_paths_are_sanitized(self) -> None:
        # Non-200 HTTP status must not echo raw body or credentials.
        mock_resp = MagicMock()
        mock_resp.status_code = 401
        mock_resp.text = "sensitive_body_payload"
        mock_session = MagicMock()
        mock_session.get.return_value = mock_resp
        with self.assertRaises(RuntimeError) as ctx:
            check_balance.fetch_balances("synthetic_key", "synthetic_secret", session=mock_session)
        self.assertIn("HTTP 401", str(ctx.exception))
        self.assertNotIn("sensitive_body_payload", str(ctx.exception))
        self.assertNotIn("synthetic_secret", str(ctx.exception))

        # Invalid JSON.
        mock_resp.status_code = 200
        mock_resp.json.side_effect = ValueError("bad json")
        with self.assertRaises(RuntimeError) as ctx:
            check_balance.fetch_balances("synthetic_key", "synthetic_secret", session=mock_session)
        self.assertIn("invalid JSON", str(ctx.exception))

        # Unexpected payloads: non-dict, missing balances, malformed item, non-numeric, NaN.
        for bad_payload in (
            [],
            {},
            {"balances": "not-a-list"},
            {"balances": ["not-a-dict"]},
            {"balances": [{"asset": "BTC", "free": "1.0"}]},
            {"balances": [{"asset": "BTC", "free": "abc", "locked": "0.0"}]},
            {"balances": [{"asset": "BTC", "free": "NaN", "locked": "0.0"}]},
            {"balances": [{"asset": "", "free": "1.0", "locked": "0.0"}]},
        ):
            mock_resp.json.side_effect = None
            mock_resp.json.return_value = bad_payload
            with self.assertRaises(RuntimeError):
                check_balance.fetch_balances(
                    "synthetic_key", "synthetic_secret", session=mock_session
                )

    def test_main_handles_errors_without_leaking_credentials(self) -> None:
        secret = "synthetic_main_secret_value"
        key = "synthetic_main_key_value"
        sig = check_balance.sign_query("timestamp=1700000000000", secret)
        err_url = f"https://testnet.binance.vision/api/v3/account?timestamp=1700000000000&signature={sig}"

        stderr_buf = io.StringIO()
        with (
            patch.object(check_balance, "load_credentials", return_value=(key, secret)),
            patch.object(
                check_balance,
                "fetch_balances",
                side_effect=requests.ConnectionError(f"failed url={err_url}"),
            ),
            patch("sys.stderr", stderr_buf),
        ):
            rc = check_balance.main()
        self.assertEqual(rc, 1)
        stderr_out = stderr_buf.getvalue()
        self.assertIn("ConnectionError", stderr_out)
        self.assertNotIn(secret, stderr_out)
        self.assertNotIn(key, stderr_out)
        self.assertNotIn(sig, stderr_out)

        stdout_buf = io.StringIO()
        with (
            patch.object(check_balance, "load_credentials", return_value=(key, secret)),
            patch.object(
                check_balance, "fetch_balances", return_value=[("USDT", 100.0, 0.0)]
            ),
            patch("sys.stdout", stdout_buf),
        ):
            rc = check_balance.main()
        self.assertEqual(rc, 0)
        self.assertIn("USDT", stdout_buf.getvalue())

    def test_property_env_parser_roundtrip_bom_invariance_and_last_wins(self) -> None:
        rng = random.Random(20261206)
        keys = ["KEY_ALPHA", "KEY_BETA", "KEY_GAMMA", "KEY_DELTA", "_UNDERSCORE_1"]
        val_chars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_=+-/:#"

        def gen_value(allow_spaces: bool) -> str:
            alphabet = val_chars + (" " if allow_spaces else "")
            return "".join(rng.choice(alphabet) for _ in range(rng.randint(0, 18)))

        for _ in range(150):
            expected: dict[str, str] = {}
            lines: list[str] = []
            for _ in range(rng.randint(1, 12)):
                key = rng.choice(keys)
                prefix = "export " if rng.randint(0, 1) else ""
                nl = "\r\n" if rng.randint(0, 1) else "\n"
                style = rng.randint(0, 2)
                if style == 0:
                    val = gen_value(allow_spaces=True)
                    expected[key] = val
                    comment = " # note" if rng.randint(0, 1) else ""
                    lines.append(f"{prefix}{key}='{val}'{comment}{nl}")
                elif style == 1:
                    val = gen_value(allow_spaces=True) + ('"\\' if rng.randint(0, 1) else "")
                    escaped = val.replace("\\", "\\\\").replace('"', '\\"')
                    expected[key] = val
                    comment = " # note" if rng.randint(0, 1) else ""
                    lines.append(f'{prefix}{key}="{escaped}"{comment}{nl}')
                else:
                    val = gen_value(allow_spaces=False)
                    if val.startswith("#"):
                        val = "X" + val[1:]
                    expected[key] = val
                    comment = "  # inline" if rng.randint(0, 1) else ""
                    lines.append(f"{prefix}{key}={val}{comment}{nl}")

            doc = "".join(lines)
            parsed = check_balance.parse_env_content(doc)
            self.assertEqual(parsed, expected)
            self.assertEqual(check_balance.parse_env_content("\ufeff" + doc), parsed)


if __name__ == "__main__":
    unittest.main()
