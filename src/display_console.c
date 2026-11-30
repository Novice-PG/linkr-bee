/*
 * Optional console display for the ESP32-S3 bench build.
 *
 * The bridge UART is a one-way mirror for this module: bytes captured from the
 * target are parsed into a small text ring and drawn on the SPI panel. It is a
 * side channel only, so a slow or absent display can never stall BLE, WiFi or
 * the WebSocket bridge.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#include <stdio.h>
#include <string.h>

#include "display_console.h"
#include "ext_ram.h"
#include "font5x7.h"
#include "wifi.h"

#if IS_ENABLED(CONFIG_BT)
#include <zephyr/bluetooth/conn.h>
#endif

LOG_MODULE_REGISTER(linkr_display, LOG_LEVEL_INF);

#if DT_HAS_CHOSEN(zephyr_display)

#define DISPLAY_DEV DEVICE_DT_GET(DT_CHOSEN(zephyr_display))

/* Six pixels per cell (5 ink columns plus one gap) and eight per row. */
#define CELL_W 6
#define CELL_H 8
#define SCREEN_W 160
#define SCREEN_H 128
#define COLS (SCREEN_W / CELL_W) /* 26 */
#define ROWS (SCREEN_H / CELL_H) /* 16 */

#define STATUS_ROW 0
#define LOG_ROWS (ROWS - 1)
/* Keep more history than fits so a burst scrolls instead of jumping. */
#define LINE_COUNT 32
/* Raw bytes waiting to be parsed. The newest bytes win when a burst is
 * faster than the panel; the BLE path has its own queue and is unaffected. */
#define FEED_RING_SIZE 1024
#define FEED_DRAIN_MAX 256
#define REFRESH_MS 100

#define COLOR_BG 0x0000u
#define COLOR_TEXT 0x07E0u
#define COLOR_STATUS_BG 0x02C0u
#define COLOR_STATUS_FG 0xFFFFu

/* Pure data touched only from thread context: on N16R8 it lives in
 * PSRAM, where it costs internal DRAM nothing. The SPI controller is not
 * configured for DMA on this board, so the panel buffer is safe there.
 * The feed ring stays in DRAM because it is copied under irq_lock(). */
static uint16_t row_pixels[SCREEN_W * CELL_H] LINKR_EXT_RAM_BSS;
static char line_buf[LINE_COUNT][COLS] LINKR_EXT_RAM_BSS;
static uint16_t line_ver[LINE_COUNT] LINKR_EXT_RAM_BSS;
static int cur_line;
/* Lines produced since boot or the last clear: the log area is anchored at
 * the top and starts scrolling only once this passes LOG_ROWS. */
static int total_lines;
static int cur_col;

static char status_text[COLS + 1];
static uint16_t drawn_key[ROWS];
static bool force_redraw;

/* Bytes are produced by the UART RX thread and consumed by the display
 * thread. The critical section covers a bounded copy only, never SPI. */
static uint8_t feed_ring[FEED_RING_SIZE];
static uint16_t feed_head;
static uint16_t feed_tail;
static atomic_t feed_activity;

enum parse_state {
	PARSE_TEXT,
	PARSE_ESC,
	PARSE_CSI,
	PARSE_ESC_CHAR,
};

static enum parse_state parse = PARSE_TEXT;
static char csi_params[8];
static uint8_t csi_len;

static void line_begin(void)
{
	cur_line = (cur_line + 1) % LINE_COUNT;
	memset(line_buf[cur_line], ' ', COLS);
	line_ver[cur_line]++;
	total_lines++;
	cur_col = 0;
}

static void model_put(char c)
{
	if (cur_col >= COLS) {
		line_begin();
	}
	line_buf[cur_line][cur_col++] = c;
	line_ver[cur_line]++;
}

static void model_backspace(void)
{
	if (cur_col > 0) {
		cur_col--;
		line_buf[cur_line][cur_col] = ' ';
		line_ver[cur_line]++;
	}
}

static void model_tab(void)
{
	do {
		model_put(' ');
	} while (cur_col % 8 != 0);
}

static void model_control(uint8_t c)
{
	switch (c) {
	case '\n':
		line_begin();
		break;
	case '\r':
		cur_col = 0;
		break;
	case '\b':
		model_backspace();
		break;
	case '\t':
		model_tab();
		break;
	default:
		/* BEL and the other C0 controls have no visual meaning here. */
		break;
	}
}

static int csi_param(const char *params, uint8_t len, int fallback)
{
	int value = 0;

	for (uint8_t i = 0; i < len; i++) {
		if (params[i] >= '0' && params[i] <= '9') {
			value = value * 10 + (params[i] - '0');
		} else {
			break;
		}
	}
	return value ? value : fallback;
}

static void model_clear(void)
{
	for (int i = 0; i < LINE_COUNT; i++) {
		memset(line_buf[i], ' ', COLS);
		line_ver[i]++;
	}
	cur_line = 0;
	total_lines = 1;
	cur_col = 0;
	force_redraw = true;
}

