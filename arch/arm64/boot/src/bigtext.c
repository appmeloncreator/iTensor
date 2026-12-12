/* Part of the loader (included by loader.c, not compiled alone): a run's summary in big letters on a phone's screen. */
/*
 * A phone whose only output is its screen, and whose screen is read off by eye or a poor camera: once the run is over the
 * screen is cleared and what matters is drawn three times the console's size -- the storage lines of this loader, how the
 * run ended, and the kernel's panic with the lines before it (or, without a panic, the last lines of its log). Characters
 * that are not printable ASCII are left out, so whatever binary the log holds cannot fill the screen.
 */
#include "big_font.h"

#define BIG_SCALE       3
#define BIG_CW          (8 * BIG_SCALE)
#define BIG_CH          (16 * BIG_SCALE + 6)
#define BIG_WHITE       0x00ffffffu
#define BIG_YELLOW      0x00ffff00u     /* x8r8g8b8: 0x00RRGGBB */
#define BIG_RED         0x00ff4040u
#define BIG_CYAN        0x0040e0ffu
#define BIG_GREEN       0x0040ff40u

static uint32_t big_row, big_rows, big_cols;

static void
big_glyph(uint32_t col, uint32_t row, char c, uint32_t color)
{
	const uint8_t *g = big_font[(c >= 32 && c <= 126) ? c - 32 : '?' - 32];
	uint64_t x0 = 8 + (uint64_t)col * BIG_CW, y0 = 8 + (uint64_t)row * BIG_CH;

	for (int y = 0; y < 16; y++) {
		for (int x = 0; x < 8; x++) {
			if (!(g[y] & (0x80 >> x))) {
				continue;
			}
			for (int dy = 0; dy < BIG_SCALE; dy++) {
				uint32_t *p = (uint32_t *)(uintptr_t)(SCREEN.base + (y0 + y * BIG_SCALE + dy) * SCREEN.stride) +
				    x0 + x * BIG_SCALE;
				for (int dx = 0; dx < BIG_SCALE; dx++) {
					p[dx] = color;
				}
			}
		}
	}
}

/* one line of text (len bytes of s), wrapped, at most `most` rows of it */
static void
big_text(const char *s, uint64_t len, uint32_t color, uint32_t most)
{
	uint32_t col = 0, used = 0;

	if (big_row >= big_rows) {
		return;
	}
	used = 1;
	for (uint64_t i = 0; i < len; i++) {
		char c = s[i];

		if (c == '\t') {
			c = ' ';
		}
		if (c < 32 || c > 126) {
			continue;
		}
		if (col == big_cols) {
			if (used == most || big_row + 1 >= big_rows) {
				break;
			}
			col = 0, big_row++, used++;
		}
		big_glyph(col++, big_row, c, color);
	}
	big_row++;
}

static void
big_say(const char *s, uint32_t color)
{
	uint64_t n = 0;

	while (s[n]) {
		n++;
	}
	big_text(s, n, color, 3);
}

static int
big_has(const char *s, uint64_t len, const char *word)
{
	for (uint64_t i = 0; i < len; i++) {
		uint64_t j = 0;

		while (word[j] && i + j < len && s[i + j] == word[j]) {
			j++;
		}
		if (word[j] == 0) {
			return 1;
		}
	}
	return 0;
}

/* the start of the line `back` lines before the one at `at` (0: its own start) */
static uint64_t
big_line_start(const char *s, uint64_t at, int back)
{
	while (at > 0 && s[at - 1] != '\n') {
		at--;
	}
	while (back-- > 0 && at > 0) {
		at--;
		while (at > 0 && s[at - 1] != '\n') {
			at--;
		}
	}
	return at;
}

/* lines of s from `from`, up to `count` of them (or the end) */
static void
big_lines(const char *s, uint64_t len, uint64_t from, int count, uint32_t color, uint32_t most)
{
	while (from < len && count-- > 0 && big_row < big_rows) {
		uint64_t end = from;

		while (end < len && s[end] != '\n') {
			end++;
		}
		uint64_t n = end - from;
		if (n > 0 && s[from + n - 1] == '\r') {
			n--;
		}
		if (n > 0) {
			uint32_t c = big_has(s + from, n, "panic(") ? BIG_RED : color;
			big_text(s + from, n, c, most);
		} else {
			count++;        /* (an empty line costs nothing) */
		}
		from = end + 1;
	}
}

