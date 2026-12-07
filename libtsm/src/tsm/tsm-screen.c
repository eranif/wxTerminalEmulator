/*
 * libtsm - Screen Management
 *
 * Copyright (c) 2011-2013 David Herrmann <dh.herrmann@gmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files
 * (the "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * Screen Management
 * This provides the abstracted screen management. It does not do any
 * terminal-emulation, instead it provides a resizable table of cells. You can
 * insert, remove and modify the cells freely.
 * A screen has always a fixed, but changeable, width and height. This defines
 * the number of columns and rows. The screen doesn't care for pixels, glyphs or
 * framebuffers. The screen only contains information about each cell.
 *
 * Screens are the logical model behind a real screen of a terminal emulator.
 * Users usually allocate a screen for each terminal-emulator they run. All they
 * have to do is render the screen onto their widget on each change and forward
 * any widget-events to the screen.
 *
 * The screen object already includes scrollback-buffers, selection support and
 * more. This simplifies terminal emulators a lot, but also prevents them from
 * accessing the real screen data. However, terminal emulators should have no
 * reason to access the data directly. The screen API should provide everything
 * they need.
 *
 * AGEING:
 * Each cell, line and screen has an "age" field. This field describes when it
 * was changed the last time. After drawing a screen, the current screen age is
 * returned. This allows users to skip drawing specific cells, if their
 * framebuffer was already drawn with a newer age than a given cell.
 * However, the screen-age might overflow. This is properly detected and causes
 * drawing functions to return "0" as age. Users must reset all their
 * framebuffer ages then. Otherwise, further drawing operations might
 * incorrectly skip cells.
 * Furthermore, if a cell has age "0", it means it _has_ to be drawn. No ageing
 * information is available.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "libtsm.h"
#include "libtsm-int.h"
#include "shl-llog.h"
#include "shl-macro.h"
#include "shl_dlist.h"

#define LLOG_SUBSYSTEM "tsm-screen"

static struct cell *get_cursor_cell(struct tsm_screen *con)
{
	unsigned int cur_x, cur_y;

	cur_x = con->cursor_x;
	if (cur_x >= con->size_x)
		cur_x = con->size_x - 1;

	cur_y = con->cursor_y;
	if (cur_y >= con->size_y)
		cur_y = con->size_y - 1;

	return &con->lines[cur_y]->cells[cur_x];
}

static void move_cursor(struct tsm_screen *con, unsigned int x, unsigned int y)
{
	struct cell *c;

	/* if cursor is hidden, just move it */
	if (con->flags & TSM_SCREEN_HIDE_CURSOR) {
		con->cursor_x = x;
		con->cursor_y = y;
		return;
	}

	/* If cursor is visible, we have to mark the current and the new cell
	 * as changed by resetting their age. We skip it if the cursor-position
	 * didn't actually change. */

	if (con->cursor_x == x && con->cursor_y == y)
		return;

	c = get_cursor_cell(con);
	c->age = con->age_cnt;

	con->cursor_x = x;
	con->cursor_y = y;

	c = get_cursor_cell(con);
	c->age = con->age_cnt;
}

static void screen_cell_init_generic(struct tsm_screen *con, struct cell *cell, struct tsm_screen_attr *attr)
{
	cell->ch = 0;
	cell->width = 1;
	cell->age = con->age_cnt;

	memcpy(&cell->attr, attr, sizeof(cell->attr));
}

void screen_cell_init(struct tsm_screen *con, struct cell *cell)
{
	screen_cell_init_generic(con, cell, &con->def_attr);
}

static int line_new(struct tsm_screen *con, struct line **out,
		    unsigned int width)
{
	struct line *line;
	unsigned int i;

	if (!width)
		return -EINVAL;

	line = malloc(sizeof(*line));
	if (!line)
		return -ENOMEM;
	line->list.next = NULL;
	line->list.prev = NULL;
	line->sb_id = 0;
	line->tag = 0;
	line->size = width;
	line->age = con->age_cnt;

	line->cells = malloc(sizeof(struct cell) * width);
	if (!line->cells) {
		free(line);
		return -ENOMEM;
	}

	for (i = 0; i < width; ++i)
		screen_cell_init(con, &line->cells[i]);

	*out = line;
	return 0;
}

static void line_forget_tag(struct tsm_screen *con, struct line *line)
{
	if (line->tag && con->row_erase_cb)
		con->row_erase_cb(line->tag, con->row_erase_data);
	line->tag = 0;
}

static void line_free(struct tsm_screen *con, struct line *line)
{
	line_forget_tag(con, line);
	free(line->cells);
	free(line);
}

static int line_resize(struct tsm_screen *con, struct line *line,
		       unsigned int width)
{
	struct cell *tmp;

	if (!line || !width)
		return -EINVAL;

	if (line->size < width) {
		tmp = realloc(line->cells, width * sizeof(struct cell));
		if (!tmp)
			return -ENOMEM;

		line->cells = tmp;

		while (line->size < width) {
			screen_cell_init(con, &line->cells[line->size]);
			++line->size;
		}
	}

	return 0;
}

/* True when the line holds no text (only spaces or empty cells). */
static bool line_is_blank(const struct line *line)
{
	unsigned int i;

	for (i = 0; i < line->size; ++i) {
		if (line->cells[i].ch != 0 && line->cells[i].ch != ' ')
			return false;
	}
	return true;
}

static void clear_selection_on_line(struct tsm_screen *con, struct line *line)
{
	if (!con->sel_active)
		return;
	if (con->sel_start.line == line)
		con->sel_start.line = NULL;
	if (con->sel_end.line == line)
		con->sel_end.line = NULL;
}

/* This links the given line into the scrollback-buffer */
static void link_to_scrollback(struct tsm_screen *con, struct line *line)
{
	struct line *tmp;

	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	if (con->sb.max == 0) {
		clear_selection_on_line(con, line);
		line_free(con, line);
		return;
	}

	/* Remove a line from the scrollback buffer if it reaches its maximum.
	 * We must take care to correctly keep the current position as the new
	 * line is linked in after we remove the top-most line here. */
	if (con->sb.count >= con->sb.max) {
		tmp = shl_dlist_first(&con->sb.list, struct line, list);
		shl_dlist_unlink(&tmp->list);
		--con->sb.count;
		++con->sb.evict_count;

		/* Only consider sb.max > 1, so there is always another line in sb. */
		if (con->sb.pos == tmp) {
			con->sb.pos = shl_dlist_first(&con->sb.list, struct line, list);
			con->sb.pos_num = 0;
		} else {
			con->sb.pos_num--;
		}
		clear_selection_on_line(con, tmp);
		line_free(con, tmp);
	}

	line->sb_id = ++con->sb.last_id;
	shl_dlist_link_tail(&con->sb.list, &line->list);
	++con->sb.count;
	if (con->sb.pos == NULL)
		con->sb.pos_num = con->sb.count;
}

/* Remove num lines from scroll back to current buffer */
static void remove_from_sb(struct tsm_screen *con, unsigned int num)
{
	struct line *tmp;
	int i, copy_len;

	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	if (!con->sb.max || !con->sb.count || shl_dlist_empty(&con->sb.list))
		return;

	if (num > con->sb.count)
		num = con->sb.count;

	while (num--) {
		tmp = shl_dlist_last(&con->sb.list, struct line, list);
		shl_dlist_unlink(&tmp->list);
		--con->sb.count;

		if (con->sb.pos == tmp) {
			con->sb.pos_num = con->sb.count;
			con->sb.pos = NULL;	
		}
		/*
		 * Copy the cells from the scrollback buffer to the line. scrollback buffer can have a different
		 * size as current lines, because resizing doesn't resize lines in scrollback buffer.
		 */
		copy_len = shl_min(tmp->size, con->lines[num]->size);
		line_forget_tag(con, con->lines[num]);
		con->lines[num]->tag = tmp->tag;
		tmp->tag = 0;
		memcpy(con->lines[num]->cells, tmp->cells, copy_len * sizeof(struct cell));
		for (i = copy_len; i < con->size_x; i++)
			screen_cell_init(con, &con->lines[num]->cells[i]);
		con->lines[num]->age = con->age_cnt;

		if (con->sel_active && con->sel_start.line == tmp)
			con->sel_start.line = con->lines[num];
		if (con->sel_active && con->sel_end.line == tmp)
			con->sel_end.line = con->lines[num];

		line_free(con, tmp);
	}
	if (!con->sb.pos)
		con->sb.pos_num = con->sb.count;
}

