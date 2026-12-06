"""Check non-zero Binance Spot Testnet balances using environment credentials."""

from collections.abc import Mapping, MutableMapping
import hashlib
import hmac
import math
import os
from pathlib import Path
import re
import sys
import time
import requests

BINANCE_TESTNET_API_KEY_ENV = "BINANCE_TESTNET_API_KEY"
BINANCE_TESTNET_API_SECRET_ENV = "BINANCE_TESTNET_API_SECRET"
LEGACY_BINANCE_TESTNET_SECRET_KEY_ENV = "BINANCE_TESTNET_SECRET_KEY"
QUANTXCORE_ENV_FILE_ENV = "QUANTXCORE_ENV_FILE"

BASE_URL = "https://testnet.binance.vision"
REQUEST_TIMEOUT_SECONDS = 10

_ASCII_WHITESPACE = " \t\r\n\v\f"
_ENV_KEY_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")

_PLACEHOLDER_VALUES = frozenset({
    "your_binance_testnet_api_key_here",
    "your_binance_testnet_api_secret_here",
    "your_binance_testnet_secret_key_here",
    "your_binance_testnet_api_key",
    "your_binance_testnet_api_secret",
    "your_api_key",
    "your_secret_key",
})


def is_valid_env_key(key: str) -> bool:
    """Return True if key is a valid POSIX/dotenv variable identifier."""
    return bool(_ENV_KEY_RE.fullmatch(key))


def _parse_env_value(raw_value: str) -> str | None:
    """Parse a single .env value supporting quotes, escapes, and inline comments."""
    if "\x00" in raw_value:
        return None
    if not raw_value:
        return ""

    if raw_value[0] == '"':
        chars: list[str] = []
        closed = False
        i = 1
        while i < len(raw_value):
            ch = raw_value[i]
            if ch == "\\" and i + 1 < len(raw_value):
                i += 1
                nxt = raw_value[i]
                if nxt == '"':
                    chars.append('"')
                elif nxt == "\\":
                    chars.append("\\")
                elif nxt == "n":
                    chars.append("\n")
                elif nxt == "r":
                    chars.append("\r")
                elif nxt == "t":
                    chars.append("\t")
                else:
                    chars.append("\\")
                    chars.append(nxt)
            elif ch == '"':
                closed = True
                i += 1
                break
            else:
                chars.append(ch)
            i += 1
        if not closed:
            return None
        trailing = raw_value[i:].strip(_ASCII_WHITESPACE)
        if trailing and not trailing.startswith("#"):
            return None
        return "".join(chars)

    if raw_value[0] == "'":
        close_pos = raw_value.find("'", 1)
        if close_pos == -1:
            return None
        trailing = raw_value[close_pos + 1 :].strip(_ASCII_WHITESPACE)
        if trailing and not trailing.startswith("#"):
            return None
        return raw_value[1:close_pos]

    unquoted = raw_value
    for i, ch in enumerate(unquoted):
        if ch == "#" and (i == 0 or unquoted[i - 1] in _ASCII_WHITESPACE):
            unquoted = unquoted[:i]
            break
    return unquoted.strip(_ASCII_WHITESPACE)


def parse_env_content(content: str) -> dict[str, str]:
    """Parse .env text with last-wins intra-file precedence, BOM, quotes, and comments."""
    parsed: dict[str, str] = {}
    if content.startswith("\ufeff"):
        content = content[1:]

    for raw_line in content.split("\n"):
        if raw_line.endswith("\r"):
            raw_line = raw_line[:-1]

        ltrimmed = raw_line.lstrip(_ASCII_WHITESPACE)
        if not ltrimmed or ltrimmed.startswith("#") or "=" not in ltrimmed:
            continue

        raw_key, raw_value = ltrimmed.split("=", 1)
        if len(raw_key) > 6 and raw_key.startswith("export") and raw_key[6] in _ASCII_WHITESPACE:
            key = raw_key[6:].strip(_ASCII_WHITESPACE)
        else:
            key = raw_key.strip(_ASCII_WHITESPACE)

        if not is_valid_env_key(key):
            continue

        parsed_value = _parse_env_value(raw_value.lstrip(_ASCII_WHITESPACE))
        if parsed_value is None:
            continue

        parsed[key] = parsed_value

    return parsed


