#ifndef TC_GUI_H
#define TC_GUI_H

/* Optional mIRC-style desktop front end drawn with raw libxcb and an embedded
 * fixed-width bitmap font. It only renders tc_client_ui state and feeds key
 * presses into the same line editor and command parser as the terminal UI,
 * so every protocol and trust decision stays in tui.c / e2ee.c. */

#include "tui.h"
#include <stddef.h>

typedef struct tc_gui tc_gui;

/* Opens the window and starts mirroring stderr into its status pane.
 * Returns NULL (with a message on stderr) if no X display is usable. */
tc_gui *tc_gui_open(int scale);
/* Restores stderr, wipes every buffer that may hold chat text, closes X. */
void tc_gui_close(tc_gui *g);

/* File descriptor to poll for X events. */
int tc_gui_fd(const tc_gui *g);

/* Binds the room UI once it exists and moves the setup log into its first tab. */
void tc_gui_attach(tc_gui *g, tc_client_ui *ui);

/* Handles all pending X events and repaints if needed. Key input is routed to
 * ui (when ui->active). Sets *stop_out on quit / window close and *eof_out on
 * an end-of-input request, mirroring tc_ui_feed_tty. */
void tc_gui_pump(tc_gui *g, tc_client_ui *ui, int *stop_out, int *eof_out);

/* Modal prompt in the input line (used before the room UI exists): blocks
 * until Enter, returning 0 and a NUL-terminated line in out (at most cap-2
 * bytes), or -1 if the window was closed / Escape was pressed. hidden masks
 * the echo. */
int tc_gui_prompt(tc_gui *g, const char *label, int hidden, char *out, size_t cap);

#endif /* TC_GUI_H */