static void
big_summary(const char *klog, uint64_t klog_len)
{
	if (SCREEN.base == 0 || SCREEN.stride == 0 || SCREEN.width < 200) {
		return;
	}
	for (uint32_t y = 0; y < SCREEN.height; y++) {
		uint32_t *p = (uint32_t *)(uintptr_t)(SCREEN.base + (uint64_t)y * SCREEN.stride);
		for (uint32_t x = 0; x < SCREEN.width; x++) {
			p[x] = 0;
		}
	}
	big_cols = (SCREEN.width - 16) / BIG_CW;
	big_rows = (SCREEN.height - 16) / BIG_CH;
	big_row = 0;
	big_say("HakiOS run summary (hold power to restart)", BIG_YELLOW);
	big_row++;

	/* this loader's own lines that matter: the storage, the images, how the run ended */
	big_say("-- loader --", BIG_CYAN);
	{
		int shown = 0;
		uint64_t at = 0;

		while (at < log_len && shown < 4) {
			uint64_t end = at;

			while (end < log_len && log_buf[end] != '\n') {
				end++;
			}
			const char *l = log_buf + at;
			uint64_t n = end - at;
			if (!big_has(l, n, "firmware table") && (big_has(l, n, "ufs:") || big_has(l, n, "uboot:") || big_has(l, n, "resident image") || big_has(l, n, "ramdisk at") ||
			    big_has(l, n, "kernel returned") || big_has(l, n, "HUNG") || big_has(l, n, "EXCEPTION") ||
			    big_has(l, n, "did not start") || big_has(l, n, "never arrived") || big_has(l, n, "not started") || big_has(l, n, "not read"))) {
				big_text(l, n, BIG_WHITE, 2);
				shown++;
			}
			at = end + 1;
		}
		if (shown == 0) {
			big_say("(no storage lines: ufs=2 not given?)", BIG_WHITE);
		}
	}
	big_row++;

	/* the kernel's log: its panic and what came before, or its last lines */
	if (klog == NULL || klog_len == 0) {
		big_say("-- kernel: no log came back --", BIG_CYAN);
	} else {
		uint64_t panic_at = klog_len;

		for (uint64_t i = 0; i + 6 <= klog_len; i++) {
			if (klog[i] == 'p' && klog[i + 1] == 'a' && klog[i + 2] == 'n' && klog[i + 3] == 'i' && klog[i + 4] == 'c' &&
			    klog[i + 5] == '(') {
				panic_at = i;
				break;          /* the first panic: a second one is its echo */
			}
		}
		if (panic_at < klog_len) {
			big_say("-- kernel: before the panic --", BIG_CYAN);
			uint64_t before = big_line_start(klog, panic_at, 3);
			big_lines(klog, big_line_start(klog, panic_at, 0), before, 3, BIG_WHITE, 2);
			big_say("-- the panic --", BIG_CYAN);
			big_lines(klog, klog_len, big_line_start(klog, panic_at, 0), 3, BIG_WHITE, 4);
			/* where it happened: the slide, the panicked thread and its return addresses (the panic buffer's lines) */
			big_say("-- backtrace --", BIG_CYAN);
			for (uint64_t at = big_line_start(klog, panic_at, 0); at < klog_len && big_row < big_rows;) {
				uint64_t end = at;

				while (end < klog_len && klog[end] != '\n') {
					end++;
				}
				if (big_has(klog + at, end - at, "slide") || big_has(klog + at, end - at, "lr:") ||
				    big_has(klog + at, end - at, "Panicked") || big_has(klog + at, end - at, "text base")) {
					big_lines(klog, klog_len, at, 1, BIG_WHITE, 2);
				}
				at = end + 1;
			}
		} else {
			big_say("-- kernel: no panic; its last lines --", BIG_CYAN);
			uint64_t end = klog_len;
			while (end > 0 && (klog[end - 1] == '\n' || klog[end - 1] == 0)) {
				end--;
			}
			big_lines(klog, klog_len, big_line_start(klog, end, 14), 15, BIG_WHITE, 2);
		}
	}
	clean_dcache(SCREEN.base, SCREEN.base + (uint64_t)SCREEN.stride * SCREEN.height);
}