def _is_project_root(directory: Path) -> bool:
    """Return True if directory looks like the QuantXCore repository root."""
    if (directory / ".git").exists():
        return True
    return (directory / "CMakeLists.txt").is_file() and (directory / ".env.example").is_file()


def _find_env_in_project_ancestors(base_dir: Path) -> Path | None:
    """Walk upward from base_dir to a project root, returning the nearest .env inside it."""
    if not base_dir.is_dir():
        return None

    try:
        current = base_dir.resolve()
    except OSError:
        current = base_dir

    nearest_env: Path | None = None
    while True:
        candidate = current / ".env"
        if nearest_env is None and candidate.is_file():
            nearest_env = candidate
        if _is_project_root(current):
            return nearest_env
        parent = current.parent
        if parent == current:
            break
        current = parent

    return None


def resolve_env_file_path(
    start_dir: Path | None = None,
    anchor_dir: Path | None = None,
    environ: Mapping[str, str] | None = None,
) -> Path | None:
    """Resolve the .env path using the unified discovery order shared with C++ ConfigLoader."""
    env = os.environ if environ is None else environ
    override = env.get(QUANTXCORE_ENV_FILE_ENV, "").strip(_ASCII_WHITESPACE)
    if override:
        return Path(override)

    cwd = Path.cwd() if start_dir is None else start_dir
    cwd_env = cwd / ".env"
    if cwd_env.is_file():
        return cwd_env
    found = _find_env_in_project_ancestors(cwd)
    if found is not None:
        return found

    if anchor_dir is not None:
        anchor_env = anchor_dir / ".env"
        if anchor_env.is_file():
            return anchor_env
        found = _find_env_in_project_ancestors(anchor_dir)
        if found is not None:
            return found

    return None


def load_env_file(
    env_path: Path,
    environ: MutableMapping[str, str] | None = None,
    overwrite: bool = False,
) -> bool:
    """Load KEY=VALUE pairs from a .env file.

    Duplicate keys within the file follow last-wins semantics; when overwrite is False,
    pre-existing environment variables take precedence over the entire file.
    """
    if not env_path.exists():
        return False
    if not env_path.is_file():
        raise RuntimeError("Environment file path is not a regular file.")

    try:
        with env_path.open("r", encoding="utf-8") as handle:
            content = handle.read()
    except (OSError, UnicodeDecodeError) as exc:
        raise RuntimeError(
            f"Failed to read environment file '{env_path.name}': {type(exc).__name__}."
        ) from None

    parsed = parse_env_content(content)
    target_env = os.environ if environ is None else environ
    for key, value in parsed.items():
        if overwrite or key not in target_env:
            target_env[key] = value
    return True


def is_placeholder_value(value: str) -> bool:
    """Return True if a credential value is empty or a template placeholder."""
    normalized = value.strip(_ASCII_WHITESPACE).lower()
    return not normalized or normalized in _PLACEHOLDER_VALUES


def load_credentials(
    environ: MutableMapping[str, str] | None = None,
    env_path: Path | None = None,
) -> tuple[str, str]:
    """Resolve and validate Binance Spot Testnet credentials from environment variables."""
    if environ is None:
        resolved_env_path = (
            env_path
            if env_path is not None
            else resolve_env_file_path(
                start_dir=Path.cwd(),
                anchor_dir=Path(__file__).resolve().parent,
                environ=os.environ,
            )
        )
        if resolved_env_path is not None:
            load_env_file(resolved_env_path, environ=os.environ, overwrite=False)
        env: Mapping[str, str] = os.environ
    else:
        if env_path is not None:
            load_env_file(env_path, environ=environ, overwrite=False)
        else:
            override = environ.get(QUANTXCORE_ENV_FILE_ENV, "").strip(_ASCII_WHITESPACE)
            if override:
                load_env_file(Path(override), environ=environ, overwrite=False)
        env = environ

    api_key = env.get(BINANCE_TESTNET_API_KEY_ENV, "").strip(_ASCII_WHITESPACE)
    api_secret = env.get(BINANCE_TESTNET_API_SECRET_ENV, "").strip(_ASCII_WHITESPACE)

    missing: list[str] = []
    if is_placeholder_value(api_key):
        missing.append(BINANCE_TESTNET_API_KEY_ENV)
    if is_placeholder_value(api_secret):
        missing.append(BINANCE_TESTNET_API_SECRET_ENV)

    if missing:
        message = (
            "Missing or placeholder Binance Spot Testnet credentials: "
            + ", ".join(missing)
            + "."
        )
        if (
            BINANCE_TESTNET_API_SECRET_ENV in missing
            and env.get(LEGACY_BINANCE_TESTNET_SECRET_KEY_ENV, "").strip(_ASCII_WHITESPACE)
        ):
            message += (
                f" Legacy environment variable {LEGACY_BINANCE_TESTNET_SECRET_KEY_ENV} "
                f"is set; rename it to {BINANCE_TESTNET_API_SECRET_ENV}."
            )
        raise RuntimeError(message)

    return api_key, api_secret