static void screen_scroll_up(struct tsm_screen *con, unsigned int num)
{
	unsigned int i, j, max, pos;
	int ret;

	if (!num)
		return;

	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	max = con->margin_bottom + 1 - con->margin_top;
	if (num > max)
		num = max;

	/* We cache lines on the stack to speed up the scrolling. However, if
	 * num is too big we might get overflows here so use recursion if num
	 * exceeds a hard-coded limit.
	 * 128 seems to be a sane limit that should never be reached but should
	 * also be small enough so we do not get stack overflows. */
	if (num > 128) {
		screen_scroll_up(con, 128);
		return screen_scroll_up(con, num - 128);
	}
	struct line *cache[num];

	for (i = 0; i < num; ++i) {
		pos = con->margin_top + i;
		if (!(con->flags & TSM_SCREEN_ALTERNATE))
			ret = line_new(con, &cache[i], con->size_x);
		else
			ret = -EAGAIN;

		if (!ret) {
			link_to_scrollback(con, con->lines[pos]);
		} else {
			cache[i] = con->lines[pos];
			line_forget_tag(con, cache[i]);
			for (j = 0; j < con->size_x; ++j)
				screen_cell_init(con, &cache[i]->cells[j]);
		}
	}

	if (num < max) {
		memmove(&con->lines[con->margin_top],
			&con->lines[con->margin_top + num],
			(max - num) * sizeof(struct line*));
	}

	memcpy(&con->lines[con->margin_top + (max - num)],
	       cache, num * sizeof(struct line*));
}

static void screen_scroll_down(struct tsm_screen *con, unsigned int num)
{
	unsigned int i, j, max;

	if (!num)
		return;

	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	max = con->margin_bottom + 1 - con->margin_top;
	if (num > max)
		num = max;

	/* see screen_scroll_up() for an explanation */
	if (num > 128) {
		screen_scroll_down(con, 128);
		return screen_scroll_down(con, num - 128);
	}
	struct line *cache[num];

	for (i = 0; i < num; ++i) {
		cache[i] = con->lines[con->margin_bottom - i];
		line_forget_tag(con, cache[i]);
		for (j = 0; j < con->size_x; ++j)
			screen_cell_init(con, &cache[i]->cells[j]);
	}

	if (num < max) {
		memmove(&con->lines[con->margin_top + num],
			&con->lines[con->margin_top],
			(max - num) * sizeof(struct line*));
	}

	memcpy(&con->lines[con->margin_top],
	       cache, num * sizeof(struct line*));
}

/*
 * Turn the wide character that includes column x into blank narrow cells. Call
 * it before overwriting a cell that is part of a wide character, otherwise
 * the other half stays behind: a filler without an owner, or an owner whose
 * filler was replaced. The blanked cells get `attr`, like an erase does.
 */
static void screen_break_wide(struct tsm_screen *con, struct line *line,
			      unsigned int x, const struct tsm_screen_attr *attr)
{
	unsigned int start = x, i, width;

	while (start > 0 && line->cells[start].width == 0)
		--start;

	width = line->cells[start].width;
	if (width < 2) {
		/* A filler without an owner: blank it. */
		if (start != x) {
			line->cells[x].ch = 0;
			line->cells[x].width = 1;
			line->cells[x].age = con->age_cnt;
			memcpy(&line->cells[x].attr, attr, sizeof(*attr));
		}
		return;
	}

	for (i = start; i < start + width && i < con->size_x; ++i) {
		line->cells[i].ch = 0;
		line->cells[i].width = 1;
		line->cells[i].age = con->age_cnt;
		memcpy(&line->cells[i].attr, attr, sizeof(*attr));
	}
}

static void screen_write(struct tsm_screen *con, unsigned int x,
			  unsigned int y, tsm_symbol_t ch, unsigned int len,
			  const struct tsm_screen_attr *attr)
{
	struct line *line;
	unsigned int i;

	if (!len)
		return;

	if (x >= con->size_x || y >= con->size_y) {
		llog_warning(con, "writing beyond buffer boundary");
		return;
	}

	line = con->lines[y];

	if ((con->flags & TSM_SCREEN_INSERT_MODE) &&
	    (int)x < ((int)con->size_x - len)) {
		unsigned int edge = con->size_x - len - 1;

		line->age = con->age_cnt;
		/* The shift moves a wide character whole, so only break the
		 * ones it would cut: a filler at x (its owner stays behind) and
		 * an owner at the last shifted cell (its filler would be pushed
		 * out of the line). */
		if (line->cells[x].width == 0)
			screen_break_wide(con, line, x, attr);
		if (line->cells[edge].width > 1)
			screen_break_wide(con, line, edge, attr);
		memmove(&line->cells[x + len], &line->cells[x],
			sizeof(struct cell) * (con->size_x - len - x));
	} else {
		/* Do not leave half of a wide character behind. In insert mode
		 * the cells at x are stale copies that are overwritten below. */
		for (i = 0; i < len && i + x < con->size_x; ++i)
			screen_break_wide(con, line, x + i, attr);
	}

	line->cells[x].age = con->age_cnt;
	line->cells[x].ch = ch;
	line->cells[x].width = len;
	memcpy(&line->cells[x].attr, attr, sizeof(*attr));

	/*
	 * The trailing cells of a wide character are fillers owned by the first
	 * cell: their glyph is drawn by it. Clear the old symbol and give them
	 * the same attributes, otherwise a renderer that walks the cells in
	 * order still sees whatever was there before, and a background with the
	 * old colour covers the right half of the wide glyph.
	 */
	for (i = 1; i < len && i + x < con->size_x; ++i) {
		line->cells[x + i].age = con->age_cnt;
		line->cells[x + i].ch = 0;
		line->cells[x + i].width = 0;
		memcpy(&line->cells[x + i].attr, attr, sizeof(*attr));
	}
}

static void screen_erase_region(struct tsm_screen *con,
				 unsigned int x_from,
				 unsigned int y_from,
				 unsigned int x_to,
				 unsigned int y_to,
				 bool protect)
{
	unsigned int to;
	struct line *line;

	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	if (y_to >= con->size_y)
		y_to = con->size_y - 1;
	if (x_to >= con->size_x)
		x_to = con->size_x - 1;

	for ( ; y_from <= y_to; ++y_from) {
		line = con->lines[y_from];
		if (!line) {
			x_from = 0;
			continue;
		}

		if (y_from == y_to)
			to = x_to;
		else
			to = con->size_x - 1;
		for ( ; x_from <= to; ++x_from) {
			if (protect && line->cells[x_from].attr.protect)
				continue;

			screen_cell_init(con, &line->cells[x_from]);
		}
		x_from = 0;
	}
}

static inline unsigned int to_abs_x(struct tsm_screen *con, unsigned int x)
{
	return x;
}

static inline unsigned int to_abs_y(struct tsm_screen *con, unsigned int y)
{
	if (!(con->flags & TSM_SCREEN_REL_ORIGIN))
		return y;

	return con->margin_top + y;
}

static void reset_scrollback_position(struct tsm_screen *con)
{
	con->sb.pos = NULL;
	con->sb.pos_num = con->sb.count;
}