static void model_erase_line(int mode)
{
	int start = 0;
	int end = COLS;

	if (mode == 0) {
		start = cur_col;
	} else if (mode == 1) {
		end = cur_col + 1;
	}
	for (int i = start; i < end && i < COLS; i++) {
		line_buf[cur_line][i] = ' ';
	}
	line_ver[cur_line]++;
}

static void model_csi(char final)
{
	switch (final) {
	case 'J': {
		int mode = csi_param(csi_params, csi_len, 0);

		/* `clear` sends 2J or 3J; there is no scrollback to preserve
		 * for the other modes, so they only clear the current line. */
		if (mode == 2 || mode == 3) {
			model_clear();
		} else {
			model_erase_line(0);
		}
		break;
	}
	case 'K':
		model_erase_line(csi_param(csi_params, csi_len, 0));
		break;
	case 'H':
	case 'f':
		/* Cursor addressing has no meaning in a one-row-per-line
		 * mirror; treat it as home for the current line. */
		cur_col = 0;
		break;
	default:
		break;
	}
}

static void model_text(uint8_t c)
{
	/* Strip ANSI sequences: ESC [ parameters final, ESC ( charset, or a
	 * single-character escape. Unfinished sequences resume next chunk. */
	if (parse == PARSE_ESC) {
		if (c == '[') {
			csi_len = 0;
			parse = PARSE_CSI;
		} else if (c == '(' || c == ')' || c == '#') {
			parse = PARSE_ESC_CHAR;
		} else {
			parse = PARSE_TEXT;
		}
		return;
	}
	if (parse == PARSE_CSI) {
		if (c >= 0x40 && c <= 0x7E) {
			model_csi((char)c);
			parse = PARSE_TEXT;
		} else if (csi_len < sizeof(csi_params) - 1) {
			csi_params[csi_len++] = (char)c;
		}
		return;
	}
	if (parse == PARSE_ESC_CHAR) {
		parse = PARSE_TEXT;
		return;
	}

	if (c == 0x1B) {
		parse = PARSE_ESC;
		return;
	}
	if (c < 0x20) {
		model_control(c);
		return;
	}
	if (c < 0x7F) {
		model_put((char)c);
		return;
	}
	/* UTF-8 continuation bytes are dropped so one wide character leaves a
	 * single placeholder instead of three or four. */
	if ((c & 0xC0) == 0x80) {
		return;
	}
	model_put('?');
}

void linkr_display_feed(const uint8_t *data, size_t len)
{
	unsigned int key;

	if (!data || !len) {
		return;
	}

	key = irq_lock();
	for (size_t i = 0; i < len; i++) {
		feed_ring[feed_head] = data[i];
		feed_head = (feed_head + 1) % FEED_RING_SIZE;
		if (feed_head == feed_tail) {
			feed_tail = (feed_tail + 1) % FEED_RING_SIZE;
		}
	}
	irq_unlock(key);

	atomic_set(&feed_activity, 1);
}

static void drain_feed(void)
{
	uint8_t buf[FEED_DRAIN_MAX];
	size_t n = 0;
	unsigned int key;

	key = irq_lock();
	while (feed_tail != feed_head && n < sizeof(buf)) {
		buf[n++] = feed_ring[feed_tail];
		feed_tail = (feed_tail + 1) % FEED_RING_SIZE;
	}
	irq_unlock(key);

	for (size_t i = 0; i < n; i++) {
		model_text(buf[i]);
	}
}

/* ------------------------------------------------------------------------- */
/* Rendering                                                                  */

static void draw_text_row(const char *text, uint16_t fg, uint16_t bg)
{
	for (size_t i = 0; i < SCREEN_W * CELL_H; i++) {
		row_pixels[i] = bg;
	}

	for (int col = 0; col < COLS && text[col] != '\0'; col++) {
		unsigned char c = (unsigned char)text[col];

		if (c < LINKR_FONT_FIRST_CHAR || c > LINKR_FONT_LAST_CHAR) {
			c = '?';
		}
		const uint8_t *glyph = linkr_font5x7[c - LINKR_FONT_FIRST_CHAR];

		for (int y = 0; y < LINKR_FONT_ROWS; y++) {
			uint8_t bits = glyph[y];

			for (int x = 0; x < 5; x++) {
				if (bits & (1u << (4 - x))) {
					row_pixels[y * SCREEN_W + col * CELL_W + x] = fg;
				}
			}
		}
	}
}

static int write_row(int row)
{
	struct display_buffer_descriptor desc = {
		.buf_size = sizeof(row_pixels),
		.width = SCREEN_W,
		.height = CELL_H,
		.pitch = SCREEN_W,
	};

	return display_write(DISPLAY_DEV, 0, row * CELL_H, &desc, row_pixels);
}

static void draw_status(void)
{
	static bool warned;

	draw_text_row(status_text, COLOR_STATUS_FG, COLOR_STATUS_BG);
	if (write_row(STATUS_ROW) < 0 && !warned) {
		warned = true;
		LOG_WRN("display status row write failed");
	}
}