def sign_query(query_string: str, api_secret: str) -> str:
    """Compute the HMAC-SHA256 hex digest required by signed Binance REST endpoints."""
    return hmac.new(
        api_secret.encode("utf-8"),
        query_string.encode("utf-8"),
        hashlib.sha256,
    ).hexdigest()


def build_account_request(
    api_key: str,
    api_secret: str,
    base_url: str = BASE_URL,
    timestamp_ms: int | None = None,
) -> tuple[str, dict[str, str]]:
    """Build the signed Spot Testnet /api/v3/account request URL and headers."""
    ts = int(time.time() * 1000) if timestamp_ms is None else int(timestamp_ms)
    query_string = f"timestamp={ts}"
    signature = sign_query(query_string, api_secret)
    url = f"{base_url.rstrip('/')}/api/v3/account?{query_string}&signature={signature}"
    headers = {"X-MBX-APIKEY": api_key}
    return url, headers


def fetch_balances(
    api_key: str,
    api_secret: str,
    base_url: str = BASE_URL,
    timeout: int = REQUEST_TIMEOUT_SECONDS,
    session: requests.Session | None = None,
) -> list[tuple[str, float, float]]:
    """Fetch non-zero Spot Testnet asset balances as (asset, free, locked) tuples."""
    url, headers = build_account_request(api_key, api_secret, base_url=base_url)
    requester = requests if session is None else session
    response = requester.get(url, headers=headers, timeout=timeout)

    if response.status_code != 200:
        raise RuntimeError(
            f"Binance Spot Testnet returned HTTP {response.status_code}."
        )

    try:
        data = response.json()
    except (ValueError, requests.exceptions.JSONDecodeError):
        raise RuntimeError("Binance Spot Testnet returned invalid JSON.") from None

    if not isinstance(data, dict) or not isinstance(data.get("balances"), list):
        raise RuntimeError("Binance Spot Testnet returned an unexpected account payload.")

    non_zero: list[tuple[str, float, float]] = []
    for asset in data["balances"]:
        if not isinstance(asset, dict):
            raise RuntimeError("Binance Spot Testnet returned a malformed balance entry.")
        try:
            asset_name = asset["asset"]
            if not isinstance(asset_name, str) or not asset_name:
                raise ValueError("invalid asset name")
            free = float(asset["free"])
            locked = float(asset["locked"])
        except (KeyError, TypeError, ValueError):
            raise RuntimeError("Binance Spot Testnet returned a malformed balance entry.") from None

        if not (math.isfinite(free) and math.isfinite(locked)):
            raise RuntimeError("Binance Spot Testnet returned a non-finite balance value.")
        if free > 0 or locked > 0:
            non_zero.append((asset_name, free, locked))
    return non_zero


def main() -> int:
    """CLI entry point."""
    try:
        api_key, api_secret = load_credentials()
        balances = fetch_balances(api_key, api_secret)
    except RuntimeError as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    except requests.RequestException as exc:
        print(
            f"Error: Failed to reach Binance Spot Testnet ({type(exc).__name__}).",
            file=sys.stderr,
        )
        return 1

    print("\n=== BINANCE TESTNET BALANCES ===")
    for asset_name, free, locked in balances:
        print(f"Asset: {asset_name:<6} | Free: {free:<12} | Locked: {locked}")
    print("================================\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
