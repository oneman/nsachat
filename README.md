# secure-pq-chat (Tailcat v4)

Minimal, auditable **post-quantum peer-to-peer terminal chat** implemented in standalone **native C17**. No accounts, no central control plane, no disk history, and no open firewall ports.

Originally forked from [tailscale/tailcat](https://github.com/tailscale/tailcat), `secure-pq-chat` v4 strips out legacy transports and host history in favor of a compact, blind-router architecture with **double-layer post-quantum encryption** for both **multi-party channels** and **direct messages**.

## Highlights

- **Blind Headless Host**: The room host enforces join passwords and routes opaque `peer_id` / `chan_id` frames without ever seeing user nicknames, channel names, channel message plaintext, or DM content. Neither host nor clients ever write chat history to disk.
- **Double-Layer Post-Quantum Confidentiality**:
  - **Outer transport**: Mandatory TLS 1.3 (`X25519MLKEM768`) with pinned ephemeral Ed25519 host leaf certificates (`tc4.` invites).
  - **Inner E2EE**: Signed `X25519 + ML-KEM-768` pairwise channels and ratcheted **AES-256-GCM** Sender Keys for open IRC-style multi-party channels (`/join #chan`) and direct messages (`/dm`), with fixed-bucket padding and automatic Sender Key rotation on member leave.
- **Zero-File Room-Key Mode & 32-Peer Scaling**: Up to **32 concurrent peers** can join a room with **zero files passed around** and **zero manual `/verify` commands** for channels (including late joiners). Peer 1 generates a local 32-byte room key (`tc4.<invite>#<room_key>`, reprinted anytime with `/invite`), keeping the host 100% blind to both the room key and keyed channel IDs while automatically authenticating group peers as `[ROOM MEMBER]` via fail-closed HMAC-SHA256 proofs.
- **Hard Peer-Key Authentication Gate & Strict DM Gate**:
  - `[UNVERIFIED]` peers **never** receive nicknames, channel Sender Keys, or DM content.
  - `[ROOM MEMBER]` peers automatically unlock multi-party channels (`#general`, `/join #ch`), while **`/dm` stays strictly blocked** until upgraded to `[VERIFIED]` via out-of-band `/verify <#id|nick> <XXXX-XXXX-XXXX-XXXX>` or `--trusted-peers`.
- **Automatic Reconnection & Saved Sessions (`0600`, No Password on Disk)**: Both host and clients automatically reconnect across network/DERP outages with exponential backoff (clients keep their TUI, open channels, and rotate Sender Keys on reconnect; hosts keep the exact same `tc4.` invite). Interactive startups offer rejoining/resuming the last non-expired saved session (`~/.config/secure-pq-chat/`, `0600`, never saving the room password; override with `--session-file` / `--state-file` or disable with `--no-save`).
- **Separate DM Consent**: Explicit `/dm <nick>` + `/accept` or `/decline` consent is required before any DM text is exchanged, strictly separate from peer verification.
- **Direct-by-Default P2P with Encrypted Relay Fallback**: Bootstraps over verified HTTPS DERP relays and upgrades automatically to direct dual-stack IPv4/IPv6 UDP via STUN (so DERP sees zero chat traffic once direct UDP is active). P2P candidates travel inside inner PQ-TLS, UDP probes use per-peer TLS 1.3 exporter keys, local LAN interfaces are not scraped by default, and raw peer IPs are never printed.
- **Minimal PII**: `--nick` is required (or prompted interactively on a TTY) with **no OS username lookup**.
- **Native C17**: A single standalone C implementation of the v4 protocol ([RELAY-V4.md](RELAY-V4.md)).

## Quick Start

### Build

Native C17 (OpenSSL 3.5+, libsodium, json-c, libcurl — see [c/README.md](c/README.md)):

```sh
# Linux / pkg-config
make -C c

# macOS (Homebrew)
make -C c \
  OPENSSL_PREFIX="$(brew --prefix openssl@3)" \
  SODIUM_PREFIX="$(brew --prefix libsodium)" \
  JSONC_PREFIX="$(brew --prefix json-c)"
```

### Host a Room (Headless Blind Router)

```sh
./c/secure-pq-chat-c host
```

Enter a room join password (at least 16 bytes, hidden prompt) and share the printed `tc4.` invite and password out-of-band.

### Join a Room

(Or use the optional desktop GUI: see [Desktop GUI](#desktop-gui-optional-x11).)

```sh
./c/secure-pq-chat-c join --nick alice
```

*(Optional preverified identities: run `keygen-id alice.id`, share the printed 64-char hex Ed25519 public key out-of-band, and pass `--identity-file alice.id --trusted-peers peers.txt` with `0600` permissions.)*

## Desktop GUI (optional, X11)

An mIRC-style desktop client lives in the same source tree. It is drawn with raw **libxcb** and an embedded **8x12 pixel font** for ASCII (with the public-domain misc-fixed glyphs as the fallback for other characters), and it reuses the exact same protocol, trust gates and command parser as the terminal client (it only renders the in-memory UI state and feeds keys into the same line editor).

```sh
make -C c gui            # needs libxcb (Debian/Ubuntu: libxcb1-dev); builds c/secure-pq-chat-gui
./c/secure-pq-chat-gui   # prompts for nick, invite, room key and password inside the window
./c/secure-pq-chat-gui gui --nick alice --invite-file invite.txt --scale 2   # any `join` option works
```

```text
+ File Room Peer View Help ------------------------------- alice  P2P E2EE-PQ +
| #general  | #general [3 here] E2EE sender keys, room-key mode | alice       |
| #ops      | [12:00] <bob> hi                                  | + bob [PQ]  |
| @bob [PQ] | [12:01] * peer #a1b2 connected [UNVERIFIED] ...   | ? #a1b2     |
| [input line: text, /commands, pasted invites and SAS codes]                 |
```

- **Left**: open tabs (channels and `@dm`s; red = unread). Click to switch.
- **Right**: peers with trust markers (`+` verified, `%` room member, `?` unverified). Double-click a peer to `/dm` it, `/accept` its DM request, or (if unverified) show its SAS and pre-fill `/verify`. Right-click for Show SAS / Verify / DM / Accept / Decline.
- **Menus**: File (show / copy invite, quit), Room (join, part, close tab, list channels / peers), Peer, View (tabs, zoom, notify mode), Help.
- **Input line**: every in-chat command below works unchanged. Paste with Ctrl+V or middle-click; drag over chat text to copy it; PgUp/PgDn or the wheel scroll; Ctrl+=/Ctrl+- zoom; Ctrl+Q quits (Ctrl+C copies instead of quitting).
- Notifications ring the bell, set the window urgency hint and show `(N) secure-pq-chat` in the title; never nicks or plaintext. Setup messages printed to stderr are mirrored into the status pane. The `host` router and `keygen-id` remain command-line only.

## In-Chat Commands & Shortcuts

| Command / Key | Action |
| --- | --- |
| `<text>` | Send an E2EE message to the active tab (`#channel` or consented `@dm`, max 1024 bytes) |
| `/users` or `/who` | List room peers with `[VERIFIED]`, `[ROOM MEMBER \| SAS ...]`, or `[UNVERIFIED]` status |
| `/sas <nick\|#id>` | Show a peer's trust status and 64-bit transcript-bound SAS code |
| `/invite` | Reprint the copy-pasteable `tc4.<invite>#<room_key>` shareable invite (for late joiners) |
| `/verify <#id\|nick> <SAS>` | Verify an `[UNVERIFIED]` peer or upgrade a `[ROOM MEMBER]` to `[VERIFIED]` (unlocks `/dm`) |
| `/join <#chan>` | Join or create an open IRC-style E2EE channel inside the room |
| `/part [#chan]` | Leave a channel (rotates Sender Keys for remaining verified members) |
| `/channels` | List currently joined channels |
| `/dm <nick>` | Send an encrypted DM consent request to a verified peer |
| `/accept [nick]` | Consent to an incoming DM request from a verified peer |
| `/decline [nick]` | Decline an incoming DM request |
| `/close` | Close the current DM tab and wipe its in-memory history on both peers (or part the current channel tab) |
| `/switch <#chan\|nick>` | Switch to an open tab (`/general` or `/g` jumps to `#general`) |
| `Tab` / `Ctrl-N` / `Ctrl-P` | Cycle open tabs |
| `Ctrl-C` | Disconnect and exit |

## CLI Options

### `host`

```text
--require-password       Optional: require a room join password in addition to the tc4. invite
--password-file <path>   Optional 0600 file containing the room join password (enables password)
--region <id>            Relay region ID from the trusted relay map (default: 301)
--state-file <path>      Optional 0600 single-file override (default: multi-session ~/.config/secure-pq-chat/host-sessions/)
--no-save                Disable loading/saving host state files
--relay-map <url>        Custom HTTPS relay map URL
--relay-ca-file <path>   Optional CA PEM bundle for a private relay/map
--relay-only             Disable direct UDP P2P and stay on encrypted DERP relay
--p2p-lan                Opt-in: advertise local LAN interface IPs for P2P punching
```

### `join`

```text
--nick <name>            Display nickname (required; never derived from OS username)
--invite-file <path>     Private (0600) file containing tc4.<invite> or tc4.<invite>#<room_key>
--password-file <path>   Optional 0600 password file (only used/prompted if the host enabled a password)
--session-file <path>    Optional 0600 single-file override (default: multi-session ~/.config/secure-pq-chat/sessions/)
--no-save                Disable loading/saving client session files
--identity-file <path>   Optional 0600 Ed25519 seed file (default: ephemeral in memory)
--trusted-peers <path>   Optional 0600 file of preverified Ed25519 public keys (hex)
--relay-map <url>        Custom HTTPS relay map URL (must match host)
--relay-ca-file <path>   Optional CA PEM bundle for a private relay/map
--relay-only             Disable direct UDP P2P and stay on encrypted DERP relay
--p2p-lan                Opt-in: advertise local LAN interface IPs for P2P punching
```

### `keygen-id <path>`

Creates a `0600` 32-byte Ed25519 seed file at `<path>` (refuses to overwrite) and prints the corresponding 64-hex-character public key to stdout.

## Testing & Verification

```sh
# Native C17 strict build & fail-closed checks
make -C c OPENSSL_PREFIX="$(brew --prefix openssl@3)" SODIUM_PREFIX="$(brew --prefix libsodium)" JSONC_PREFIX="$(brew --prefix json-c)"
python3 c/test.py ./c/secure-pq-chat-c "$(brew --prefix openssl@3)/bin/openssl"

# Multi-peer relay matrix against a loopback DERP v2 test relay
make -C c derp-fixture OPENSSL_PREFIX="$(brew --prefix openssl@3)" SODIUM_PREFIX="$(brew --prefix libsodium)" JSONC_PREFIX="$(brew --prefix json-c)"
OPENSSL="$(brew --prefix openssl@3)/bin/openssl" python3 tests/relay_matrix.py ./c/derp-fixture ./c/secure-pq-chat-c ./c/secure-pq-chat-c
```

## Protocol & Trust Model

See [RELAY-V4.md](RELAY-V4.md) for the complete v4 wire specification, cryptographic key schedule, hard peer-verification gate, and trust boundaries.

## License

Licensed under the [MIT License](LICENSE). Portions derived from `tailscale/tailcat` remain subject to their original BSD 3-Clause License; see [NOTICE](NOTICE).
