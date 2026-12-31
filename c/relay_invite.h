#ifndef TC_RELAY_INVITE_H
#define TC_RELAY_INVITE_H
#include <stddef.h>
#include <stdint.h>
#define TC_RELAY_INVITE_CHARS 148
#define TC_ROOM_KEY_BYTES 32
#define TC_ROOM_KEY_CHARS 43
#define TC_RELAY_INVITE_WITH_KEY_CHARS (TC_RELAY_INVITE_CHARS + 1 + TC_ROOM_KEY_CHARS)
#define TC_RELAY_INVITE_INPUT_MAX 256
#define TC_RELAY_INVITE_MAX_FUTURE UINT64_C(605100)
#define TC_INVITE_FLAG_PASSWORD 0x01u
#define TC_INVITE_FLAG_PERSISTENT 0x02u /* never expires; requires expires == 0 */
#define TC_INVITE_FLAG_TCP 0x80u /* direct TCP: region is the port, host_key the address */
#define TC_TCP_HOST_MAX 46u /* longest textual address, including NUL */
typedef struct {
    uint8_t flags;
    uint16_t region;
    uint64_t expires;
    uint8_t host_key[32], host_cert_pin[32], admission_secret[32];
} tc_relay_invite;
/* Direct TCP address <-> host_key field: 0x06 || IPv6 (16B) || zeros, or an IPv4 address or
 * DNS name (at most 32 chars) as zero-padded ASCII. Both reject anything else. */
int tc_invite_set_tcp_host(tc_relay_invite *, const char *host);
int tc_invite_get_tcp_host(const tc_relay_invite *, char out[TC_TCP_HOST_MAX]);
/* "address:port", with brackets around IPv6. */
void tc_format_tcp_addr(const char *host, uint16_t port, char *out, size_t cap);
/* Persistent rooms must carry exactly 0; all others expire within MAX_FUTURE. */
int tc_invite_expiry_valid(uint64_t expires, int persistent, uint64_t now);
int tc_invite_encode(const tc_relay_invite *, uint64_t now, char out[TC_RELAY_INVITE_CHARS + 1]);
int tc_invite_parse(const char *, uint64_t now, tc_relay_invite *);
int tc_room_key_encode(const uint8_t key[TC_ROOM_KEY_BYTES], char out[TC_ROOM_KEY_CHARS + 1]);
int tc_room_key_parse(const char *s, uint8_t out[TC_ROOM_KEY_BYTES]);
int tc_invite_parse_with_room_key(const char *s, uint64_t now, tc_relay_invite *out,
                                  uint8_t room_key_out[TC_ROOM_KEY_BYTES], int *has_room_key_out);
int tc_invite_format_with_room_key(const char bare[TC_RELAY_INVITE_CHARS + 1],
                                   const uint8_t room_key[TC_ROOM_KEY_BYTES],
                                   char out[TC_RELAY_INVITE_WITH_KEY_CHARS + 1]);
#endif