SHL_EXPORT
int tsm_screen_new(struct tsm_screen **out, tsm_log_t log, void *log_data)
{
	struct tsm_screen *con;
	int ret;
	unsigned int i;

	if (!out)
		return -EINVAL;

	con = malloc(sizeof(*con));
	if (!con)
		return -ENOMEM;

	memset(con, 0, sizeof(*con));
	con->ref = 1;
	con->llog = log;
	con->llog_data = log_data;
	con->age_cnt = 1;
	con->age = con->age_cnt;
	con->def_attr.fr = 255;
	con->def_attr.fg = 255;
	con->def_attr.fb = 255;
	shl_dlist_init(&con->sb.list);

	ret = tsm_symbol_table_new(&con->sym_table);
	if (ret)
		goto err_free;

	ret = tsm_screen_resize(con, 80, 24);
	if (ret)
		goto err_free;

	llog_debug(con, "new screen");
	*out = con;

	return 0;

err_free:
	for (i = 0; i < con->line_num; ++i) {
		line_free(con, con->main_lines[i]);
		line_free(con, con->alt_lines[i]);
	}
	free(con->main_lines);
	free(con->alt_lines);
	free(con->tab_ruler);
	tsm_symbol_table_unref(con->sym_table);
	free(con);
	return ret;
}

SHL_EXPORT
void tsm_screen_ref(struct tsm_screen *con)
{
	if (!con)
		return;

	++con->ref;
}

SHL_EXPORT
void tsm_screen_unref(struct tsm_screen *con)
{
	unsigned int i;

	if (!con || !con->ref || --con->ref)
		return;

	llog_debug(con, "destroying screen");
	tsm_screen_clear_sb(con);

	for (i = 0; i < con->line_num; ++i) {
		line_free(con, con->main_lines[i]);
		line_free(con, con->alt_lines[i]);
	}
	free(con->main_lines);
	free(con->alt_lines);
	free(con->tab_ruler);
	tsm_symbol_table_unref(con->sym_table);
	free(con);
}

void tsm_screen_set_opts(struct tsm_screen *scr, unsigned int opts)
{
	if (!scr || !opts)
		return;

	scr->opts |= opts;
}

void tsm_screen_reset_opts(struct tsm_screen *scr, unsigned int opts)
{
	if (!scr || !opts)
		return;

	scr->opts &= ~opts;
}

unsigned int tsm_screen_get_opts(struct tsm_screen *scr)
{
	if (!scr)
		return 0;

	return scr->opts;
}

SHL_EXPORT
unsigned int tsm_screen_get_width(struct tsm_screen *con)
{
	if (!con)
		return 0;

	return con->size_x;
}

SHL_EXPORT
unsigned int tsm_screen_get_height(struct tsm_screen *con)
{
	if (!con)
		return 0;

	return con->size_y;
}

SHL_EXPORT
int tsm_screen_resize(struct tsm_screen *con, unsigned int x,
		      unsigned int y)
{
	struct line **cache;
	unsigned int i, j, width, diff, start, last;
	int ret;
	bool *tab_ruler;

	if (!con || !x || !y)
		return -EINVAL;

	if (con->size_x == x && con->size_y == y)
		return 0;

	/* First make sure the line buffer is big enough for our new screen.
	 * That is, allocate all new lines and make sure each line has enough
	 * cells to hold the new screen or the current screen. If we fail, we
	 * can safely return -ENOMEM and the buffer is still valid. We must
	 * allocate the new lines to at least the same size as the current
	 * lines. Otherwise, if this function fails in later turns, we will have
	 * invalid lines in the buffer. */
	if (y > con->line_num) {
		/* resize main buffer */
		cache = realloc(con->main_lines, sizeof(struct line*) * y);
		if (!cache)
			return -ENOMEM;

		if (con->lines == con->main_lines)
			con->lines = cache;
		con->main_lines = cache;

		/* resize alt buffer */
		cache = realloc(con->alt_lines, sizeof(struct line*) * y);
		if (!cache)
			return -ENOMEM;

		if (con->lines == con->alt_lines)
			con->lines = cache;
		con->alt_lines = cache;

		/* allocate new lines */
		if (x > con->size_x)
			width = x;
		else
			width = con->size_x;

		while (con->line_num < y) {
			ret = line_new(con, &con->main_lines[con->line_num],
				       width);
			if (ret)
				return ret;

			ret = line_new(con, &con->alt_lines[con->line_num],
				       width);
			if (ret) {
				line_free(con, con->main_lines[con->line_num]);
				return ret;
			}

			++con->line_num;
		}
	}

	/* Resize all lines in the buffer if we increase screen width. This
	 * will guarantee that all lines are big enough so we can resize the
	 * buffer without reallocating them later. */
	if (x > con->size_x) {
		tab_ruler = realloc(con->tab_ruler, sizeof(bool) * x);
		if (!tab_ruler)
			return -ENOMEM;
		con->tab_ruler = tab_ruler;

		for (i = 0; i < con->line_num; ++i) {
			ret = line_resize(con, con->main_lines[i], x);
			if (ret)
				return ret;
			ret = line_resize(con, con->alt_lines[i], x);
			if (ret)
				return ret;
		}
	}

	screen_inc_age(con);

	/* clear expansion/padding area */
	start = x;
	if (x > con->size_x)
		start = con->size_x;
	for (j = 0; j < con->line_num; ++j) {
		if (j >= con->size_y) {
			line_forget_tag(con, con->main_lines[j]);
			line_forget_tag(con, con->alt_lines[j]);
		}
		/* main-lines may go into SB, so clear all cells */
		i = 0;
		if (j < con->size_y)
			i = start;

		for ( ; i < con->main_lines[j]->size; ++i)
			screen_cell_init_generic(con, &con->main_lines[j]->cells[i],
				&con->def_attr_main);

		/* alt-lines never go into SB, only clear visible cells */
		i = 0;
		if (j < con->size_y)
			i = con->size_x;

		for ( ; i < x; ++i)
			screen_cell_init(con, &con->alt_lines[j]->cells[i]);
	}

	/* xterm destroys margins on resize, so do we */
	con->margin_top = 0;
	con->margin_bottom = con->size_y - 1;

	/* reset tabs */
	for (i = 0; i < x; ++i) {
		if (i % 8 == 0)
			con->tab_ruler[i] = true;
		else
			con->tab_ruler[i] = false;
	}

	/* We need to adjust x-size first as screen_scroll_up() and friends may
	 * have to reallocate lines. The y-size is adjusted after them to avoid
	 * missing lines when shrinking y-size.
	 * We need to carefully look for the functions that we call here as they
	 * have stronger invariants as when called normally. */

	con->size_x = x;
	if (con->cursor_x >= con->size_x)
		move_cursor(con, con->size_x - 1, con->cursor_y);

	/* scroll buffer if screen height shrinks */
	if (y < con->size_y) {
		diff = con->size_y - y;
		if (con->resize_keep_top &&
		    !(con->flags & TSM_SCREEN_ALTERNATE)) {
			/* Like ConPTY: the blank rows at the bottom go first.
			 * Only the rows that would push text or the cursor off
			 * the screen move to the scrollback. */
			last = con->cursor_y;
			for (j = con->size_y; j > con->cursor_y + 1; --j) {
				if (!line_is_blank(con->lines[j - 1])) {
					last = j - 1;
					break;
				}
			}
			if (last >= y) {
				diff = last - y + 1;
				tsm_screen_scroll_up(con, diff);
				if (con->cursor_y > diff)
					move_cursor(con, con->cursor_x, con->cursor_y - diff);
				else
					move_cursor(con, con->cursor_x, 0);
			}
		} else if (shl_dlist_empty(&con->sb.list) || (con->flags & TSM_SCREEN_ALTERNATE)) {
			/* If there is nothing in the scrollback buffer,
			 * Only scroll up if the cursor would go off-screen */
			if (con->cursor_y >= y) {
				diff = con->cursor_y - y + 1;
				tsm_screen_scroll_up(con, diff);
				move_cursor(con, con->cursor_x, y - 1);
			}
		} else {
			tsm_screen_scroll_up(con, diff);
			if (con->cursor_y > diff)
				move_cursor(con, con->cursor_x, con->cursor_y - diff);
			else
			 	move_cursor(con, con->cursor_x, 0);
		}
	} else if (y > con->size_y) {
		diff = y - con->size_y;
		if (diff > con->sb.count)
			diff = con->sb.count;
		/*
		 * When increasing the terminal number of rows, we can move some
		 * lines from the scrollback buffer to the main buffer.
		 */
		/* With resize_keep_top the new rows are added at the bottom,
		 * like ConPTY does: lines in the scrollback stay there. */
		if (diff && !(con->flags & TSM_SCREEN_ALTERNATE) &&
		    !con->resize_keep_top) {
			con->size_y = y;
			con->margin_bottom = con->size_y - 1;
			tsm_screen_scroll_down(con, diff);
			remove_from_sb(con, diff);
			move_cursor(con, con->cursor_x, con->cursor_y + diff);
		}
	}

	con->size_y = y;
	/* Rows hidden by a shrink can be reused on a later expansion. Their
	 * previous graphics must not reappear when that happens. */
	for (j = y; j < con->line_num; ++j) {
		line_forget_tag(con, con->main_lines[j]);
		line_forget_tag(con, con->alt_lines[j]);
	}
	con->margin_bottom = con->size_y - 1;
	if (con->cursor_y >= con->size_y)
		move_cursor(con, con->cursor_x, con->size_y - 1);

	return 0;
}

