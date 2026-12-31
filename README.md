# secure-pq-chat (Tailcat v4)

Minimal, auditable **post-quantum peer-to-peer terminal chat** implemented in standalone **native C17**. No accounts, no central control plane, no disk history, and no open firewall ports (or, if you prefer, [plain TCP with no relay at all](#direct-tcp-server-no-relay)).

Originally forked from [tailscale/tailcat](https://github.com/tailscale/tailcat), `secure-pq-chat` v4 strips out legacy transports and host history in favor of a compact, blind-router architecture with **double-layer post-quantum encryption** for both **multi-party channels** and **direct messages**.

## Highlights

- **Blind Headless Host**: The host enforces the server password and routes opaque `peer_id` / `chan_id` frames without ever seeing user nicknames, channel names, channel message plaintext, or DM content. Neither host nor clients ever write chat history to disk.
- **Double-Layer Post-Quantum Confidentiality**:
  - **Outer transport**: Mandatory TLS 1.3 (`X25519MLKEM768`) with pinned Ed25519 host leaf certificates (`tc4.` invites; ephemeral by default).
  - **Inner E2EE**: Signed `X25519 + ML-KEM-768` pairwise channels and ratcheted **AES-256-GCM** Sender Keys for open IRC-style multi-party channels (`/join #chan`) and direct messages (`/dm`), with fixed-bucket padding and automatic Sender Key rotation on member leave.
- **Zero-File Server-Key Mode & 32-Peer Scaling**: Up to **32 concurrent peers** can join a server with **zero files passed around** and **zero manual `/verify` commands** for channels (including late joiners). Peer 1 generates a local 32-byte server key (`tc4.<invite>#<server_key>`, reprinted anytime with `/invite`), keeping the host 100% blind to both the server key and keyed channel IDs while automatically authenticating group peers as `[SERVER MEMBER]` via fail-closed HMAC-SHA256 proofs.
- **Hard Peer-Key Authentication Gate & Strict DM Gate**:
  - `[UNVERIFIED]` peers **never** receive nicknames, channel Sender Keys, or DM content.
  - `[SERVER MEMBER]` peers automatically unlock multi-party channels (`#general`, `/join #ch`), while **`/dm` stays strictly blocked** until upgraded to `[VERIFIED]` via out-of-band `/verify <#id|nick> <XXXX-XXXX-XXXX-XXXX>` or `--trusted-peers`.
- **Automatic Reconnection & Saved Sessions (`0600`, No Password on Disk)**: Both host and clients automatically reconnect across network/DERP outages with exponential backoff (clients keep their TUI, open channels, and rotate Sender Keys on reconnect; hosts keep the exact same `tc4.` invite). Interactive startups offer rejoining/resuming the last non-expired saved session (`~/.config/secure-pq-chat/`, `0600`, never saving the server password; override with `--session-file` / `--state-file` or disable with `--no-save`).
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

### Host a Server (Headless Blind Router)

```sh
./c/secure-pq-chat-c host
```

Enter a server password (at least 16 bytes, hidden prompt) and share the printed `tc4.` invite and password out-of-band.

### Join a Server

(Or use the optional desktop GUI: see [Desktop GUI](#desktop-gui-optional-x11).)

```sh
./c/secure-pq-chat-c join --nick alice
```

*(Optional preverified identities: run `keygen-id alice.id`, share the printed 64-char hex Ed25519 public key out-of-band, and pass `--identity-file alice.id --trusted-peers peers.txt` with `0600` permissions.)*

### Persistent Server (Reusable Invite)

Invites expire after 7 days by default. For an always-on peer such as an AI agent, opt in to a server whose invite never expires:

```sh
./secure-pq-chat host --persistent \
  --state-file ~/.config/secure-pq-chat/agent-host.state \
  --password-file ~/.config/secure-pq-chat/server.pass
```

Use a dedicated private directory for the state file, because its parent directory is set to `0700`. Run the same command on every start: it prints the same `tc4.` invite, even after a reboot or network change. Clients need a build that supports persistent invites; older builds reject them.

- **Keep the server key fixed**: give every client the same full `tc4.<invite>#<server_key>` in a `0600` `--invite-file`, or let it resume from `--session-file`. Add `--identity-file` and `--trusted-peers` on both sides to stay `[VERIFIED]` (and keep `/dm` available) across restarts.
- **Start in your own channel**: pass `--channel agent` to `join` on both sides to open `#agent` on every start. Anyone on the server can join an open channel; add a [channel password](#channel-passwords) to keep it private.
- **Run under a supervisor** (launchd, systemd): `host` must be running for anyone to connect, and both `host` and `join` exit if their *first* connection fails.
- **Protect the secrets**: a leaked invite (plus the password, if set) admits anyone until you replace the server, and a stolen state file lets someone impersonate the host. Use a server password and back up the state file privately.
- **Revoke access**: stop the host, delete the state file, start again, and share the new invite. To change only the password, restart the host with a new `--password-file`; the invite stays the same.
- **Fails closed**: if the state file is unreadable, corrupt, or cannot be saved, the host exits instead of printing a different invite.
- **Region**: the invite pins one relay region, so it stops working if that region is removed from the relay map.

### Direct TCP Server (No Relay)

By default the host and clients find each other through a public relay that speaks DERP, the relay protocol of Tailscale (a VPN product). To involve no third party at all, let clients connect straight to the host over TCP:

```sh
./c/secure-pq-chat-c host --tcp 203.0.113.5:4040     # the address clients can reach you at
./c/secure-pq-chat-c join --nick alice               # unchanged: the invite says where to connect
```

- **Pick the address clients will use**: `127.0.0.1:4040` to try it on one computer, the host's LAN address (such as `192.168.1.20:4040`) for the same network, or its public address or DNS name (at most 32 characters) for the internet. Write IPv6 as `[2001:db8::5]:4040`.
- **Open the port**: over the internet, a home router must forward that TCP port to the host computer, and its firewall must allow it. The relay does not need this; it is the price of having no middleman.
- **Where it listens**: only on the given address if it belongs to the host computer, otherwise on every interface (startup says which).
- **What stays the same**: the pinned post-quantum TLS, end-to-end encryption, server password, `--persistent`, saved sessions and automatic reconnects. Anyone can knock on an open port, so clients must first prove that they hold the invite, and repeated failures from one address are refused for a minute.
- **What differs**: the invite contains the host's address, so it stops working if that address changes (use a DNS name to avoid this). The host computer sees each client's IP address, which the program never prints. Clients need a build that supports direct TCP; older builds reject the invite.

### Channel Passwords

One invite (and optional server password) admits people to the **server**; channels live inside it. To keep a channel private from other server members, give it a password of 16-256 bytes:

```text
/join #agent correct horse battery staple
```

or on startup: `join --channel agent --channel-password-file agent.pass` (a `0600` file). In a terminal, opening a channel prints the full server invite and the command to send to others; the password is masked while typing, never printed or stored in input history, and never saved in session files. Send it separately from the invite.

- **There is no "wrong password" error.** The host cannot see channels, so it cannot check passwords. Each password opens its own separate channel: if you seem to be alone in `#agent`, check the password.
- **Enforced by encryption**: without the password, even a modified client cannot read or post. Server members can try guesses offline (slowed by Argon2id), so use a long, random password.
- **Change it** by having everyone `/part #agent` and rejoin with a new password. `#general` cannot have one.

## Desktop GUI (optional, X11)

An mIRC-style desktop client lives in the same source tree. It is drawn with raw **libxcb** and an embedded **8x12 pixel font** for ASCII (with the public-domain misc-fixed glyphs as the fallback for other characters), and it reuses the exact same protocol, trust gates and command parser as the terminal client (it only renders the in-memory UI state and feeds keys into the same line editor).

```sh
make -C c gui            # needs libxcb (Debian/Ubuntu: libxcb1-dev); builds c/secure-pq-chat-gui
./c/secure-pq-chat-gui   # prompts for nick, invite, server key and password inside the window
./c/secure-pq-chat-gui gui --nick alice --invite-file invite.txt --scale 2   # any `join` option works
```

```text
+ File Server Peer View Help ----------------------------- alice  P2P E2EE-PQ +
| #general  | #general [3 here] E2EE sender keys, server-key mode | alice     |
| #ops      | [12:00] <bob> hi                                    | + bob [PQ]|
| @bob [PQ] | [12:01] * peer #a1b2 connected [UNVERIFIED] ...     | ? #a1b2   |
| [input line: text, /commands, pasted invites and SAS codes]                 |
```

- **Left**: open tabs (channels and `@dm`s; red = unread). Click to switch.
- **Right**: peers with trust markers (`+` verified, `%` server member, `?` unverified). Double-click a peer to `/dm` it, `/accept` its DM request, or (if unverified) show its SAS and pre-fill `/verify`. Right-click for Show SAS / Verify / DM / Accept / Decline.
- **Menus**: File (show / copy invite, quit), Server (join, part, close tab, list channels / peers), Peer, View (tabs, zoom, notify mode), Help.
- **Input line**: every in-chat command below works unchanged, and a `/join #chan <password>` password is masked and kept out of history. Paste with Ctrl+V or middle-click; drag over chat text to copy it; PgUp/PgDn or the wheel scroll; Ctrl+=/Ctrl+- zoom; Ctrl+Q quits (Ctrl+C copies instead of quitting).
- Notifications ring the bell, set the window urgency hint and show `(N) secure-pq-chat` in the title; never nicks or plaintext. Setup messages printed to stderr are mirrored into the status pane. The `host` router and `keygen-id` remain command-line only.

## In-Chat Commands & Shortcuts

| Command / Key | Action |
| --- | --- |
| `<text>` | Send an E2EE message to the active tab (`#channel` or consented `@dm`, max 1024 bytes) |
| `/users` or `/who` | List server peers with `[VERIFIED]`, `[SERVER MEMBER \| SAS ...]`, or `[UNVERIFIED]` status |
| `/sas <nick\|#id>` | Show a peer's trust status and 64-bit transcript-bound SAS code |
| `/invite` | Reprint the copy-pasteable `tc4.<invite>#<server_key>` shareable invite (for late joiners) |
| `/verify <#id\|nick> <SAS>` | Verify an `[UNVERIFIED]` peer or upgrade a `[SERVER MEMBER]` to `[VERIFIED]` (unlocks `/dm`) |
| `/join <#chan> [password]` | Join or create an E2EE channel inside the server, optionally password-protected, and show the invite to share |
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
--require-password       Optional: require a server password in addition to the tc4. invite
--password-file <path>   Optional 0600 file containing the server password (enables password)
--tcp <address:port>     Direct TCP: listen on this port and put this address in the invite; uses no relay
                         (cannot be combined with --region or the relay and P2P options below)
--region <id>            Relay region ID from the trusted relay map (default: 301)
--state-file <path>      Optional 0600 single-file override (default: multi-session ~/.config/secure-pq-chat/host-sessions/)
--persistent             Never-expiring server: reuse the same tc4. invite on every start (requires --state-file)
--no-save                Disable loading/saving host state files
--relay-map <url>        Custom HTTPS relay map URL
--relay-ca-file <path>   Optional CA PEM bundle for a private relay/map
--relay-only             Disable direct UDP P2P and stay on encrypted DERP relay
--p2p-lan                Opt-in: advertise local LAN interface IPs for P2P punching
```

### `join`

```text
--nick <name>            Display nickname (required; never derived from OS username)
--channel <name>         Open this channel on startup, with or without '#' (default: #general, which always stays open;
                         quote '#name' in shells; not saved in session files)
--channel-password-file <path>  Optional 0600 file containing the password for --channel
--invite-file <path>     Private (0600) file containing tc4.<invite> or tc4.<invite>#<server_key>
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

# Direct TCP mode (loopback)
python3 tests/tcp_direct.py ./c/secure-pq-chat-c

# Multi-peer relay matrix against a loopback DERP v2 test relay
make -C c derp-fixture OPENSSL_PREFIX="$(brew --prefix openssl@3)" SODIUM_PREFIX="$(brew --prefix libsodium)" JSONC_PREFIX="$(brew --prefix json-c)"
OPENSSL="$(brew --prefix openssl@3)/bin/openssl" python3 tests/relay_matrix.py ./c/derp-fixture ./c/secure-pq-chat-c ./c/secure-pq-chat-c
```

## Protocol & Trust Model

See [RELAY-V4.md](RELAY-V4.md) for the complete v4 wire specification, cryptographic key schedule, hard peer-verification gate, and trust boundaries.

## License

Licensed under the [MIT License](LICENSE). Portions derived from `tailscale/tailcat` remain subject to their original BSD 3-Clause License; see [NOTICE](NOTICE).