static void draw_log_row(int row, const char *text)
{
	static bool warned;

	draw_text_row(text, COLOR_TEXT, COLOR_BG);
	if (write_row(row) < 0 && !warned) {
		warned = true;
		LOG_WRN("display log row write failed");
	}
}

static int visible_line(int row)
{
	int first = total_lines - LOG_ROWS;

	if (first < 0) {
		first = 0;
	}
	int seq = first + (row - 1);

	if (seq >= total_lines) {
		return -1;
	}
	int back = (total_lines - 1) - seq;
	int idx = cur_line - back;

	return idx < 0 ? idx + LINE_COUNT : idx;
}

static void render(void)
{
	for (int row = 1; row < ROWS; row++) {
		int idx = visible_line(row);
		uint16_t key = (idx < 0) ? 0xFFFFu
					 : (uint16_t)((idx << 8) ^ line_ver[idx]);

		if (!force_redraw && key == drawn_key[row]) {
			continue;
		}

		static const char blank[COLS] = {0};

		if (idx < 0) {
			draw_log_row(row, blank);
		} else {
			char text[COLS + 1];

			memcpy(text, line_buf[idx], COLS);
			text[COLS] = '\0';
			draw_log_row(row, text);
		}
		drawn_key[row] = key;
	}
	force_redraw = false;
}

static void format_baud(uint32_t baud, char *out, size_t len)
{
	if (baud >= 1000000u) {
		snprintf(out, len, "%u.%02uM", baud / 1000000u,
			 (baud / 10000u) % 100u);
	} else if (baud >= 1000u) {
		snprintf(out, len, "%uk", baud / 1000u);
	} else {
		snprintf(out, len, "%u", baud);
	}
}

#if IS_ENABLED(CONFIG_BT)
static void count_connected(struct bt_conn *conn, void *data)
{
	struct bt_conn_info info;
	int *count = data;

	if (bt_conn_get_info(conn, &info) == 0 &&
	    info.state == BT_CONN_STATE_CONNECTED) {
		(*count)++;
	}
}
#endif

static void build_status(void)
{
	char baud[10];
	int ble = 0;
	bool active = atomic_cas(&feed_activity, 1, 0);

	format_baud(linkr_display_uart_baudrate(), baud, sizeof(baud));

#if IS_ENABLED(CONFIG_BT)
	bt_conn_foreach(BT_CONN_TYPE_LE, count_connected, &ble);
#endif

	snprintf(status_text, sizeof(status_text), "Linkr %s W%c B%d %c",
		 baud, linkr_wifi_is_connected() ? '+' : '-', ble,
		 active ? '*' : ' ');
}

static void splash(void)
{
	static const char title[] = "   Linkr Bee";
	static const char subtitle[] = " console display";

	draw_text_row(title, COLOR_TEXT, COLOR_BG);
	write_row(ROWS / 2 - 1);
	draw_text_row(subtitle, COLOR_TEXT, COLOR_BG);
	write_row(ROWS / 2);
}

static void display_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	if (!device_is_ready(DISPLAY_DEV)) {
		LOG_ERR("display device is not ready");
		return;
	}

	if (display_set_pixel_format(DISPLAY_DEV, PIXEL_FORMAT_RGB_565) < 0) {
		LOG_WRN("display does not accept RGB565; continuing");
	}
	display_blanking_off(DISPLAY_DEV);

	for (int i = 0; i < LINE_COUNT; i++) {
		memset(line_buf[i], ' ', COLS);
	}
	cur_line = 0;
	total_lines = 1;
	cur_col = 0;

	memset(drawn_key, 0, sizeof(drawn_key));
	splash();
	k_sleep(K_MSEC(900));
	force_redraw = true;

	/* Leave one visible line so a quiet target still proves the panel is
	 * alive; the first target output scrolls it away. */
	{
		static const char ready[] = "display ready, waiting for UART";

		for (const char *p = ready; *p != '\0'; p++) {
			model_put(*p);
		}
		line_begin();
	}

	int64_t next_status = 0;

	for (;;) {
		drain_feed();

		int64_t now = k_uptime_get();

		if (now >= next_status) {
			char previous[sizeof(status_text)];

			memcpy(previous, status_text, sizeof(status_text));
			build_status();
			if (strcmp(previous, status_text) != 0) {
				draw_status();
			}
			next_status = now + 1000;
		}

		/* Comparing each visible line's version is cheap, and only
		 * changed rows reach the SPI bus. */
		render();
		k_sleep(K_MSEC(REFRESH_MS));
	}
}

K_THREAD_DEFINE(linkr_display_tid, 3072, display_thread, NULL, NULL, NULL,
		K_PRIO_PREEMPT(10), 0, 0);

#else /* DT_HAS_CHOSEN(zephyr_display) */

void linkr_display_feed(const uint8_t *data, size_t len)
{
	ARG_UNUSED(data);
	ARG_UNUSED(len);
}

#endif /* DT_HAS_CHOSEN(zephyr_display) */