SHL_EXPORT
int tsm_screen_set_margins(struct tsm_screen *con,
			       unsigned int top, unsigned int bottom)
{
	unsigned int upper, lower;

	if (!con)
		return -EINVAL;

	if (!top)
		top = 1;

	if (bottom <= top) {
		upper = 0;
		lower = con->size_y - 1;
	} else if (bottom > con->size_y) {
		upper = 0;
		lower = con->size_y - 1;
	} else {
		upper = top - 1;
		lower = bottom - 1;
	}

	con->margin_top = upper;
	con->margin_bottom = lower;
	return 0;
}

SHL_EXPORT
void tsm_screen_set_resize_keep_top(struct tsm_screen *con, bool keep)
{
	if (!con)
		return;

	con->resize_keep_top = keep;
}

/* set maximum scrollback buffer size in number of lines*/
SHL_EXPORT
void tsm_screen_set_max_sb(struct tsm_screen *con,
			       unsigned int max)
{
	struct line *line;

	if (!con)
		return;

	// Don't allow only one line in the scrollback buffer, this simplifies
	// the code, and is not a useful usecase.
	if (max == 1)
		max = 2;

	screen_inc_age(con);
	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	while (con->sb.count > max) {
		line = shl_dlist_first(&con->sb.list, struct line, list);
		shl_dlist_unlink(&line->list);
		--con->sb.count;
		++con->sb.evict_count;

		/* We treat fixed/unfixed position the same here because we
		 * remove lines from the TOP of the scrollback buffer. */
		if (con->sb.pos == line)
			con->sb.pos = shl_dlist_first(&con->sb.list, struct line, list);

		clear_selection_on_line(con, line);
		line_free(con, line);
	}
	con->sb.max = max;
}

/* clear scrollback buffer */
SHL_EXPORT
void tsm_screen_clear_sb(struct tsm_screen *con)
{
	struct shl_dlist *iter, *safe;
	struct line *tmp;

	if (!con)
		return;

	screen_inc_age(con);
	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	if (con->sel_active) {
		if (con->sel_start.line && is_in_scrollback(&con->sel_start))
			con->sel_start.line = NULL;
		if (con->sel_end.line && is_in_scrollback(&con->sel_end)) 
			con->sel_end.line = NULL;
	}
	shl_dlist_for_each_safe(iter, safe, &con->sb.list) {
		tmp = shl_dlist_entry(iter, struct line, list);
		shl_dlist_unlink(&tmp->list);
		line_free(con, tmp);
	}
	con->sb.evict_count += con->sb.count;
	con->sb.count = 0;
	con->sb.pos = NULL;
	con->sb.pos_num = 0;
}

SHL_EXPORT
void tsm_screen_set_row_erase_cb(struct tsm_screen *con,
				tsm_screen_row_erase_cb cb, void *data)
{
	con->row_erase_cb = cb;
	con->row_erase_data = data;
}

SHL_EXPORT
uint64_t tsm_screen_tag_row(struct tsm_screen *con, unsigned int row)
{
	struct line *line;

	if (row >= con->size_y)
		return 0;
	line = con->lines[row];
	if (!line->tag)
		line->tag = ++con->last_row_tag;
	return line->tag;
}

static struct shl_dlist *screen_scrollback_at(struct tsm_screen *con,
					    unsigned int start)
{
	struct shl_dlist *iter = &con->sb.list;
	unsigned int i, sb = con->sb.count;

	if (start < sb) {
		if (start < sb / 2) {
			for (i = 0, iter = iter->next; i < start; ++i)
				iter = iter->next;
		} else {
			for (i = sb - 1, iter = iter->prev; i > start; --i)
				iter = iter->prev;
		}
	}
	return iter;
}

SHL_EXPORT
void tsm_screen_get_row_tags(struct tsm_screen *con, unsigned int start,
			     unsigned int count, uint64_t *out)
{
	struct shl_dlist *iter = screen_scrollback_at(con, start);
	unsigned int i, sb = con->sb.count;

	for (i = 0; i < count; ++i, ++start) {
		if (start < sb) {
			out[i] = shl_dlist_entry(iter, struct line, list)->tag;
			iter = iter->next;
		} else {
			out[i] = start - sb < con->size_y ?
				con->lines[start - sb]->tag : 0;
		}
	}
}

SHL_EXPORT
void tsm_screen_visit_kitty_placeholders(struct tsm_screen *con,
	unsigned int start, unsigned int count,
	tsm_screen_kitty_placeholder_cb cb, void *data)
{
	struct shl_dlist *iter = screen_scrollback_at(con, start);
	unsigned int row, col, sb = con->sb.count;

	for (row = 0; row < count; ++row, ++start) {
		const struct line *line;

		if (start < sb) {
			line = shl_dlist_entry(iter, struct line, list);
			iter = iter->next;
		} else if (start - sb < con->size_y) {
			line = con->lines[start - sb];
		} else {
			break;
		}
		for (col = 0; col < line->size && col < con->size_x; ++col) {
			const struct cell *cell = &line->cells[col];
			if (cell->ch == TSM_KITTY_PLACEHOLDER)
				cb(col, row, &cell->attr, data);
		}
	}
}

SHL_EXPORT
void tsm_screen_sb_up(struct tsm_screen *con, unsigned int num)
{
	struct line *prev;

	if (!con || !num)
		return;

	screen_inc_age(con);
	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	if (shl_dlist_empty(&con->sb.list))
		return;

	while (num--) {
		if (con->sb.pos) {
			if (con->sb.pos_num == 0)
				return;

			prev = shl_dlist_prev(con->sb.pos, &con->sb.list, list);
			if (!prev) {
				llog_error(con, "prev is NULL, con->sb.pos_num: %d con->sb.count: %d",
					   con->sb.pos_num, con->sb.count);
				return;
			}
			--con->sb.pos_num;
			con->sb.pos = prev;
		} else {
			con->sb.pos = shl_dlist_last(&con->sb.list, struct line, list);
			con->sb.pos_num = con->sb.count - 1;
		}
	}
}

SHL_EXPORT
void tsm_screen_sb_down(struct tsm_screen *con, unsigned int num)
{
	if (!con || !num)
		return;

	screen_inc_age(con);
	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	while (num-- && con->sb.pos && con->sb.pos_num < con->sb.count) {
			con->sb.pos = shl_dlist_next(con->sb.pos, &con->sb.list, list);
			++con->sb.pos_num;
	}
	if (con->sb.pos_num == con->sb.count)
		con->sb.pos = NULL;
}

SHL_EXPORT
void tsm_screen_sb_page_up(struct tsm_screen *con, unsigned int num)
{
	if (!con || !num)
		return;

	screen_inc_age(con);
	tsm_screen_sb_up(con, num * con->size_y);
}

SHL_EXPORT
void tsm_screen_sb_page_down(struct tsm_screen *con, unsigned int num)
{
	if (!con || !num)
		return;

	screen_inc_age(con);
	tsm_screen_sb_down(con, num * con->size_y);
}

SHL_EXPORT
void tsm_screen_sb_reset(struct tsm_screen *con)
{
	if (!con || !con->sb.pos)
		return;

	screen_inc_age(con);
	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	con->sb.pos = NULL;
	con->sb.pos_num = con->sb.count;
}

