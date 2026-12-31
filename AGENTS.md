# AGENTS.md

Project guidance for AI agents working on `secure-pq-chat` (post-quantum P2P terminal chat).

## Core Principles

1. **Keep changes minimal and auditable**
   - Favor small, direct, easy-to-read implementations over abstractions or frameworks.
   - Keep the codebase compact so an independent reviewer can audit every change quickly.
   - Avoid unnecessary files, helper layers, or speculative features.

2. **Do not add dependencies**
   - Do not add new C libraries or external build/runtime tools.
   - Use only the standard library, POSIX/VT100 primitives, and dependencies already present in the repository.
   - Exception: the optional desktop client (`make -C c gui`: `gui.c`, `gui.h`, `gui_font.h`) links raw `libxcb` and nothing else. Keep X code out of the terminal build, and keep all protocol/trust logic in the shared core (`tui.c`, `e2ee.c`); the GUI only renders `tc_client_ui` and feeds keys to `tc_ui_feed_tty`.

3. **Maintain security invariants**
   - Preserve mandatory TLS 1.3 hybrid post-quantum key exchange (`X25519MLKEM768`), pinned ephemeral host certificates (sole exception: opt-in `host --persistent` servers reuse one non-expiring pinned certificate from a `0600` `--state-file`), and E2EE PQ direct messages (`X25519 + ML-KEM-768` + `AES-256-GCM`).
   - Never weaken authentication, rate limiting, secret file permission checks, or memory zeroization (`OPENSSL_cleanse` / `sodium_memzero`).
   - Channel passwords must stay enforced by encryption (mixed into every message key), never only by a hidden channel ID, and must never be printed, saved, or kept in input history.
   - Always sanitize untrusted remote input (nicks, messages, errors) so peers cannot inject control characters or terminal escape sequences.
   - Keep C code completely warning-free under `-std=c17 -Wall -Wextra -Wconversion -Werror`.

4. **Keep the protocol stable**
   - The native C edition (`c/`) is the only implementation. Keep it consistent with [RELAY-V4.md](RELAY-V4.md) (`tc4.` invites, binary framing, P2P UDP hole punching, and PQ E2EE DMs).
   - Activate interactive terminal UI/color only on real TTYs so non-TTY/piped I/O remains plain text and script-compatible.

## Required Verification

Before committing changes, verify the C edition:

```sh
# C (macOS Homebrew paths; omit overrides if pkg-config/system libs are used)
make -C c OPENSSL_PREFIX="$(brew --prefix openssl@3)" SODIUM_PREFIX="$(brew --prefix libsodium)" JSONC_PREFIX="$(brew --prefix json-c)"
python3 c/test.py ./c/secure-pq-chat-c "$(brew --prefix openssl@3)/bin/openssl"

# Optional GUI must also stay warning-free when libxcb is available
make -C c gui OPENSSL_PREFIX="$(brew --prefix openssl@3)" SODIUM_PREFIX="$(brew --prefix libsodium)" JSONC_PREFIX="$(brew --prefix json-c)"

# Direct TCP mode (loopback, no relay)
python3 tests/tcp_direct.py ./c/secure-pq-chat-c

# Multi-peer relay matrix (loopback DERP v2 test relay)
make -C c derp-fixture OPENSSL_PREFIX="$(brew --prefix openssl@3)" SODIUM_PREFIX="$(brew --prefix libsodium)" JSONC_PREFIX="$(brew --prefix json-c)"
OPENSSL="$(brew --prefix openssl@3)/bin/openssl" python3 tests/relay_matrix.py ./c/derp-fixture ./c/secure-pq-chat-c ./c/secure-pq-chat-c
```
