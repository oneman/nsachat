CC ?= cc
CFLAGS ?= -O2
CFLAGS += -std=c17 -Wall -Wextra -Wconversion -Werror
PKG_CONFIG ?= pkg-config

ifdef OPENSSL_PREFIX
CPPFLAGS += -I$(OPENSSL_PREFIX)/include
LDFLAGS += -L$(OPENSSL_PREFIX)/lib
OPENSSL_LIBS = -lssl -lcrypto
else
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags openssl)
OPENSSL_LIBS = $(shell $(PKG_CONFIG) --libs openssl)
endif

ifdef SODIUM_PREFIX
CPPFLAGS += -I$(SODIUM_PREFIX)/include
LDFLAGS += -L$(SODIUM_PREFIX)/lib
SODIUM_LIBS = -lsodium
else
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags libsodium)
SODIUM_LIBS = $(shell $(PKG_CONFIG) --libs libsodium)
endif

ifdef JSONC_PREFIX
CPPFLAGS += -I$(JSONC_PREFIX)/include
LDFLAGS += -L$(JSONC_PREFIX)/lib
JSONC_LIBS = -ljson-c
else
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags json-c)
JSONC_LIBS = $(shell $(PKG_CONFIG) --libs json-c)
endif
CURL_LIBS ?= -lcurl

SOURCES = tailcat.c tui.c e2ee.c secret.c session.c relay_derp.c relay_invite.c relay_map.c relay_mux.c relay_p2p.c relay_stream.c relay_tcp.c relay_tls.c
HEADERS = tui.h e2ee.h secret.h session.h relay_derp.h relay_invite.h relay_map.h relay_mux.h relay_p2p.h relay_stream.h relay_tcp.h relay_tls.h

secure-pq-chat-c: $(SOURCES) $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(SOURCES) $(OPENSSL_LIBS) $(SODIUM_LIBS) $(JSONC_LIBS) $(CURL_LIBS)

# Optional mIRC-style X11 desktop client (raw libxcb + embedded bitmap font).
# Only this target links libxcb; the terminal build above has no X dependency.
XCB_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags xcb)
XCB_LIBS ?= $(shell $(PKG_CONFIG) --libs xcb 2>/dev/null || echo -lxcb)

gui: secure-pq-chat-gui

secure-pq-chat-gui: $(SOURCES) $(HEADERS) gui.c gui.h gui_font.h
	$(CC) $(CPPFLAGS) $(XCB_CFLAGS) -DTC_GUI $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(SOURCES) gui.c $(OPENSSL_LIBS) $(SODIUM_LIBS) $(JSONC_LIBS) $(CURL_LIBS) $(XCB_LIBS)

# Loopback DERP v2 relay used only by tests/relay_matrix.py.
derp-fixture: ../tests/derpfixture/derp_fixture.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $< $(OPENSSL_LIBS) $(SODIUM_LIBS)

.PHONY: clean gui
clean:
	rm -f secure-pq-chat-c secure-pq-chat-gui derp-fixture