unsigned int tsm_screen_sb_get_line_count(struct tsm_screen *con)
{
	if (!con) {
		return 0;
	}

	return con->sb.count;
}

unsigned int tsm_screen_sb_get_line_pos(struct tsm_screen *con)
{
	if (!con) {
		return 0;
	}

	return con->sb.pos_num;
}

uint64_t tsm_screen_sb_get_evict_count(struct tsm_screen *con)
{
	if (!con) {
		return 0;
	}

	return con->sb.evict_count;
}

int tsm_screen_sb_get_line_cells(struct tsm_screen *con,
				 unsigned int line_idx,
				 struct tsm_screen_cell *out,
				 unsigned int *out_len,
				 unsigned int max_cells)
{
	struct line *line;
	struct shl_dlist *iter;
	unsigned int i, count;

	if (!con || !out || !out_len || max_cells == 0)
		return -EINVAL;

	if (line_idx >= con->sb.count)
		return -EINVAL;

	/* Walk the scrollback list to the requested index.
	 * Index 0 is the oldest line (head of the list). */
	i = 0;
	line = NULL;
	shl_dlist_for_each(iter, &con->sb.list) {
		if (i == line_idx) {
			line = shl_dlist_entry(iter, struct line, list);
			break;
		}
		++i;
	}

	if (!line)
		return -EINVAL;

	count = line->size < max_cells ? line->size : max_cells;
	for (i = 0; i < count; ++i) {
		const uint32_t *ch;
		size_t len;

		ch = tsm_symbol_get(con->sym_table, &line->cells[i].ch, &len);
		out[i].ch = (len > 0) ? ch[0] : 0;
		out[i].width = line->cells[i].width;
		memcpy(&out[i].attr, &line->cells[i].attr,
		       sizeof(struct tsm_screen_attr));
	}

	*out_len = count;
	return 0;
}

int tsm_screen_sb_get_lines(struct tsm_screen *con,
			    unsigned int start_idx,
			    unsigned int count,
			    struct tsm_screen_cell *out,
			    unsigned int *out_lens,
			    unsigned int max_cols)
{
	struct shl_dlist *iter;
	struct line *line;
	unsigned int i, j, n, cell_count;

	if (!con || !out || !out_lens || count == 0 || max_cols == 0)
		return -EINVAL;

	if (start_idx >= con->sb.count)
		return -EINVAL;

	if (start_idx + count > con->sb.count)
		count = con->sb.count - start_idx;

	/* Walk to start_idx from whichever end is closer */
	if (start_idx < con->sb.count / 2) {
		/* Walk forward from head */
		i = 0;
		iter = con->sb.list.next;
		while (i < start_idx && iter != &con->sb.list) {
			iter = iter->next;
			++i;
		}
	} else {
		/* Walk backward from tail */
		i = con->sb.count - 1;
		iter = con->sb.list.prev;
		while (i > start_idx && iter != &con->sb.list) {
			iter = iter->prev;
			--i;
		}
	}

	/* Read count consecutive lines */
	for (n = 0; n < count && iter != &con->sb.list; ++n, iter = iter->next) {
		line = shl_dlist_entry(iter, struct line, list);
		cell_count = line->size < max_cols ? line->size : max_cols;

		for (j = 0; j < cell_count; ++j) {
			const uint32_t *ch;
			size_t len;
			unsigned int offset = n * max_cols + j;

			ch = tsm_symbol_get(con->sym_table,
					    &line->cells[j].ch, &len);
			out[offset].ch = (len > 0) ? ch[0] : 0;
			out[offset].width = line->cells[j].width;
			memcpy(&out[offset].attr, &line->cells[j].attr,
			       sizeof(struct tsm_screen_attr));
		}

		out_lens[n] = cell_count;
	}

	return 0;
}

SHL_EXPORT
void tsm_screen_set_def_attr(struct tsm_screen *con,
				 const struct tsm_screen_attr *attr)
{
	if (!con || !attr)
		return;
	memcpy(&con->def_attr, attr, sizeof(*attr));
	if (!(con->flags & TSM_SCREEN_ALTERNATE))
		memcpy(&con->def_attr_main, attr, sizeof(*attr));
}

SHL_EXPORT
void tsm_screen_reset(struct tsm_screen *con)
{
	unsigned int i;

	if (!con)
		return;

	screen_inc_age(con);
	con->age = con->age_cnt;

	con->flags = 0;
	con->margin_top = 0;
	con->margin_bottom = con->size_y - 1;
	con->lines = con->main_lines;

	for (i = 0; i < con->size_x; ++i) {
		if (i % 8 == 0)
			con->tab_ruler[i] = true;
		else
			con->tab_ruler[i] = false;
	}
	tsm_screen_selection_reset(con);
	reset_scrollback_position(con);
}

SHL_EXPORT
void tsm_screen_set_flags(struct tsm_screen *con, unsigned int flags)
{
	unsigned int old;
	struct cell *c;

	if (!con || !flags)
		return;

	screen_inc_age(con);

	old = con->flags;
	con->flags |= flags;

	if (!(old & TSM_SCREEN_ALTERNATE) && (flags & TSM_SCREEN_ALTERNATE)) {
		con->age = con->age_cnt;
		con->lines = con->alt_lines;
		tsm_screen_selection_reset(con);
		reset_scrollback_position(con);

		/* save attributes of main screen when we switch to alt screen */
		memcpy(&con->def_attr_main, &con->def_attr, sizeof(con->def_attr));
	}

	if (!(old & TSM_SCREEN_HIDE_CURSOR) &&
	    (flags & TSM_SCREEN_HIDE_CURSOR)) {
		c = get_cursor_cell(con);
		c->age = con->age_cnt;
	}

	if (!(old & TSM_SCREEN_INVERSE) && (flags & TSM_SCREEN_INVERSE))
		con->age = con->age_cnt;
}

SHL_EXPORT
void tsm_screen_reset_flags(struct tsm_screen *con, unsigned int flags)
{
	unsigned int old;
	struct cell *c;

	if (!con || !flags)
		return;

	screen_inc_age(con);

	old = con->flags;
	con->flags &= ~flags;

	if ((old & TSM_SCREEN_ALTERNATE) && (flags & TSM_SCREEN_ALTERNATE)) {
		con->age = con->age_cnt;
		con->lines = con->main_lines;
		tsm_screen_selection_reset(con);
		reset_scrollback_position(con);
	}

	if ((old & TSM_SCREEN_HIDE_CURSOR) &&
	    (flags & TSM_SCREEN_HIDE_CURSOR)) {
		c = get_cursor_cell(con);
		c->age = con->age_cnt;
	}

	if ((old & TSM_SCREEN_INVERSE) && (flags & TSM_SCREEN_INVERSE))
		con->age = con->age_cnt;
}

SHL_EXPORT
unsigned int tsm_screen_get_flags(struct tsm_screen *con)
{
	if (!con)
		return 0;

	return con->flags;
}

SHL_EXPORT
unsigned int tsm_screen_get_cursor_x(struct tsm_screen *con)
{
	if (!con)
		return 0;

	return con->cursor_x;
}

SHL_EXPORT
unsigned int tsm_screen_get_cursor_y(struct tsm_screen *con)
{
	if (!con)
		return 0;

	return con->cursor_y;
}

SHL_EXPORT
void tsm_screen_set_tabstop(struct tsm_screen *con)
{
	if (!con || con->cursor_x >= con->size_x)
		return;

	con->tab_ruler[con->cursor_x] = true;
}

SHL_EXPORT
void tsm_screen_reset_tabstop(struct tsm_screen *con)
{
	if (!con || con->cursor_x >= con->size_x)
		return;

	con->tab_ruler[con->cursor_x] = false;
}

SHL_EXPORT
void tsm_screen_reset_all_tabstops(struct tsm_screen *con)
{
	unsigned int i;

	if (!con)
		return;

	for (i = 0; i < con->size_x; ++i)
		con->tab_ruler[i] = false;
}

/* Row and column diacritics in protocol order, derived from Unicode 6.0.0.
 * https://github.com/kovidgoyal/kitty/blob/master/gen/rowcolumn-diacritics.txt */
static const uint32_t kitty_diacritics[] = {
	0x0305, 0x030d, 0x030e, 0x0310, 0x0312, 0x033d, 0x033e, 0x033f,
	0x0346, 0x034a, 0x034b, 0x034c, 0x0350, 0x0351, 0x0352, 0x0357,
	0x035b, 0x0363, 0x0364, 0x0365, 0x0366, 0x0367, 0x0368, 0x0369,
	0x036a, 0x036b, 0x036c, 0x036d, 0x036e, 0x036f, 0x0483, 0x0484,
	0x0485, 0x0486, 0x0487, 0x0592, 0x0593, 0x0594, 0x0595, 0x0597,
	0x0598, 0x0599, 0x059c, 0x059d, 0x059e, 0x059f, 0x05a0, 0x05a1,
	0x05a8, 0x05a9, 0x05ab, 0x05ac, 0x05af, 0x05c4, 0x0610, 0x0611,
	0x0612, 0x0613, 0x0614, 0x0615, 0x0616, 0x0617, 0x0657, 0x0658,
	0x0659, 0x065a, 0x065b, 0x065d, 0x065e, 0x06d6, 0x06d7, 0x06d8,
	0x06d9, 0x06da, 0x06db, 0x06dc, 0x06df, 0x06e0, 0x06e1, 0x06e2,
	0x06e4, 0x06e7, 0x06e8, 0x06eb, 0x06ec, 0x0730, 0x0732, 0x0733,
	0x0735, 0x0736, 0x073a, 0x073d, 0x073f, 0x0740, 0x0741, 0x0743,
	0x0745, 0x0747, 0x0749, 0x074a, 0x07eb, 0x07ec, 0x07ed, 0x07ee,
	0x07ef, 0x07f0, 0x07f1, 0x07f3, 0x0816, 0x0817, 0x0818, 0x0819,
	0x081b, 0x081c, 0x081d, 0x081e, 0x081f, 0x0820, 0x0821, 0x0822,
	0x0823, 0x0825, 0x0826, 0x0827, 0x0829, 0x082a, 0x082b, 0x082c,
	0x082d, 0x0951, 0x0953, 0x0954, 0x0f82, 0x0f83, 0x0f86, 0x0f87,
	0x135d, 0x135e, 0x135f, 0x17dd, 0x193a, 0x1a17, 0x1a75, 0x1a76,
	0x1a77, 0x1a78, 0x1a79, 0x1a7a, 0x1a7b, 0x1a7c, 0x1b6b, 0x1b6d,
	0x1b6e, 0x1b6f, 0x1b70, 0x1b71, 0x1b72, 0x1b73, 0x1cd0, 0x1cd1,
	0x1cd2, 0x1cda, 0x1cdb, 0x1ce0, 0x1dc0, 0x1dc1, 0x1dc3, 0x1dc4,
	0x1dc5, 0x1dc6, 0x1dc7, 0x1dc8, 0x1dc9, 0x1dcb, 0x1dcc, 0x1dd1,
	0x1dd2, 0x1dd3, 0x1dd4, 0x1dd5, 0x1dd6, 0x1dd7, 0x1dd8, 0x1dd9,
	0x1dda, 0x1ddb, 0x1ddc, 0x1ddd, 0x1dde, 0x1ddf, 0x1de0, 0x1de1,
	0x1de2, 0x1de3, 0x1de4, 0x1de5, 0x1de6, 0x1dfe, 0x20d0, 0x20d1,
	0x20d4, 0x20d5, 0x20d6, 0x20d7, 0x20db, 0x20dc, 0x20e1, 0x20e7,
	0x20e9, 0x20f0, 0x2cef, 0x2cf0, 0x2cf1, 0x2de0, 0x2de1, 0x2de2,
	0x2de3, 0x2de4, 0x2de5, 0x2de6, 0x2de7, 0x2de8, 0x2de9, 0x2dea,
	0x2deb, 0x2dec, 0x2ded, 0x2dee, 0x2def, 0x2df0, 0x2df1, 0x2df2,
	0x2df3, 0x2df4, 0x2df5, 0x2df6, 0x2df7, 0x2df8, 0x2df9, 0x2dfa,
	0x2dfb, 0x2dfc, 0x2dfd, 0x2dfe, 0x2dff, 0xa66f, 0xa67c, 0xa67d,
	0xa6f0, 0xa6f1, 0xa8e0, 0xa8e1, 0xa8e2, 0xa8e3, 0xa8e4, 0xa8e5,
	0xa8e6, 0xa8e7, 0xa8e8, 0xa8e9, 0xa8ea, 0xa8eb, 0xa8ec, 0xa8ed,
	0xa8ee, 0xa8ef, 0xa8f0, 0xa8f1, 0xaab0, 0xaab2, 0xaab3, 0xaab7,
	0xaab8, 0xaabe, 0xaabf, 0xaac1, 0xfe20, 0xfe21, 0xfe22, 0xfe23,
	0xfe24, 0xfe25, 0xfe26, 0x10a0f, 0x10a38, 0x1d185, 0x1d186, 0x1d187,
	0x1d188, 0x1d189, 0x1d1aa, 0x1d1ab, 0x1d1ac, 0x1d1ad, 0x1d242, 0x1d243,
	0x1d244,
};

static void screen_add_kitty_mark(struct tsm_screen *con, struct cell *cell,
				 tsm_symbol_t ch)
{
	unsigned int first = 0;
	unsigned int end = sizeof(kitty_diacritics) / sizeof(*kitty_diacritics);
	unsigned int shift = 0;
	const unsigned int mask = (1u << TSM_KITTY_MARK_BITS) - 1;

	while (shift < 3 * TSM_KITTY_MARK_BITS &&
	       ((cell->attr.kitty_marks >> shift) & mask))
		shift += TSM_KITTY_MARK_BITS;
	if (shift == 3 * TSM_KITTY_MARK_BITS)
		return;

	while (first < end) {
		unsigned int middle = first + (end - first) / 2;
		if (kitty_diacritics[middle] < ch) {
			first = middle + 1;
		} else if (kitty_diacritics[middle] > ch) {
			end = middle;
		} else {
			screen_inc_age(con);
			cell->attr.kitty_marks |= (middle + 1) << shift;
			cell->age = con->age_cnt;
			return;
		}
	}
}

/* Return true if the codepoint is an emoji candidate that becomes wide when
 * followed by VS16 (U+FE0F). This covers Misc Symbols, Dingbats, Transport,
 * and all Supplemental Pictographic blocks. */
static bool is_emoji_candidate(uint32_t ucs4)
{
	return (ucs4 >= 0x2600 && ucs4 <= 0x27BF) ||
	       (ucs4 >= 0x2B50 && ucs4 <= 0x2B55) ||
	       (ucs4 >= 0x1F000 && ucs4 <= 0x1FFFF);
}

SHL_EXPORT
void tsm_screen_write(struct tsm_screen *con, tsm_symbol_t ch,
			  const struct tsm_screen_attr *attr)
{
	unsigned int last, len;

	if (!con)
		return;

	len = tsm_symbol_get_width(con->sym_table, ch);
	if (!len) {
		if (con->cursor_x > 0 && con->cursor_x <= con->size_x &&
		    con->cursor_y < con->size_y) {
			struct cell *prev = &con->lines[con->cursor_y]->cells[con->cursor_x - 1];
			if (prev->ch == TSM_KITTY_PLACEHOLDER) {
				screen_add_kitty_mark(con, prev, ch);
				return;
			}
		}
		/* VS16 (U+FE0F) triggers emoji presentation: expand the
		 * preceding cell to width 2 if it is an emoji candidate. */
		if (ch == 0xFE0F && con->cursor_x > 0 &&
		    con->cursor_y < con->size_y) {
			struct line *line = con->lines[con->cursor_y];
			unsigned int prev_x = con->cursor_x - 1;
			struct cell *prev = &line->cells[prev_x];
			if (prev->width == 1 && is_emoji_candidate(prev->ch) &&
			    prev_x + 1 < con->size_x) {
				screen_inc_age(con);
				screen_break_wide(con, line, prev_x + 1, &prev->attr);
				prev->width = 2;
				prev->age = con->age_cnt;
				/* Turn the next cell into a filler owned by the
				 * emoji: same attributes, no symbol of its own. */
				line->cells[prev_x + 1].ch = 0;
				line->cells[prev_x + 1].width = 0;
				line->cells[prev_x + 1].age = con->age_cnt;
				memcpy(&line->cells[prev_x + 1].attr, &prev->attr,
				       sizeof(prev->attr));
				move_cursor(con, con->cursor_x + 1,
					    con->cursor_y);
			}
		}
		return;
	}

	screen_inc_age(con);

	if (con->cursor_y <= con->margin_bottom ||
	    con->cursor_y >= con->size_y)
		last = con->margin_bottom;
	else
		last = con->size_y - 1;

	if (con->cursor_x >= con->size_x) {
		if (con->flags & TSM_SCREEN_AUTO_WRAP)
			move_cursor(con, 0, con->cursor_y + 1);
		else
			move_cursor(con, con->size_x - 1, con->cursor_y);
	}

	if (con->cursor_y > last) {
		move_cursor(con, con->cursor_x, last);
		screen_scroll_up(con, 1);
	}

	screen_write(con, con->cursor_x, con->cursor_y, ch, len, attr);
	move_cursor(con, con->cursor_x + len, con->cursor_y);
}

void tsm_screen_write_ascii(struct tsm_screen *con, const char *s, size_t len,
			    const struct tsm_screen_attr *attr)
{
	unsigned int last, n, i;
	struct line *line;
	struct cell *cell;

	if (!con)
		return;

	/* Insert mode shifts the rest of the line: use the general path. */
	if (con->flags & TSM_SCREEN_INSERT_MODE) {
		for (; len; ++s, --len)
			tsm_screen_write(con, (unsigned char)*s, attr);
		return;
	}

	screen_inc_age(con);

	while (len) {
		/* Wrap and scroll exactly like tsm_screen_write(). */
		if (con->cursor_y <= con->margin_bottom ||
		    con->cursor_y >= con->size_y)
			last = con->margin_bottom;
		else
			last = con->size_y - 1;

		if (con->cursor_x >= con->size_x) {
			if (con->flags & TSM_SCREEN_AUTO_WRAP)
				move_cursor(con, 0, con->cursor_y + 1);
			else
				move_cursor(con, con->size_x - 1, con->cursor_y);
		}

		if (con->cursor_y > last) {
			move_cursor(con, con->cursor_x, last);
			screen_scroll_up(con, 1);
		}

		/* The cursor is on the screen now: write up to the end of the
		 * line. ASCII has width 1. */
		line = con->lines[con->cursor_y];
		n = con->size_x - con->cursor_x;
		if (n > len)
			n = len;

		cell = &line->cells[con->cursor_x];
		for (i = 0; i < n; ++i, ++cell) {
			/* Only a cell that is part of a wide character needs
			 * the cleanup. */
			if (cell->width != 1)
				screen_break_wide(con, line, con->cursor_x + i,
						  attr);
			cell->age = con->age_cnt;
			cell->ch = (unsigned char)s[i];
			cell->width = 1;
			memcpy(&cell->attr, attr, sizeof(*attr));
		}

		move_cursor(con, con->cursor_x + n, con->cursor_y);
		s += n;
		len -= n;
	}
}

SHL_EXPORT
void tsm_screen_newline(struct tsm_screen *con)
{
	if (!con)
		return;

	screen_inc_age(con);

	tsm_screen_move_down(con, 1, true);
	tsm_screen_move_line_home(con);
}

SHL_EXPORT
void tsm_screen_scroll_up(struct tsm_screen *con, unsigned int num)
{
	if (!con || !num)
		return;

	screen_inc_age(con);

	screen_scroll_up(con, num);
}

SHL_EXPORT
void tsm_screen_scroll_down(struct tsm_screen *con, unsigned int num)
{
	if (!con || !num)
		return;

	screen_inc_age(con);

	screen_scroll_down(con, num);
}

SHL_EXPORT
void tsm_screen_move_to(struct tsm_screen *con, unsigned int x,
			    unsigned int y)
{
	unsigned int last;

	if (!con)
		return;

	screen_inc_age(con);

	if (con->flags & TSM_SCREEN_REL_ORIGIN)
		last = con->margin_bottom;
	else
		last = con->size_y - 1;

	x = to_abs_x(con, x);
	if (x >= con->size_x)
		x = con->size_x - 1;

	y = to_abs_y(con, y);
	if (y > last)
		y = last;

	move_cursor(con, x, y);
}

SHL_EXPORT
void tsm_screen_move_up(struct tsm_screen *con, unsigned int num,
			    bool scroll)
{
	unsigned int diff, size;

	if (!con || !num)
		return;

	screen_inc_age(con);

	if (con->cursor_y >= con->margin_top)
		size = con->margin_top;
	else
		size = 0;

	diff = con->cursor_y - size;
	if (num > diff) {
		num -= diff;
		if (scroll)
			screen_scroll_down(con, num);
		move_cursor(con, con->cursor_x, size);
	} else {
		move_cursor(con, con->cursor_x, con->cursor_y - num);
	}
}

SHL_EXPORT
void tsm_screen_move_down(struct tsm_screen *con, unsigned int num,
			      bool scroll)
{
	unsigned int diff, size;

	if (!con || !num)
		return;

	screen_inc_age(con);

	if (con->cursor_y <= con->margin_bottom)
		size = con->margin_bottom + 1;
	else
		size = con->size_y;

	diff = size - con->cursor_y - 1;
	if (num > diff) {
		num -= diff;
		if (scroll)
			screen_scroll_up(con, num);
		move_cursor(con, con->cursor_x, size - 1);
	} else {
		move_cursor(con, con->cursor_x, con->cursor_y + num);
	}
}

SHL_EXPORT
void tsm_screen_move_left(struct tsm_screen *con, unsigned int num)
{
	unsigned int x;

	if (!con || !num)
		return;

	screen_inc_age(con);

	if (num > con->size_x)
		num = con->size_x;

	x = con->cursor_x;
	if (x >= con->size_x)
		x = con->size_x - 1;

	if (num > x)
		move_cursor(con, 0, con->cursor_y);
	else
		move_cursor(con, x - num, con->cursor_y);
}

SHL_EXPORT
void tsm_screen_move_right(struct tsm_screen *con, unsigned int num)
{
	if (!con || !num)
		return;

	screen_inc_age(con);

	if (num > con->size_x)
		num = con->size_x;

	if (num + con->cursor_x >= con->size_x)
		move_cursor(con, con->size_x - 1, con->cursor_y);
	else
		move_cursor(con, con->cursor_x + num, con->cursor_y);
}

SHL_EXPORT
void tsm_screen_move_line_end(struct tsm_screen *con)
{
	if (!con)
		return;

	screen_inc_age(con);

	move_cursor(con, con->size_x - 1, con->cursor_y);
}

SHL_EXPORT
void tsm_screen_move_line_home(struct tsm_screen *con)
{
	if (!con)
		return;

	screen_inc_age(con);

	move_cursor(con, 0, con->cursor_y);
}

SHL_EXPORT
void tsm_screen_tab_right(struct tsm_screen *con, unsigned int num)
{
	unsigned int i, j, x;

	if (!con || !num)
		return;

	screen_inc_age(con);

	x = con->cursor_x;
	for (i = 0; i < num; ++i) {
		for (j = x + 1; j < con->size_x; ++j) {
			if (con->tab_ruler[j])
				break;
		}

		x = j;
		if (x + 1 >= con->size_x)
			break;
	}

	/* tabs never cause pending new-lines */
	if (x >= con->size_x)
		x = con->size_x - 1;

	move_cursor(con, x, con->cursor_y);
}

SHL_EXPORT
void tsm_screen_tab_left(struct tsm_screen *con, unsigned int num)
{
	unsigned int i, x;
	int j;

	if (!con || !num)
		return;

	screen_inc_age(con);

	x = con->cursor_x;
	for (i = 0; i < num; ++i) {
		for (j = x - 1; j > 0; --j) {
			if (con->tab_ruler[j])
				break;
		}

		if (j <= 0) {
			x = 0;
			break;
		}
		x = j;
	}

	move_cursor(con, x, con->cursor_y);
}

SHL_EXPORT
void tsm_screen_insert_lines(struct tsm_screen *con, unsigned int num)
{
	unsigned int i, j, max;

	if (!con || !num)
		return;

	if (con->cursor_y < con->margin_top ||
	    con->cursor_y > con->margin_bottom)
		return;

	screen_inc_age(con);
	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	max = con->margin_bottom - con->cursor_y + 1;
	if (num > max)
		num = max;

	struct line *cache[num];

	for (i = 0; i < num; ++i) {
		cache[i] = con->lines[con->margin_bottom - i];
		line_forget_tag(con, cache[i]);
		for (j = 0; j < con->size_x; ++j)
			screen_cell_init(con, &cache[i]->cells[j]);
	}

	if (num < max) {
		memmove(&con->lines[con->cursor_y + num],
			&con->lines[con->cursor_y],
			(max - num) * sizeof(struct line*));

		memcpy(&con->lines[con->cursor_y],
		       cache, num * sizeof(struct line*));
	}

	con->cursor_x = 0;
}

SHL_EXPORT
void tsm_screen_delete_lines(struct tsm_screen *con, unsigned int num)
{
	unsigned int i, j, max;

	if (!con || !num)
		return;

	if (con->cursor_y < con->margin_top ||
	    con->cursor_y > con->margin_bottom)
		return;

	screen_inc_age(con);
	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	max = con->margin_bottom - con->cursor_y + 1;
	if (num > max)
		num = max;

	struct line *cache[num];

	for (i = 0; i < num; ++i) {
		cache[i] = con->lines[con->cursor_y + i];
		line_forget_tag(con, cache[i]);
		for (j = 0; j < con->size_x; ++j)
			screen_cell_init(con, &cache[i]->cells[j]);
	}

	if (num < max) {
		memmove(&con->lines[con->cursor_y],
			&con->lines[con->cursor_y + num],
			(max - num) * sizeof(struct line*));

		memcpy(&con->lines[con->cursor_y + (max - num)],
		       cache, num * sizeof(struct line*));
	}

	con->cursor_x = 0;
}

SHL_EXPORT
void tsm_screen_insert_chars(struct tsm_screen *con, unsigned int num)
{
	struct cell *cells;
	unsigned int max, mv, i;

	if (!con || !num || !con->size_y || !con->size_x)
		return;

	screen_inc_age(con);
	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	if (con->cursor_x >= con->size_x)
		con->cursor_x = con->size_x - 1;
	if (con->cursor_y >= con->size_y)
		con->cursor_y = con->size_y - 1;

	max = con->size_x - con->cursor_x;
	if (num > max)
		num = max;
	mv = max - num;

	cells = con->lines[con->cursor_y]->cells;
	if (mv)
		memmove(&cells[con->cursor_x + num],
			&cells[con->cursor_x],
			mv * sizeof(*cells));

	for (i = 0; i < num; ++i)
		screen_cell_init(con, &cells[con->cursor_x + i]);
}

void tsm_screen_repeat_char(struct tsm_screen *con, unsigned int num)
{
	struct cell *cells;
	unsigned int max, i;

	if (!con || !num || !con->size_y || !con->size_x)
		return;

	screen_inc_age(con);
	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	if (con->cursor_x >= con->size_x)
		con->cursor_x = con->size_x - 1;
	if (con->cursor_y >= con->size_y)
		con->cursor_y = con->size_y - 1;

	if (!con->cursor_x)
		return;

	max = con->size_x - con->cursor_x;
	if (num > max)
		num = max;

	cells = con->lines[con->cursor_y]->cells;
	for (i = 0; i < num; i++)
		cells[con->cursor_x + i] = cells[con->cursor_x - 1];
	con->cursor_x += num;
}

SHL_EXPORT
void tsm_screen_delete_chars(struct tsm_screen *con, unsigned int num)
{
	struct cell *cells;
	unsigned int max, mv, i;

	if (!con || !num || !con->size_y || !con->size_x)
		return;

	screen_inc_age(con);
	/* TODO: more sophisticated ageing */
	con->age = con->age_cnt;

	if (con->cursor_x >= con->size_x)
		con->cursor_x = con->size_x - 1;
	if (con->cursor_y >= con->size_y)
		con->cursor_y = con->size_y - 1;

	max = con->size_x - con->cursor_x;
	if (num > max)
		num = max;
	mv = max - num;

	cells = con->lines[con->cursor_y]->cells;
	if (mv)
		memmove(&cells[con->cursor_x],
			&cells[con->cursor_x + num],
			mv * sizeof(*cells));

	for (i = 0; i < num; ++i)
		screen_cell_init(con, &cells[con->cursor_x + mv + i]);
}

SHL_EXPORT
void tsm_screen_erase_cursor(struct tsm_screen *con)
{
	unsigned int x;

	if (!con)
		return;

	screen_inc_age(con);

	if (con->cursor_x >= con->size_x)
		x = con->size_x - 1;
	else
		x = con->cursor_x;

	screen_erase_region(con, x, con->cursor_y, x, con->cursor_y, false);
}

SHL_EXPORT
void tsm_screen_erase_chars(struct tsm_screen *con, unsigned int num)
{
	unsigned int x;

	if (!con || !num)
		return;

	screen_inc_age(con);

	if (con->cursor_x >= con->size_x)
		x = con->size_x - 1;
	else
		x = con->cursor_x;

	screen_erase_region(con, x, con->cursor_y, x + num - 1, con->cursor_y,
			     false);
}

SHL_EXPORT
void tsm_screen_erase_cursor_to_end(struct tsm_screen *con,
				        bool protect)
{
	unsigned int x;

	if (!con)
		return;

	screen_inc_age(con);

	if (con->cursor_x >= con->size_x)
		x = con->size_x - 1;
	else
		x = con->cursor_x;

	screen_erase_region(con, x, con->cursor_y, con->size_x - 1,
			     con->cursor_y, protect);
}

SHL_EXPORT
void tsm_screen_erase_home_to_cursor(struct tsm_screen *con,
					 bool protect)
{
	if (!con)
		return;

	screen_inc_age(con);

	screen_erase_region(con, 0, con->cursor_y, con->cursor_x,
			     con->cursor_y, protect);
}

SHL_EXPORT
void tsm_screen_erase_current_line(struct tsm_screen *con,
				       bool protect)
{
	if (!con)
		return;

	screen_inc_age(con);

	screen_erase_region(con, 0, con->cursor_y, con->size_x - 1,
			     con->cursor_y, protect);
}

SHL_EXPORT
void tsm_screen_erase_screen_to_cursor(struct tsm_screen *con,
					   bool protect)
{
	if (!con)
		return;

	screen_inc_age(con);

	screen_erase_region(con, 0, 0, con->cursor_x, con->cursor_y, protect);
}

SHL_EXPORT
void tsm_screen_erase_cursor_to_screen(struct tsm_screen *con,
					   bool protect)
{
	unsigned int x;

	if (!con)
		return;

	screen_inc_age(con);

	if (con->cursor_x >= con->size_x)
		x = con->size_x - 1;
	else
		x = con->cursor_x;

	screen_erase_region(con, x, con->cursor_y, con->size_x - 1,
			     con->size_y - 1, protect);
}

SHL_EXPORT
void tsm_screen_erase_screen(struct tsm_screen *con, bool protect)
{
	if (!con)
		return;

	screen_inc_age(con);

	if (!protect) {
		unsigned int y;
		for (y = 0; y < con->size_y; ++y)
			line_forget_tag(con, con->lines[y]);
	}
	screen_erase_region(con, 0, 0, con->size_x - 1, con->size_y - 1,
			     protect);
}
