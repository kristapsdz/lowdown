/*
 * Copyright (c) Kristaps Dzonsons <kristaps@bsd.lv>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */
#include "config.h"

#if HAVE_SYS_QUEUE
# include <sys/queue.h>
#endif

#include <assert.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

#include "lowdown.h"
#include "extern.h"
#include "format.h"

/*
 * Node in the stack of nodes in "struct term" for the current line.
 * For example, normal text in italics in a list.  This is required
 * because (for example) when a line is broken, the full stack must be
 * run at both the end and start of the new line.
 *
 * The "lines" holds how many times the node has been output.  This is
 * useful for multi-line displays where only the first line gets special
 * output treatment.
 */
struct tstack {
	const struct lowdown_node *n; /* node in question */
	size_t			   lines; /* times emitted */
};

/*
 * Used for saving per-line statistics when creating tables.
 */
struct table_stats {
	size_t		 *save_cols; /* optional buf for lines' vis */
	size_t		  save_colsz; /* lines' vis buf size */
	size_t		  save_colmax; /* lines' vis max buf size */
};

/*
 * How to style the output on the screen.
 */
struct sty {
	int		 italic; /* italic */
	int		 strike; /* strikethrough */
	int		 bold; /* bold */
	int		 under; /* underline */
	size_t		 bcolour; /* not inherited */
	size_t		 colour; /* not inherited */
	int		 override; /* don't inherit... */
#define	OSTY_UNDER	 0x01 /* underlining */
#define	OSTY_BOLD	 0x02 /* bold */
};

/*
 * The main terminal state-holding structure.  This is strongly tied to
 * what's currently being printed in the rndr_buf() routine.  Thus,
 * directly or indirectly calling rndr_buf() out-of-band, like in
 * formatting tables, should involve saving and subsequently restoring
 * the state.
 */
struct term {
	unsigned int		  opts; /* oflags from lowdown_cfg */
	struct sty		  cursty; /* current style being output */
	size_t			  col; /* output column from zero */
	size_t			  lastspace; /* for maxvis, last space col */
	size_t			  lastspacepos; /* byte offs of lastspace */
	const struct lowdown_node*lastspacen; /* node at lastspace */
	size_t			  maxvis; /* max visible word in last */
	struct table_stats	 *table_stats; /* NULL if not collecting */
	ssize_t			  last_blank; /* \n preceding or -1 (start) */
	struct tstack		 *stack; /* stack of nodes */
	size_t			  stackmax; /* size of stack */
	size_t			  stackoffs; /* sub-stack start (tables) */
	size_t			  stackpos; /* position in stack */
	size_t			  width; /* soft width of content */
	size_t			  hmargin; /* left of content */
	size_t			  hpadding; /* left of content */
	size_t			  vmargin; /* before/after content */
	struct lowdown_buf	 *tmp; /* for temporary allocations */
	wchar_t			 *buf; /* buffer for counting wchar */
	size_t			  bufsz; /* size of buf */
	struct lowdown_buf	**foots; /* footnotes */
	size_t			  footsz; /* footnotes size  */
	int			  footoff; /* don't collect (tables) */
	struct lowdown_metaq	  metaq; /* metadata */
	const struct lowdown_node*in_link; /* in an OSC8 hyperlink */
};

/*
 * Prefixes to put before each line.  This only applies to very specific
 * circumstances.
 */
struct	pfx {
	const char	*text;
	size_t		 cols;
};

#include "term.h"

static const struct sty *stys[LOWDOWN__MAX] = {
	NULL, /* LOWDOWN_ROOT */
	&sty_blockcode, /* LOWDOWN_BLOCKCODE */
	NULL, /* LOWDOWN_BLOCKQUOTE */
	NULL, /* LOWDOWN_DEFINITION */
	NULL, /* LOWDOWN_DEFINITION_TITLE */
	NULL, /* LOWDOWN_DEFINITION_DATA */
	&sty_header, /* LOWDOWN_HEADER */
	&sty_hrule, /* LOWDOWN_HRULE */
	NULL, /* LOWDOWN_LIST */
	NULL, /* LOWDOWN_LISTITEM */
	NULL, /* LOWDOWN_PARAGRAPH */
	NULL, /* LOWDOWN_TABLE_BLOCK */
	NULL, /* LOWDOWN_TABLE_HEADER */
	NULL, /* LOWDOWN_TABLE_BODY */
	NULL, /* LOWDOWN_TABLE_ROW */
	NULL, /* LOWDOWN_TABLE_CELL */
	&sty_blockhtml, /* LOWDOWN_BLOCKHTML */
	&sty_autolink, /* LOWDOWN_LINK_AUTO */
	&sty_codespan, /* LOWDOWN_CODESPAN */
	&sty_d_emph, /* LOWDOWN_DOUBLE_EMPHASIS */
	&sty_emph, /* LOWDOWN_EMPHASIS */
	&sty_highlight, /* LOWDOWN_HIGHLIGHT */
	&sty_img, /* LOWDOWN_IMAGE */
	NULL, /* LOWDOWN_LINEBREAK */
	&sty_link, /* LOWDOWN_LINK */
	&sty_t_emph, /* LOWDOWN_TRIPLE_EMPHASIS */
	&sty_strike, /* LOWDOWN_STRIKETHROUGH */
	NULL, /* LOWDOWN_SUBSCRIPT */
	NULL, /* LOWDOWN_SUPERSCRIPT */
	NULL, /* LOWDOWN_FOOTNOTE */
	NULL, /* LOWDOWN_MATH_BLOCK */
	&sty_rawhtml, /* LOWDOWN_RAW_HTML */
	NULL, /* LOWDOWN_ENTITY */
	NULL, /* LOWDOWN_NORMAL_TEXT */
	NULL, /* LOWDOWN_DOC_HEADER */
	NULL, /* LOWDOWN_META */
};

/*
 * Whether the style is not empty (i.e., has style attributes).
 */
#define	STY_NONEMPTY(_s) \
	((_s)->colour || (_s)->bold || (_s)->italic || \
	 (_s)->under || (_s)->strike || (_s)->bcolour || \
	 (_s)->override)

/* Forward declaration. */

static int
rndr(struct lowdown_buf *, struct term *, const struct lowdown_node *);

/*
 * Get the column width of a multi-byte sequence.  The sequence should
 * be self-contained, i.e., not straddle multi-byte borders, because the
 * calculation for UTF-8 columns is local to this function: a split
 * multi-byte sequence will fail to return the correct number of
 * printable columns.  If the sequence is bad, return the number of raw
 * bytes to print.  Return <0 on failure (memory), >=0 otherwise with
 * the number of printable columns.
 *
 * This ONLY affects the lookaside buffer in "term".  It doesn't change
 * any printing state beyond that.
 */
static ssize_t
rndr_mbswidth(struct term *term, const char *buf, size_t sz)
{
	size_t	 	 wsz, csz;
	const char	*cp;
	void		*pp;
	mbstate_t	 mbs;

	memset(&mbs, 0, sizeof(mbstate_t));
	cp = buf;
	wsz = mbsnrtowcs(NULL, &cp, sz, 0, &mbs);
	if (wsz == (size_t)-1)
		return sz;

	if (term->bufsz < wsz) {
		term->bufsz = wsz;
		pp = reallocarray(term->buf, wsz, sizeof(wchar_t));
		if (pp == NULL)
			return -1;
		term->buf = pp;
	}

	memset(&mbs, 0, sizeof(mbstate_t));
	cp = buf;
	mbsnrtowcs(term->buf, &cp, sz, wsz, &mbs);
	csz = wcswidth(term->buf, wsz);

	return csz == (size_t)-1 ? sz : csz;
}

/*
 * Send the UTF-8 encoded buffer "buf" of size "sz" to the output
 * buffer.  If not ANSI encoding, fall back to using old-school
 * backspace encoding.  Return zero on failure (memory), non-zero on
 * success.
 */
static int
rndr_escape_buf(const struct term *st, struct lowdown_buf *out,
    const char *buf, size_t sz)
{
	char	mb[5];
	size_t	i, j, mbsz;

	if (!(st->opts & LOWDOWN_TERM_NOANSI))
		return hbuf_put(out, buf, sz);
	if (st->opts & LOWDOWN_TERM_NOSTYLE)
		return hbuf_put(out, buf, sz);
	if (!(st->cursty.bold || st->cursty.under || st->cursty.italic))
		return hbuf_put(out, buf, sz);

	mbsz = 1;

	for (i = 0; i < sz; ) {
		/*
		 * See how many bytes are going to be in the sequence by
		 * looking at the UTF-8 initial bits.  If zero, it's
		 * ASCII.  Fall back to a single-byte sequence if we've
		 * jumped into a multi-byte.
		 */
		if (!((unsigned char)buf[i] & (1u << 7)))
			mbsz = 1;
		else if (!((unsigned char)buf[i] & (1u << 5)))
			mbsz = 2;
		else if (!((unsigned char)buf[i] & (1u << 4)))
			mbsz = 3;
		else if (!((unsigned char)buf[i] & (1u << 3)))
			mbsz = 4;
		else
			mbsz = 1;

		/* Record the multibyte. */

		assert(mbsz < sizeof(mb));
		for (j = 0; j < mbsz && i < sz; j++, i++) 
			mb[j] = buf[i];
		mb[j] = '\0';

		/*
		 * Pring the byte sequence around a backspace.  If this
		 * is multibyte, print all multibytes around the
		 * backspace (don't break up the multibyte sequence).
		 */

		if (st->cursty.bold && !hbuf_puts(out, mb))
			return 0;
		else if (!st->cursty.bold && !HBUF_PUTSL(out, "_"))
			return 0;
		if (!HBUF_PUTSL(out, "\b") || !hbuf_puts(out, mb))
			return 0;
	}

	return 1;
}

/*
 * Copy the buffer into "out", escaping along the width.  Only called by
 * rndr_buf() and rndr_buf_literal(), so possibly affecting "term".
 * Returns the number of actual printed columns, which in the case of
 * multi-byte glyphs, may be less than the given bytes.  Return <0 on
 * failure (memory), >=0 otherwise.
 */
static ssize_t
rndr_escape(struct term *st, struct lowdown_buf *out, const char *buf,
    size_t sz)
{
	size_t		 i, start = 0, cols = 0;
	ssize_t		 ret;
	unsigned char	 ch;

	/* Don't allow control characters through. */

	for (i = 0; i < sz; i++) {
		ch = (unsigned char)buf[i];
		if (ch < 0x80 && iscntrl(ch)) {
			ret = rndr_mbswidth (st, buf + start,
				i - start);
			if (ret < 0)
				return -1;
			cols += ret;
			if (!rndr_escape_buf(st, out, buf + start,
			    i - start))
				return -1;
			start = i + 1;
		}
	}

	/* Remaining bytes. */

	if (start < sz) {
		ret = rndr_mbswidth(st, buf + start, sz - start);
		if (ret < 0)
			return -1;
		cols += ret;
		if (!rndr_escape_buf(st, out, buf + start, sz - start))
			return -1;
	}

	return cols;
}

static void
rndr_free_footnotes(struct term *st)
{
	size_t	 i;

	for (i = 0; i < st->footsz; i++)
		hbuf_free(st->foots[i]);

	free(st->foots);
	st->foots = NULL;
	st->footsz = 0;
	st->footoff = 0;
}

/*
 * Unset the current terminal style "cursty", and if there's an active
 * style in "s" or s is NULL), then emit an unstyling escape sequence.
 * Return zero on failure (memory), non-zero on success.
 */
static int
rndr_buf_unstyle(struct term *st, struct lowdown_buf *out,
    const struct sty *s)
{
	if (st->opts & LOWDOWN_TERM_NOSTYLE)
		return 1;
	memset(&st->cursty, 0, sizeof(struct sty));
	if (st->opts & LOWDOWN_TERM_NOANSI)
		return 1;
	if (s != NULL && !STY_NONEMPTY(s))
		return 1;
	return HBUF_PUTSL(out, "\033[0m");
}

/*
 * Start sequence for a terminal link (only in ANSI mode).
 */
static int
rndr_buf_osc8_open(const struct term *term, struct lowdown_buf *out,
    const struct lowdown_node *n)
{
	const struct lowdown_buf	*uri = NULL;

	if ((term->opts & LOWDOWN_TERM_NOANSI) ||
	    (term->opts & LOWDOWN_TERM_NOSTYLE))
		return 1;

	if (n->type == LOWDOWN_LINK_AUTO)
		uri = &n->rndr_autolink.link;
	else if (n->type == LOWDOWN_LINK)
		uri = &n->rndr_link.link;
	else if (n->type == LOWDOWN_IMAGE)
		uri = &n->rndr_image.link;

	/*
	 * Don't output an id for the link.  It's trivial to have a
	 * random per-page value for this identifier (e.g., to
	 * initialise a random number then append the node identifier),
	 * but let the terminal handle this.
	 */

	assert(uri != NULL);
	return HBUF_PUTSL(out, "\033]8;;") &&
	    hbuf_putb(out, uri) &&
	    HBUF_PUTSL(out, "\033\\");
}

/*
 * Close a currently-open link.
 */
static int
rndr_buf_osc8_close(const struct term *term, struct lowdown_buf *out)
{

	if ((term->opts & LOWDOWN_TERM_NOANSI) ||
	    (term->opts & LOWDOWN_TERM_NOSTYLE))
		return 1;

	/*
	 * It would be trivial to crawl up our parent chain and either
	 * switch from the current link or close out the link context
	 * entirely, but lowdown(5) stipulates that nested links are not
	 * possible.
	 */

	return HBUF_PUTSL(out, "\033]8;;\033\\");
}

/*
 * Output style "s" into "out" as an ANSI escape (if requested).  Saves
 * the current style in "cursty" of the terminal struct.  If "s" does
 * not have any style information or is NULL, output nothing.  Return
 * zero on failure (memory), non-zero on success.
 */
static int
rndr_buf_style(struct term *st, struct lowdown_buf *out,
    const struct sty *s)
{
	int	has = 0;

	if (st->opts & LOWDOWN_TERM_NOSTYLE)
		return 1;

	st->cursty = *s;

	if (st->opts & LOWDOWN_TERM_NOANSI)
		return 1;
	if (s == NULL || !STY_NONEMPTY(s))
		return 1;
	if (!HBUF_PUTSL(out, "\033["))
		return 0;

	if (s->bold) {
		if (!HBUF_PUTSL(out, "1"))
			return 0;
		has++;
	}
	if (s->under) {
		if (has++ && !HBUF_PUTSL(out, ";"))
			return 0;
		if (!HBUF_PUTSL(out, "4"))
			return 0;
	}
	if (s->italic) {
		if (has++ && !HBUF_PUTSL(out, ";"))
			return 0;
		if (!HBUF_PUTSL(out, "3"))
			return 0;
	}
	if (s->strike) {
		if (has++ && !HBUF_PUTSL(out, ";"))
			return 0;
		if (!HBUF_PUTSL(out, "9"))
			return 0;
	}
	if (s->bcolour && !(st->opts & LOWDOWN_TERM_NOCOLOUR) &&
	    ((s->bcolour >= 40 && s->bcolour <= 47) ||
	     (s->bcolour >= 100 && s->bcolour <= 107))) {
		if (has++ && !HBUF_PUTSL(out, ";"))
			return 0;
		if (!hbuf_printf(out, "%zu", s->bcolour))
			return 0;
	}
	if (s->colour && !(st->opts & LOWDOWN_TERM_NOCOLOUR) &&
	    ((s->colour >= 30 && s->colour <= 37) ||
	     (s->colour >= 90 && s->colour <= 97))) {
		if (has++ && !HBUF_PUTSL(out, ";"))
			return 0;
		if (!hbuf_printf(out, "%zu", s->colour))
			return 0;
	}
	return HBUF_PUTSL(out, "m");
}

/*
 * Take the given style "from" and apply it to "to".
 * This accumulates styles: unless an override has been set, it adds to
 * the existing style in "to" instead of overriding it.
 * The one exception is TODO colours, which override each other.
 */
static void
rndr_node_style_apply(struct sty *to, const struct sty *from)
{

	if (from->italic)
		to->italic = 1;
	if (from->strike)
		to->strike = 1;
	if (from->bold)
		to->bold = 1;
	else if ((from->override & OSTY_BOLD))
		to->bold = 0;
	if (from->under)
		to->under = 1;
	else if ((from->override & OSTY_UNDER))
		to->under = 0;
	if (from->bcolour)
		to->bcolour = from->bcolour;
	if (from->colour)
		to->colour = from->colour;
}

/*
 * Apply the style for only the given node to the current style.
 * This *augments* the current style: see rndr_node_style_apply().
 * (This does not ascend to the parent node.)
 */
static void
rndr_node_style(struct sty *s, const struct lowdown_node *n)
{

	/* The basic node itself. */

	if (stys[n->type] != NULL)
		rndr_node_style_apply(s, stys[n->type]);

	/* Any special node situation that overrides. */

	switch (n->type) {
	case LOWDOWN_HEADER:
		if (n->rndr_header.level > 0)
			rndr_node_style_apply(s, &sty_header_n);
		else
			rndr_node_style_apply(s, &sty_header_1);
		break;
	default:
		/* FIXME: crawl up nested? */
		if (n->parent != NULL &&
		    n->parent->type == LOWDOWN_LINK)
			rndr_node_style_apply(s, &sty_linkalt);
		break;
	}

	if (n->chng == LOWDOWN_CHNG_INSERT)
		rndr_node_style_apply(s, &sty_chng_ins);
	if (n->chng == LOWDOWN_CHNG_DELETE)
		rndr_node_style_apply(s, &sty_chng_del);
}

/*
 * Bookkeep that we've put "len" characters into the current line.
 */
static void
rndr_buf_advance(struct term *term, size_t len)
{

	term->col += len;
	if (term->col && term->last_blank != 0)
		term->last_blank = 0;
}

/*
 * Return non-zero if "n" or any of its ancestors require resetting the
 * output line mode, otherwise return zero.
 * This applies to both block and inline styles.
 */
static int
rndr_buf_endstyle(const struct lowdown_node *n)
{
	struct sty	s;

	if (n->parent != NULL)
		if (rndr_buf_endstyle(n->parent))
			return 1;

	memset(&s, 0, sizeof(struct sty));
	rndr_node_style(&s, n);
	return STY_NONEMPTY(&s);
}

/*
 * Unsets the current style context given "n" and an optional terminal
 * style "osty", if applies.  Return zero on failure (memory), non-zero
 * on success.
 */
static int
rndr_buf_endwords(struct term *st, struct lowdown_buf *out,
    const struct lowdown_node *n, const struct sty *osty)
{
	/*
	 * If an OSC8 hyperlink should be closed, do it now (it doesn't
	 * matter where this appears in relation to other styling).
	 */

	if (rndr_buf_endstyle(n) && !rndr_buf_unstyle(st, out, NULL))
        	return 0;
	if (osty != NULL && !rndr_buf_unstyle(st, out, osty))
        	return 0;
	if (st->in_link && !rndr_buf_osc8_close(st, out))
        	return 0;
	return 1;
}

/*
 * If saving lines' visible length (used in table computation), append
 * the current visible column length to the array of saved lines'
 * lengths.  Returns false on failure (memory), true on success.
 */
static int
rndr_savecols_append(struct term *term)
{
	void			*pp;
	struct table_stats	*stats = term->table_stats;

	assert(stats!= NULL);
	assert(stats->save_cols != NULL);
	assert(stats->save_colmax > 0);

	if (stats->save_colsz + 1 > stats->save_colmax) {
		pp = reallocarray(stats->save_cols,
		    stats->save_colsz + 1, sizeof(size_t));
		if (pp == NULL)
			return 0;
		stats->save_cols = pp;
		stats->save_colmax = stats->save_colsz + 1;
	}
	stats->save_cols[stats->save_colsz++] = term->col;
	return 1;
}

/*
 * Like rndr_buf_endwords(), but also terminating the line itself.
 * Return zero on failure (memory), non-zero on success.
 */
static int
rndr_buf_endline(struct term *term, struct lowdown_buf *out,
	const struct lowdown_node *n, const struct sty *osty)
{
	if (n != NULL && !rndr_buf_endwords(term, out, n, osty))
		return 0;

	/*
	 * We can legit be at col == 0 if, for example, we're in a
	 * literal context with a blank line.
	 * assert(term->col > 0);
	 * assert(term->last_blank == 0);
	 */

	if (term->table_stats != NULL && !rndr_savecols_append(term))
		return 0;

	term->col = 0;
	term->lastspace = 0;
	term->lastspacepos = 0;
	term->lastspacen = n;
	term->last_blank = 1;
	return HBUF_PUTSL(out, "\n");
}

/*
 * Return the printed width of the number up to six digits (we're
 * probably not going to have more list items than that).
 */
static size_t
rndr_numlen(size_t sz)
{

	if (sz > 100000)
		return 6;
	if (sz > 10000)
		return 5;
	if (sz > 1000)
		return 4;
	if (sz > 100)
		return 3;
	if (sz > 10)
		return 2;
	return 1;
}

/*
 * Output prefixes of the given node in the style further accumulated
 * from the parent nodes.  "Depth" is set to how deep we are, starting
 * at -1 (the root).
 * Return zero on failure (memory), non-zero on success.
 */
static int
rndr_buf_startline_prefixes(struct term *term,
	struct sty *s, const struct lowdown_node *n,
	struct lowdown_buf *out, size_t *depth)
{
	struct sty			 sinner;
	const struct pfx		*pfx;
	size_t	 			 i, emit, len;
	int	 		 	 pstyle = 0;
	enum hlist_fl			 fl;

	if (n->parent != NULL &&
	    !rndr_buf_startline_prefixes(term, s, n->parent, out, depth))
		return 0;

	if (n->parent == NULL) {
		assert(n->type == LOWDOWN_ROOT);
		*depth = -1;
	}

	/*
	 * The "sinner" value is temporary for only this function.
	 * This allows us to set a temporary style mask that only
	 * applies to the prefix data.
	 * Otherwise "s" propagates to the subsequent line.
	 */

	rndr_node_style(s, n);
	sinner = *s;

	/*
	 * Look up the current node in the list of node's we're
	 * servicing so we can get how many times we've output the
	 * prefix.  This is used for (e.g.) lists, where we only output
	 * the list prefix once.  The stack offset is used when
	 * formatting table cells to mark an "inner" stack.
	 * XXX: read backwards for faster perf?
	 */

	for (i = term->stackoffs; i <= term->stackpos; i++)
		if (term->stack[i].n == n)
			break;

	/*
	 * If we can't find the node, then we're in a "faked" context
	 * like footnotes within a table.  Ignore this.  XXX: is there a
	 * non-hacky way for this?
	 */

	if (i > term->stackpos)
		return 1;

	emit = term->stack[i].lines++;

	/*
	 * Output any prefixes.
	 * Any output must have rndr_buf_style() and set pstyle so that
	 * we close out the style afterward.
	 */

	switch (n->type) {
	case LOWDOWN_BLOCKCODE:
		rndr_node_style_apply(&sinner, &sty_bkcd_pfx);
		if (!rndr_buf_style(term, out, &sinner))
			return 0;
		pstyle = 1;
		if (!hbuf_puts(out, pfx_bkcd.text))
			return 0;
		rndr_buf_advance(term, pfx_bkcd.cols);
		break;
	case LOWDOWN_ROOT:
		if (!rndr_buf_style(term, out, &sinner))
			return 0;
		pstyle = 1;
		for (i = 0; i < term->hmargin; i++)
			if (!HBUF_PUTSL(out, " "))
				return 0;
		for (i = 0; i < term->hpadding; i++)
			if (!HBUF_PUTSL(out, " "))
				return 0;
		break;
	case LOWDOWN_BLOCKQUOTE:
		rndr_node_style_apply(&sinner, &sty_bkqt_pfx);
		if (!rndr_buf_style(term, out, &sinner))
			return 0;
		pstyle = 1;
		if (!hbuf_puts(out, pfx_bkqt.text))
			return 0;
		rndr_buf_advance(term, pfx_bkqt.cols);
		break;
	case LOWDOWN_DEFINITION_DATA:
		rndr_node_style_apply(&sinner, &sty_dli_pfx);
		if (!rndr_buf_style(term, out, &sinner))
			return 0;
		pstyle = 1;
		if (emit == 0) {
			if (!hbuf_puts(out, pfx_dli_1.text))
				return 0;
			rndr_buf_advance(term, pfx_dli_1.cols);
		} else {
			if (!hbuf_puts(out, pfx_dli_n.text))
				return 0;
			rndr_buf_advance(term, pfx_dli_n.cols);
		}
		break;
	case LOWDOWN_FOOTNOTE:
		/*
		 * Don't print the footnote prefix if suppressing
		 * footnotes.  This is because of rndr_table(), which
		 * will re-render its content, including internal
		 * footnotes.
		 */
		if (term->footoff)
			break;
		rndr_node_style_apply(&sinner, &sty_fdef_pfx);
		if (!rndr_buf_style(term, out, &sinner))
			return 0;
		pstyle = 1;
		if (emit == 0) {
			if (!hbuf_printf(out, "%2zu. ",
			    term->footsz + 1))
				return 0;
			len = rndr_numlen(term->footsz + 1);
			if (len + 2 > pfx_fdef_1.cols)
				len += 2;
			else
				len = pfx_fdef_1.cols;
			rndr_buf_advance(term, len);
		} else {
			if (!hbuf_puts(out, pfx_fdef_n.text))
				return 0;
			rndr_buf_advance(term, pfx_fdef_n.cols);
		}
		break;
	case LOWDOWN_HEADER:
		if (n->rndr_header.level == 0)
			pfx = &pfx_header_1;
		else
			pfx = &pfx_header_n;
		if (!rndr_buf_style(term, out, &sinner))
			return 0;
		pstyle = 1;
		for (i = 0; i < n->rndr_header.level + 1; i++) {
			if (!hbuf_puts(out, pfx->text))
				return 0;
			rndr_buf_advance(term, pfx->cols);
		}
		if (pfx->cols) {
			if (!HBUF_PUTSL(out, " "))
				return 0;
			rndr_buf_advance(term, 1);
		}
		break;
	case LOWDOWN_LISTITEM:
		if (n->parent == NULL ||
		    n->parent->type == LOWDOWN_DEFINITION_DATA)
			break;

		/* Don't print list item prefix after first. */

		if (emit) {
			if (!hbuf_puts(out, pfx_li_n.text))
				return 0;
			rndr_buf_advance(term, pfx_li_n.cols);
			break;
		}

		/* List item prefix depends upon type. */

		fl = n->rndr_list.flags;
		rndr_node_style_apply(&sinner, &sty_li_pfx);
		if (!rndr_buf_style(term, out, &sinner))
			return 0;
		pstyle = 1;

		if (fl & HLIST_FL_CHECKED)
			pfx = &pfx_uli_c1;
		else if (fl & HLIST_FL_UNCHECKED)
			pfx = &pfx_uli_nc1;
		else if (fl & HLIST_FL_UNORDERED)
			pfx = &pfx_uli_1;
		else
			pfx = &pfx_oli_1;

		if (pfx == &pfx_oli_1) {
			if (!hbuf_printf(out, "%2zu. ",
			     n->rndr_listitem.num))
				return 0;
			len = rndr_numlen(n->rndr_listitem.num);
			if (len + 2 > pfx->cols)
				len += 2;
			else
				len = pfx->cols;
		} else {
			if (pfx->text != NULL &&
			    !hbuf_puts(out, pfx->text))
				return 0;
			len = pfx->cols;
		}
		rndr_buf_advance(term, len);
		break;
	default:
		break;
	}

	if (pstyle && !rndr_buf_unstyle(term, out, &sinner))
		return 0;

	(*depth)++;
	return 1;
}

/*
 * Like rndr_buf_startwords(), but at the start of a line.  (Unlike
 * rndr_buf_endline(), which calls rndr_buf_endwords(), this does not
 * call rndr_buf_startwords().)  This also outputs all line prefixes of
 * the block context.  Return zero on failure (memory), non-zero on
 * success.
 */
static int
rndr_buf_startline(struct term *term, struct lowdown_buf *out,
	const struct lowdown_node *n, const struct sty *osty)
{
	struct sty	 s;
	size_t		 depth = 0;

	assert(term->last_blank);
	assert(term->col == 0);

	memset(&s, 0, sizeof(struct sty));
	if (n != NULL &&
	    !rndr_buf_startline_prefixes(term, &s, n, out, &depth))
		return 0;

	/*
	 * If an OSC8 hyperlink should be printed, do it now (it doesn't
	 * matter where this appears in relation to other styling).
	 */

	if (term->in_link != NULL &&
	    !rndr_buf_osc8_open(term, out, term->in_link))
		return 0;

	if (osty != NULL)
		rndr_node_style_apply(&s, osty);
	return rndr_buf_style(term, out, &s);
}

/*
 * Output optional number of newlines before or after content.
 * Return zero on failure, non-zero on success.
 */
static int
rndr_buf_vspace(struct term *term, struct lowdown_buf *out,
	const struct lowdown_node *n, size_t sz)
{
	const struct lowdown_node	*prev;

	if (term->last_blank == -1)
		return 1;

	prev = n->parent == NULL ? NULL :
		TAILQ_PREV(n, lowdown_nodeq, entries);

	assert(sz > 0);
	while ((size_t)term->last_blank < sz) {
		if (term->col || prev == NULL) {
			if (!HBUF_PUTSL(out, "\n"))
				return 0;
		} else {
			if (!rndr_buf_startline
			    (term, out, n->parent, NULL))
				return 0;
			if (!rndr_buf_endline
			    (term, out, n->parent, NULL))
				return 0;
		}
		term->last_blank++;
		term->col = 0;
		term->lastspace = 0;
		term->lastspacepos = 0;
		term->lastspacen = n;
	}
	return 1;
}

/*
 * Ascend to the root of the parse tree from rndr_buf_startwords(),
 * accumulating styles as we do so.
 */
static void
rndr_buf_startwords_style(const struct lowdown_node *n, struct sty *s)
{
	if (n->parent != NULL)
		rndr_buf_startwords_style(n->parent, s);
	rndr_node_style(s, n);
}

/*
 * Accumulate and output the style at the start of one or more words.
 * Should *not* be called on the start of a new line, which calls for
 * rndr_buf_startline().
 * Return zero on failure, non-zero on success.
 */
static int
rndr_buf_startwords(struct term *term, struct lowdown_buf *out,
	const struct lowdown_node *n, const struct sty *osty)
{
	struct sty	 s;

	/*
	 * If an OSC8 hyperlink should be printed, do it now (it doesn't
	 * matter where this appears in relation to other styling).
	 */

	if (term->in_link != NULL &&
	    !rndr_buf_osc8_open(term, out, term->in_link))
		return 0;

	assert(!term->last_blank);
	assert(term->col > 0);

	memset(&s, 0, sizeof(struct sty));
	if (n != NULL)
		rndr_buf_startwords_style(n, &s);
	if (osty != NULL)
		rndr_node_style_apply(&s, osty);
	return rndr_buf_style(term, out, &s);
}

/*
 * Return zero on failure, non-zero on success.
 */
static int
rndr_buf_literal(struct term *term, struct lowdown_buf *out,
    const struct lowdown_node *n, const struct lowdown_buf *in,
    const struct sty *osty)
{
	size_t		 i = 0, len;
	const char	*start;

	while (i < in->size) {
		start = &in->data[i];
		while (i < in->size && in->data[i] != '\n')
			i++;
		len = &in->data[i] - start;
		i++;
		if (!rndr_buf_startline(term, out, n, osty))
			return 0;

		/*
		 * No need to record the column width here because we're
		 * going to reset to zero anyway.
		 */

		if (rndr_escape(term, out, start, len) < 0)
			return 0;
		rndr_buf_advance(term, len);
		if (!rndr_buf_endline(term, out, n, osty))
			return 0;
	}

	return 1;
}

/*
 * Emit text in "in" the current line with output "out".  Use "n" and
 * its ancestry to determine our context and "osty" if accepting a
 * custom style for the text.  Return zero on failure, non-zero on
 * success.
 */
static int
rndr_buf(struct term *term, struct lowdown_buf *out,
    const struct lowdown_node *n, const struct lowdown_buf *in,
    const struct sty *osty)
{
	size_t			 i = 0, /* text byte pos */
				 sz, /* temporary */
				 len, /* byte len of cur word */
				 nlen; /* len and whitespace */
	ssize_t			 vis; /* vis len of cur word */
	int			 needspace, /* space at start of cur word */
				 begin = 1, /* style must be opened */
				 end = 0, /* style must be closed */
				 rc = 0; /* return code */
	const char		*start; /* start of word in bytes */
	struct lowdown_buf	*tmp = NULL, /* line overrun buffer */
				*word = NULL; /* current word buffer */
	const struct lowdown_node *nn;
	
	for (nn = n; nn != NULL; nn = nn->parent)
		if (nn->type == LOWDOWN_BLOCKCODE ||
	  	    nn->type == LOWDOWN_BLOCKHTML)
			return rndr_buf_literal(term, out, n, in, osty);

	if ((word = hbuf_new(32)) == NULL)
		goto out;

	while (i < in->size) {
		/*
		 * Whether we need a space (word begins with space) and
		 * have a space (current printed content ends with one).
		 */

		needspace = isspace((unsigned char)in->data[i]);

		/* Skip to next word, then see how long the word is. */

		while (i < in->size &&
		       isspace((unsigned char)in->data[i]))
			i++;
		start = &in->data[i];
		while (i < in->size &&
		       !isspace((unsigned char)in->data[i]))
			i++;

		/* Get length and adjusted length (includes space). */

		hbuf_truncate(word);
		len = &in->data[i] - start;
		if ((vis = rndr_escape(term, word, start, len)) < 0)
			goto out;
		nlen = vis + (needspace ? 1 : 0);

		/* The current word overruns the line boundary... */

		if (term->col > 0 &&
		    term->col + nlen >= term->width) {
			if (needspace || term->col == term->lastspace) {
				/*
				 * This word starts with a space or the
				 * last ended with one, and adding the
				 * word would would overrun the margin,
				 * so break the line.
				 */
				if (!rndr_buf_endline(term, out, n,
				    osty))
					goto out;
				end = 0;
			} else if (out->size && term->lastspacepos) {
				/*
				 * This word doesn't start with a space,
				 * and adding it overruns the margin, so
				 * break at the last space.
				 * This means copying over the remainder
				 * of the word as the beginning of the
				 * current one.
				 */
				assert(tmp == NULL);
				assert(out->size >=
				    (term->lastspacepos + 1));
				tmp = hbuf_strndup(out->data +
				    term->lastspacepos + 1, out->size -
				    (term->lastspacepos + 1));
				assert(tmp != NULL);
				sz = term->col - term->lastspace;
				out->size = term->lastspacepos;
				term->col = term->lastspace - 1;
				if (!rndr_buf_endline(term, out,
				    term->lastspacen, NULL))
					goto out;
				if (!rndr_buf_startline(term, out,
				    term->lastspacen, NULL))
					goto out;
				term->col += sz;
				term->last_blank = 0;
				if (!rndr_buf_startwords(term, out,
				    term->lastspacen, NULL))
					goto out;
				hbuf_putb(out, tmp);
				term->lastspace = term->col;
				term->lastspacepos = out->size > 0 ? out->size - 1 : 0;
				term->lastspacen = n;
				hbuf_free(tmp);
				tmp = NULL;
				begin = 1;
				end = 1;
			}
		}

		/*
		 * Either emit our new line prefix (only if we have a
		 * word that will follow!) or, if we need space, emit
		 * the spacing.  In the first case, or if we have
		 * following text and are starting this node, emit our
		 * current style.
		 */

		if (term->last_blank && len) {
			if (!rndr_buf_startline(term, out, n, osty))
				goto out;
			term->lastspace = term->col;
			term->lastspacepos = out->size > 0 ? out->size - 1 : 0;
			term->lastspacen = n;
			begin = 0;
			end = 1;
		} else if (!term->last_blank) {
			if (begin && len) {
				if (!rndr_buf_startwords
				    (term, out, n, osty))
					goto out;
				begin = 0;
				end = 1;
			}
			if (needspace) {
				if (!HBUF_PUTSL(out, " "))
					goto out;
				rndr_buf_advance(term, 1);
				term->lastspace = term->col;
				term->lastspacepos = out->size > 0 ? out->size - 1 : 0;
				term->lastspacen = n;
			}
		}

		/* Emit the word itself. */

		hbuf_putb(out, word);
		rndr_buf_advance(term, vis);

		/*
		 * This is currently only used by table creation to keep tabs
		 * on the minimum column width, which is the visible size of
		 * the largest word.  Track this by just setting maxvis to zero
		 * and seeing what it is after a call to rndr().
		 */

		if (term->col > term->lastspace &&
		    term->col - term->lastspace >= term->maxvis)
			term->maxvis = term->col - term->lastspace;
	}

	if (end) {
		assert(begin == 0);
		if (!rndr_buf_endwords(term, out, n, osty))
			goto out;
	}

	rc = 1;
out:
	hbuf_free(word);
	hbuf_free(tmp);
	return rc;
}

/*
 * Output the unicode entry "val", which must be strictly greater than
 * zero, as a UTF-8 sequence.
 * This does no error checking.
 * Return zero on failure (memory), non-zero on success.
 */
static int
rndr_entity(struct lowdown_buf *buf, int32_t val)
{

	assert(val > 0);

	if (val < 0x80)
		return hbuf_putc(buf, val);

       	if (val < 0x800)
		return hbuf_putc(buf, 192 + val / 64) &&
			hbuf_putc(buf, 128 + val % 64);

	if (val - 0xd800u < 0x800)
		return 1;

       	if (val < 0x10000)
		return hbuf_putc(buf, 224 + val / 4096) &&
			hbuf_putc(buf, 128 + val / 64 % 64) &&
			hbuf_putc(buf, 128 + val % 64);

       	if (val < 0x110000)
		return hbuf_putc(buf, 240 + val / 262144) &&
			hbuf_putc(buf, 128 + val / 4096 % 64) &&
			hbuf_putc(buf, 128 + val / 64 % 64) &&
			hbuf_putc(buf, 128 + val % 64);

	return 1;
}

/*
 * Render a horizontal rule by repeating the character(s) in "hr" until
 * the full screen width has been met.  This presumes that the caller
 * has started a new line.  The style may be NULL.  A zero-length rule
 * is silently ignored.
 */
static int
rndr_hrule(struct term *st, struct lowdown_buf *ob, const char *hr,
    const struct lowdown_node *n, const struct sty *sty)
{
	ssize_t	 ssz;
	size_t	 sz, i;

	if ((sz = strlen(hr)) == 0)
		return 1;
	if ((ssz = rndr_mbswidth(st, hr, sz)) < 0)
		return 0;
	if (ssz == 0)
		return 1;
	hbuf_truncate(st->tmp);
	for (i = 0; i + ssz <= st->width; i += ssz)
		if (!hbuf_puts(st->tmp, hr))
			return 0;
	return rndr_buf_literal(st, ob, n, st->tmp, sty);
}

static int
rndr_image(struct term *st, struct lowdown_buf *ob,
    const struct lowdown_node *n)
{
	const struct lowdown_node	*nn, *link = NULL;

	for (nn = n->parent; nn != NULL; nn = nn->parent)
		if (nn->type == LOWDOWN_LINK) {
			link = nn;
			break;
		}

	/*
	 * This is a bit more complicated than LOWDOWN_LINK
	 * because the image "alt" is in a buffer and not
	 * arranged as child nodes.  Begin with the image-left
	 * bracketing.
	 */

	hbuf_truncate(st->tmp);
	if (!hbuf_puts(st->tmp, ifx_imgbox_left) ||
	    !rndr_buf(st, ob, n, st->tmp, &sty_imgbox))
		return 0;

	if (link != NULL)
		st->in_link = link;
	if (!rndr_buf(st, ob, n, &n->rndr_image.alt, &sty_linkalt))
		return 0;
	st->in_link = n;

	/* If omitting the link, right-bracket and bail. */

	if ((st->opts & LOWDOWN_NOLINK) ||
	    ((st->opts & LOWDOWN_NORELLINK) &&
	     hbuf_isrellink(&n->rndr_image.link))) {
		hbuf_truncate(st->tmp);
		if (!hbuf_puts(st->tmp, ifx_imgbox_right) ||
		    !rndr_buf(st, ob, n, st->tmp, &sty_imgbox))
			return 0;
		return 1;
	}

	/* Separate between text and link address. */

	hbuf_truncate(st->tmp);
	if (!hbuf_puts(st->tmp, ifx_imgbox_sep) ||
	    !rndr_buf(st, ob, n, st->tmp, &sty_imgbox))
		return 0;

	/* Format link address. */

	if (st->opts & LOWDOWN_SHORTLINK) {
		if (!hbuf_shortlink
		    (st->tmp, &n->rndr_image.link))
			return 0;
		if (!rndr_buf(st, ob, n, st->tmp, &sty_imgurl))
			return 0;
	} else
		if (!rndr_buf(st, ob, n, &n->rndr_image.link,
		    &sty_imgurl))
			return 0;

	/* Right-bracket and end. */

	hbuf_truncate(st->tmp);
	if (!hbuf_puts(st->tmp, ifx_imgbox_right) ||
	    !rndr_buf(st, ob, n, st->tmp, &sty_imgbox))
		return 0;

	return 1;
}

/*
 * Adjust the stack of current nodes we're looking at.
 */
static int
rndr_stackpos_init(struct term *st, const struct lowdown_node *n)
{
	void	*pp;

	if (st->stackoffs + st->stackpos >= st->stackmax) {
		st->stackmax += 256;
		pp = reallocarray(st->stack,
			st->stackmax, sizeof(struct tstack));
		if (pp == NULL)
			return 0;
		st->stack = pp;
	}

	memset(&st->stack[st->stackpos + st->stackoffs], 0,
	    sizeof(struct tstack));
	st->stack[st->stackpos + st->stackoffs].n = n;
	return 1;
}

/*
 * Re-compute the width of each column starting with the maximum width
 * and minimum width.  Re-write these widths into the witdhs array.
 * Return zero on failure (memory), non-zero on success.
 */
static int
rndr_table_width_algo(struct term *st, size_t *widths, size_t cols,
    const size_t *minwidths, const struct lowdown_node *n)
{
	struct lowdown_buf	*ob; /* line prefix */
	size_t			 sz, /* total width */
				 i, /* temporary */
				 avail, /* available width */
				 minwidthsz,
				 minwidthcols;
	const size_t 		 last_blank = st->last_blank; /* save */
	const size_t		 col = st->col; /* save */
	ssize_t			 ssz; /* size of spacer */
	double			 divisor;

	/*
	 * Width less one because we overshoot by one when writing the last
	 * column's header line.
	 */

	avail = st->width;

	/*
	 * Begin by formatting any line prefixes.  This uses the same
	 * logic in the rndr_table() function to fake the current output
	 * position by resetting the last_blank and col.  Subtract the
	 * line prefix size from total available space.
	 */

	if ((ob = hbuf_new(128)) == NULL)
		return 0;
	st->last_blank = 1;
	st->col = 0;
	if (!rndr_buf_startline(st, ob, n, NULL)) {
		hbuf_free(ob);
		return 0;
	}
	hbuf_free(ob);
	avail -= st->col;
	st->last_blank = last_blank;
	st->col = col;

	/* Accumulate width of all columns. */

	for (sz = 0, i = 0; i < cols; i++)
		sz += widths[i];

	/* Less column boundary markers or single right space. */

	if (cols > 1) {
		ssz = rndr_mbswidth(st, ifx_tbl_col,
		    strlen(ifx_tbl_col));
		if (ssz >= 0)
			avail -= ssz * cols;
	} else
		avail--;

	/* Check if fitting on the current line. */

	if (sz <= avail)
		return 1;

	/*
	 * Divide the visible space.  Keep track of the number of
	 * columns that hit their minimum sizing, because we'll reflow
	 * non-minimum columns after this.
	 */

	minwidthsz = minwidthcols = 0;
	divisor = sz / (double)avail;
	sz = 0;
	for (i = 0; i < cols; i++) {
		widths[i] = widths[i] / divisor;
		if (widths[i] <= minwidths[i] + 1) {
			widths[i] = minwidths[i] + 1;
			minwidthsz += widths[i];
			minwidthcols++;
		}

		if (widths[i] < 2)
			widths[i] = 2;

		sz += widths[i];
	}

	/*
	 * If there are minimum columns and the page width has been
	 * overrun, re-reflow the remaining non-minimum columns over the
	 * remaining space.
	 */

	if (sz > avail && minwidthcols < cols) {
		/*
		 * Pre-check: if the available space after adjustment is less
		 * than or zero, just set all widths to be the minimum.
		 * Otherwise, reflow the remaining.
		 */
		if (minwidthsz + minwidthcols >= avail) {
			for (i = 0; i < cols; i++)
				widths[i] = minwidths[i] + 1;
		} else {
			avail -= minwidthsz + minwidthcols; /* plus padding */
			sz -= minwidthsz;
			divisor = sz / (double)avail;
			sz = 0;
			for (i = 0; i < cols; i++) {
				if (widths[i] == minwidths[i] + 1) {
					sz += widths[i];
					continue;
				}
				widths[i] = widths[i] / divisor;
				if (widths[i] < minwidths[i] + 1)
					widths[i] = minwidths[i] + 1;
				if (widths[i] < 2)
					widths[i] = 2;
				sz += widths[i];
			}
		}
	}

	/* FIXME: see regress/table-wrap-equal.md. */

	return 1;
}

/*
 * From the position at "cellpos", compute the size of the current
 * amonut to drain in "cellsz" and set the next position in "cellpos"
 * that has data in "cellpos".  Set "vissz" to be the visible size of
 * the line (columns).  Return zero if there's nothing left, else
 * non-zero if there's more (that is, "cellpos" points to an actual bit
 * of data).
 */
static size_t
rndr_table_drain(struct term *term, const struct lowdown_buf *cell,
    size_t *cellpos, size_t *cellsz)
{
	const char	*pp;
	ssize_t		 ssz;

	pp = memchr(&cell->data[*cellpos], '\n', cell->size - *cellpos);

	if (pp != NULL) {
		assert(pp > &cell->data[*cellpos]);
		*cellsz = pp - &cell->data[*cellpos];
		ssz = rndr_mbswidth(term, &cell->data[*cellpos], *cellsz);
		assert(ssz >= 0);
		*cellpos = pp - cell->data;
		(*cellpos)++;
	} else {
		*cellsz = cell->size - *cellpos;
		ssz = rndr_mbswidth(term, &cell->data[*cellpos], *cellsz);
		assert(ssz >= 0);
		*cellpos = cell->size;
	}

	return *cellpos < cell->size;
}

/*
 * For tables, set the "struct term" conditions as if this were a blank
 * page, with zero padding, and the given width with nothing prior.
 * Save the current situation first in "stsv".  This lets us calculate
 * widths without any extra information.
 */
static void
rndr_table_reset(struct term *st, struct term *stsv, size_t width)
{
	*stsv = *st;
	/*
	 * FIXME: these values are wonky.  They should be last_blank of
	 * -1, then everything else at zero.  However, the offset in
	 * (for example) the width algorithm assume this wonkiness.
	 * These should be fixed so they all have nice zero values to
	 * start with.
	 */
	st->last_blank = 0;
	st->width = width;
	st->col = 1;
	st->lastspace = 1;
	st->lastspacepos = 0;
	st->lastspacen = NULL;
	st->hpadding = 0;
}

/*
 * Restore the values reset in rndr_table_reset() to those in the saved
 * structure.
 */
static void
rndr_table_restore(struct term *st, const struct term *saved)
{
	st->last_blank = saved->last_blank;
	st->width = saved->width;
	st->col = saved->col;
	st->lastspace = saved->lastspace;
	st->lastspacepos = saved->lastspacepos;
	st->lastspacen = saved->lastspacen;
	st->hpadding = saved->hpadding;
}

/*
 * Render a table.  This is a particularly difficult function because
 * the table is sized based on its rendered contents, which may need to
 * be reflowed to fit the terminal width.
 * Return zero on failure (memory), non-zero on success.
 */
static int
rndr_table(struct lowdown_buf *ob, struct term *st,
    const struct lowdown_node *n)
{
	struct term			  stsv; /* saved table state */
	struct table_stats		  table_stats;
	size_t				 *widths = NULL, /* visible widths */
					 *minwidths = NULL, /* min visible */
					 *cellposes = NULL; /* drain pos */
	size_t				**lines = NULL; /* cell line vis */
	const struct lowdown_node	 *row, /* row in parse */
				         *top, /* header/body in parse */
					 *cell; /* cell in parse */
	struct lowdown_buf		 *rowtmp = NULL; /* row rndr */
	struct lowdown_buf		**cells = NULL; /* cell rndr */
	size_t				  i, j, /* temporary */
					  sz, /* space left in col */
					  hasnextrow, /* more cell spans */
					  npos,
					  vsz,
					  nsz,
					  stackpos = st->stackpos,
					  currow;
	const size_t			  footsz = st->footsz; /* saved size */
	unsigned int			  flags; /* table flags */
	int				  rc = 0; /* return code */

	assert(n->type == LOWDOWN_TABLE_BLOCK);

	/* Pre-allocate: these are used within loops below. */

	rowtmp = hbuf_new(128);
	cellposes = calloc(n->rndr_table.columns, sizeof(size_t));
	widths = calloc(n->rndr_table.columns, sizeof(size_t));
	minwidths = calloc(n->rndr_table.columns, sizeof(size_t));
	cells = calloc(n->rndr_table.columns, sizeof(struct lowdown_buf *));
	lines = calloc(n->rndr_table.columns, sizeof(size_t *));

	if (rowtmp == NULL || cellposes == NULL || widths == NULL ||
	    minwidths == NULL || cells == NULL || lines == NULL)
		goto out;

	/*
	 * Pre-format the algorithm to grab any footers.  FIXME: bubble
	 * up whether there are any footnotes at all; as if there
	 * aren't, this is entirely superfluous.
	 */

	TAILQ_FOREACH(top, &n->children, entries) {
		assert(top->type == LOWDOWN_TABLE_HEADER ||
			top->type == LOWDOWN_TABLE_BODY);
		TAILQ_FOREACH(row, &top->children, entries)
			TAILQ_FOREACH(cell, &row->children, entries) {
				hbuf_truncate(rowtmp);
				rndr_table_reset(st, &stsv, st->width);
				if (!rndr(rowtmp, st, cell))
					goto out;
				rndr_table_restore(st, &stsv);
			}
	}

	/*
	 * Disable footer generation, as the footnotes have already been
	 * generated above.
	 */

	assert(!st->footoff);
	st->footoff = 1;

	/* Count max (and min) visible space in each cell. */

	TAILQ_FOREACH(top, &n->children, entries)
		TAILQ_FOREACH(row, &top->children, entries)
			TAILQ_FOREACH(cell, &row->children, entries) {
				hbuf_truncate(rowtmp);
				/* Collect max visible word. */
				st->maxvis = 0;
				rndr_table_reset(st, &stsv, SIZE_MAX);
				if (!rndr(rowtmp, st, cell))
					goto out;
				i = cell->rndr_table_cell.col;
				assert(i < n->rndr_table.columns);
				if (widths[i] < st->col)
					widths[i] = st->col;
				if (minwidths[i] < st->maxvis)
					minwidths[i] = st->maxvis;
				rndr_table_restore(st, &stsv);
			}
	
	/* Algorithm to compute width of columns. */

	if (!(st->opts & LOWDOWN_TERM_NOTABLEWRAP) &&
	    !rndr_table_width_algo(st, widths, n->rndr_table.columns,
	     minwidths, n))
		goto out;

	/*
	 * Re-set the footnote position so that the printed footnote
	 * count starts at the correct place.
	 */

	st->footsz = footsz;

	/*
	 * Now actually print, row-by-row into the output.  Since a row
	 * can contain multiple lines, there's an additional level of
	 * loop that prints lines within the current row's columns.
	 */

	TAILQ_FOREACH(top, &n->children, entries) {
		TAILQ_FOREACH(row, &top->children, entries) {
			/*
			 * Create a sub-stack so that table cells don't
			 * render the encompassing blocks, if any.  For
			 * example, a table in a block quote.
			 */
			assert(st->stackoffs == 0);
			st->stackoffs = st->stackpos++;
			if (!rndr_stackpos_init(st, st->stack[0].n))
				goto out;

			TAILQ_FOREACH(cell, &row->children, entries) {
				i = cell->rndr_table_cell.col;
				assert(i < n->rndr_table.columns);
				if (cells[i] == NULL &&
				    (cells[i] = hbuf_new(128)) == NULL)
					goto out;
				hbuf_truncate(cells[i]);
				rndr_table_reset(st, &stsv, widths[i]);

				/* Normal line operation. */
				st->last_blank = 1;
				st->col = 0;

				/*
				 * Save per-line visible columns for
				 * below.
				 */

				free(lines[i]);
				lines[i] = malloc(sizeof(size_t));
				if (lines[i] == NULL)
					goto out;

				table_stats.save_cols = lines[i];
				table_stats.save_colsz = 0;
				table_stats.save_colmax = 1;

				st->table_stats = &table_stats;

				assert(st->footoff == 1);
				if (!rndr(cells[i], st, cell))
					goto out;
				if (!rndr_savecols_append(st))
					goto out;

				lines[i] = table_stats.save_cols;
				st->table_stats = NULL;
				rndr_table_restore(st, &stsv);
			}

			/* Reset the sub-stack. */

			st->stackpos = stackpos;
			st->stackoffs = 0;

			/*
			 * While there's any data remaining to be
			 * drained (in the next pass), continue draining
			 * from the cells' buffers, line by line.  Start
			 * with totally undrained buffers.
			 */

			for (i = 0; i < n->rndr_table.columns; i++)
				cellposes[i] = 0;

			currow = 0;
			do {
				hasnextrow = 0;
				hbuf_truncate(rowtmp);
				TAILQ_FOREACH(cell, &row->children, entries) {
					i = cell->rndr_table_cell.col;
					npos = cellposes[i];
					/*
					 * Is there more data after this
					 * cell?  If so, increment.
					 */
					if (rndr_table_drain(st, cells[i],
					    &cellposes[i], &nsz))
						hasnextrow++;

					vsz = nsz == 0 ? 0 : lines[i][currow];

					/* Remaining space. */

					assert(widths[i] >= vsz);
					sz = widths[i] - vsz;

					/*
					 * Alignment is either
					 * beginning, ending, or
					 * splitting the remaining
					 * spaces around the word.  Be
					 * careful about uneven
					 * splitting in the case of
					 * centre.
					 */

					flags = cell->rndr_table_cell.flags &
						HTBL_FL_ALIGNMASK;

					/* Initial left-pad. */

					if (!HBUF_PUTSL(rowtmp, " "))
						goto out;

					/* Right starts with pad. */

					if (flags == HTBL_FL_ALIGN_RIGHT &&
					    sz > 0)
						for (j = 0; j < sz - 1; j++)
							if (!HBUF_PUTSL(rowtmp, " "))
								goto out;

					/* Centre starts with half-pad. */

					if (flags == HTBL_FL_ALIGN_CENTER)
						for (j = 0; j < sz / 2; j++)
							if (!HBUF_PUTSL(rowtmp, " "))
								goto out;

					/* Content... */

					if (!hbuf_put(rowtmp,
					    cells[i]->data + npos, nsz))
						goto out;

					/* Trailing left-pad. */

					if (flags == 0 ||
					    flags == HTBL_FL_ALIGN_LEFT)
						for (j = 0; j < sz; j++)
							if (!HBUF_PUTSL(rowtmp, " "))
								goto out;

					/* Trailing right-pad. */

					if (flags == HTBL_FL_ALIGN_RIGHT &&
					    !HBUF_PUTSL(rowtmp, " "))
						goto out;

					/* Trailing centre-pad. */
					if (flags == HTBL_FL_ALIGN_CENTER) {
						sz = (sz % 2) ?
							(sz / 2) + 1 : (sz / 2);
						for (j = 0; j < sz; j++)
							if (!HBUF_PUTSL(rowtmp, " "))
								goto out;
					}

					/* Nothing after this... */

					if (TAILQ_NEXT(cell, entries) == NULL)
						continue;

					/* Style next and pad. */

					if (!rndr_buf_style(st, rowtmp, &sty_tbl) ||
					    !hbuf_puts(rowtmp, ifx_tbl_col) ||
					    !rndr_buf_unstyle(st, rowtmp, &sty_tbl))
						goto out;
				}

				/*
				 * First, emulate rndr() by setting the
				 * stackpos to the table, which is required for
				 * checking the line start.
				 * Then directly print, as we've already escaped
				 * all characters, and have embedded escapes of
				 * our own.  Then end the line.
				 */

				st->stackpos++;
				if (!rndr_stackpos_init(st, n))
					goto out;
				if (!rndr_buf_startline(st, ob, n, NULL))
					goto out;
				if (!hbuf_putb(ob, rowtmp))
					goto out;
				rndr_buf_advance(st, 1);
				if (!rndr_buf_endline(st, ob, n, NULL))
					goto out;
				if (!rndr_buf_vspace(st, ob, n, 1))
					goto out;
				st->stackpos--;
				currow++;
			} while (hasnextrow > 0);
		}

		if (top->type == LOWDOWN_TABLE_HEADER) {
			st->stackpos++;
			if (!rndr_stackpos_init(st, n))
				goto out;
			if (!rndr_buf_startline(st, ob, n, &sty_tbl))
				goto out;

			/*
			 * Output the row line.  This consists of:
			 *
			 *   inter  padding
			 *        \/
			 *        ||
			 *   -----+-----+-----
			 *    xyz   xyz   xyz
			 *    |     |     |
			 *    content width=4
			 */
			for (i = 0; i < n->rndr_table.columns; i++) {
				/* Pre. */
				if (!hbuf_puts(ob, ifx_tbl_row))
					goto out;
				/* Content. */
				for (j = 0; j < widths[i]; j++)
					if (!hbuf_puts(ob, ifx_tbl_row))
						goto out;
				/* Inter. */
				if (i < n->rndr_table.columns - 1 &&
				    !hbuf_puts(ob, ifx_tbl_mcol))
					goto out;
			}
			rndr_buf_advance(st, 1);
			if (!rndr_buf_endline(st, ob, n, &sty_tbl))
				goto out;
			if (!rndr_buf_vspace(st, ob, n, 1))
				goto out;
			st->stackpos--;
		}
	}

	/* Reset to collectinf footnotes. */

	assert(st->footoff);
	st->footoff = 0;
	rc = 1;
out:

	if (cells != NULL)
		for (i = 0; i < n->rndr_table.columns; i++)
			hbuf_free(cells[i]);
	if (lines != NULL)
		for (i = 0; i < n->rndr_table.columns; i++)
			free(lines[i]);
	hbuf_free(rowtmp);
	free(cells);
	free(cellposes);
	free(widths);
	free(minwidths);
	free(lines);
	return rc;
}

/*
 * Output a title-value pair.  If "multi" is specified, break up into
 * multiple title-value lines.
 *
 * Return zero on failure (memory), non-zero otherwise.
 */
static int
rndr_doc_header_meta(struct lowdown_buf *ob, struct term *st,
	const struct lowdown_node *n, const char *title,
	const char *value, int multi)
{
	const char	*start, *end;

	for (start = value; *start != '\0';) {
		if (multi) {
			for (end = start + 1; *end != '\0'; end++)
				if (isspace((unsigned char)end[0]) &&
				    isspace((unsigned char)end[1]))
					break;
		} else
			end = start + strlen(start);

		if (!rndr_buf_vspace(st, ob, n, 1))
			return 0;
		hbuf_truncate(st->tmp);
		if (!hbuf_puts(st->tmp, title) ||
		    !rndr_buf(st, ob, n, st->tmp, &sty_meta_key))
			return 0;
		hbuf_truncate(st->tmp);
		if (!hbuf_puts(st->tmp, ifx_meta_key) ||
		    !rndr_buf(st, ob, n, st->tmp, &sty_meta_key))
			return 0;
		hbuf_truncate(st->tmp);
		if (!hbuf_put(st->tmp, start, (size_t)(end - start)) ||
		    !rndr_buf(st, ob, n, st->tmp, NULL))
			return 0;

		start = end;
		while (*start != '\0' && isspace((unsigned char)*start))
			start++;
	}

	return 1;
}

/*
 * Conditionally emit a document header containing the title, author,
 * and date.
 */
static int
rndr_doc_header(struct lowdown_buf *ob, struct term *st,
	const struct lowdown_node *n)
{
	const char			*title = NULL, *author = NULL,
	      				*date = NULL, *rcsdate = NULL,
					*rcsauthor = NULL;
	const struct lowdown_meta	*m;

	if (!(st->opts & LOWDOWN_STANDALONE))
		return 1;

	if (st->opts & LOWDOWN_TERM_ALL_META) {
		TAILQ_FOREACH(m, &st->metaq, entries)
			if (!rndr_doc_header_meta(ob, st, n, m->key,
			    m->value, 0))
				return 0;
		return 1;
	}

	TAILQ_FOREACH(m, &st->metaq, entries)
		if (strcasecmp(m->key, "title") == 0)
			title = m->value;
		else if (strcasecmp(m->key, "author") == 0)
			author = m->value;
		else if (strcasecmp(m->key, "date") == 0)
			date = m->value;
		else if (strcasecmp(m->key, "rcsauthor") == 0)
			rcsauthor = rcsauthor2str(m->value);
		else if (strcasecmp(m->key, "rcsdate") == 0)
			rcsdate = rcsdate2str(m->value);

	/* Overrides. */

	if (rcsdate != NULL)
		date = rcsdate;
	if (rcsauthor != NULL)
		author = rcsauthor;

	if (title != NULL &&
	    !rndr_doc_header_meta(ob, st, n, "title", title, 0))
		return 0;
	if (author != NULL &&
	    !rndr_doc_header_meta(ob, st, n, "author", author, 1))
		return 0;
	if (date != NULL &&
	    !rndr_doc_header_meta(ob, st, n, "date", date, 0))
		return 0;

	return 1;
}

static int
rndr(struct lowdown_buf *ob, struct term *st,
	const struct lowdown_node *n)
{
	struct term			 stsv;
	const struct lowdown_node	*child, *nn, *in_link = st->in_link;
	struct lowdown_buf		*metatmp;
	void				*pp;
	size_t				 i, vs;
	int32_t				 entity;

	/* Current nodes we're servicing. */

	if (!rndr_stackpos_init(st, n))
		return 0;

	/*
	 * Vertical space before content.  Vertical space (>1 space) is
	 * suppressed for normal blocks when in a non-block list, as the
	 * list item handles any spacing.  Furthermore, definition list
	 * data also has its spaces suppressed because this is relegated
	 * to the title.  The root gets the vertical margin as well.
	 */

	vs = 0;
	switch (n->type) {
	case LOWDOWN_ROOT:
		for (i = 0; i < st->vmargin; i++)
			if (!HBUF_PUTSL(ob, "\n"))
				return 0;
		st->last_blank = -1;
		break;
	case LOWDOWN_BLOCKCODE:
	case LOWDOWN_BLOCKHTML:
	case LOWDOWN_BLOCKQUOTE:
	case LOWDOWN_DEFINITION:
	case LOWDOWN_DEFINITION_TITLE:
	case LOWDOWN_HEADER:
	case LOWDOWN_LIST:
	case LOWDOWN_TABLE_BLOCK:
	case LOWDOWN_PARAGRAPH:
		vs = 2;
		for (nn = n->parent; nn != NULL; nn = nn->parent) {
			if (nn->type != LOWDOWN_LISTITEM)
				continue;
			vs = (nn->rndr_listitem.flags & HLIST_FL_BLOCK) ? 2 : 1;
			break;
		}
		break;
	case LOWDOWN_MATH_BLOCK:
		vs = n->rndr_math.blockmode ? 1 : 0;
		break;
	case LOWDOWN_DEFINITION_DATA:
	case LOWDOWN_LINEBREAK:
		vs = 1;
		break;
	case LOWDOWN_HRULE:
		vs = 2;
		break;
	case LOWDOWN_LISTITEM:
		vs = 1;
		if (n->rndr_listitem.flags & HLIST_FL_BLOCK) {
			for (nn = n->parent; nn != NULL; nn = nn->parent)
				if (nn->type == LOWDOWN_LISTITEM ||
				    nn->type == LOWDOWN_DEFINITION_DATA)
					break;
			vs = nn == NULL ? 2 : 1;
		}
		break;
	default:
		break;
	}

	if (vs > 0 && !rndr_buf_vspace(st, ob, n, vs))
		return 0;

	/* Output leading content. */

	switch (n->type) {
	case LOWDOWN_IMAGE:
	case LOWDOWN_LINK:
	case LOWDOWN_LINK_AUTO:
		st->in_link = n;
		break;
	case LOWDOWN_SUPERSCRIPT:
		/*
		 * Output the superscript character.
		 */
		hbuf_truncate(st->tmp);
		if (!hbuf_puts(st->tmp, ifx_super) ||
		    !rndr_buf(st, ob, n, st->tmp, NULL))
			return 0;
		break;
	default:
		break;
	}

	/* Descend into children. */

	switch (n->type) {
	case LOWDOWN_FOOTNOTE:
		/*
		 * When rendering tables, don't actually render the
		 * footnote contents.  This is because the tables only
		 * care about footnote references.  However, keep track
		 * of what would have been printed (this value is saved
		 * and reset).
		 */
		if (st->footoff) {
			st->footsz++;
			break;
		}
		rndr_table_reset(st, &stsv, st->width);
		st->last_blank = -1;
		st->col = 0;
		if ((metatmp = hbuf_new(128)) == NULL)
			return 0;
		TAILQ_FOREACH(child, &n->children, entries) {
			st->stackpos++;
			if (!rndr(metatmp, st, child))
				return 0;
			st->stackpos--;
		}
		rndr_table_restore(st, &stsv);
		pp = recallocarray(st->foots, st->footsz,
			st->footsz + 1, sizeof(struct lowdown_buf *));
		if (pp == NULL)
			return 0;
		st->foots = pp;
		st->foots[st->footsz++] = metatmp;
		break;
	case LOWDOWN_TABLE_BLOCK:
		if (!rndr_table(ob, st, n))
			return 0;
		break;
	case LOWDOWN_META:
		if (lowdown_get_meta(n, &st->metaq) == NULL)
			return 0;
		break;
	default:
		TAILQ_FOREACH(child, &n->children, entries) {
			st->stackpos++;
			if (!rndr(ob, st, child))
				return 0;
			st->stackpos--;
		}
		break;
	}

	/* Output content. */

	switch (n->type) {
	case LOWDOWN_DOC_HEADER:
		if (!rndr_doc_header(ob, st, n))
			return 0;
		break;
	case LOWDOWN_HRULE:
		if (!rndr_hrule(st, ob, ifx_hrule, n, NULL))
			return 0;
		break;
	case LOWDOWN_FOOTNOTE:
		/*
		 * This is just the footnote number, not the footnote
		 * contents itself.
		 */
		hbuf_truncate(st->tmp);
		if (!hbuf_printf(st->tmp, "%s%zu%s", ifx_fref_left,
		    st->footsz, ifx_fref_right))
			return 0;
		if (!rndr_buf(st, ob, n, st->tmp, &sty_fref))
			return 0;
		break;
	case LOWDOWN_RAW_HTML:
		if (!rndr_buf(st, ob, n, &n->rndr_raw_html.text, NULL))
			return 0;
		break;
	case LOWDOWN_MATH_BLOCK:
		if (!rndr_buf(st, ob, n, &n->rndr_math.text, NULL))
			return 0;
		break;
	case LOWDOWN_ENTITY:
		entity = entity_find_iso(&n->rndr_entity.text);
		if (entity > 0) {
			hbuf_truncate(st->tmp);
			if (!rndr_entity(st->tmp, entity))
				return 0;
			if (!rndr_buf(st, ob, n, st->tmp, NULL))
				return 0;
		} else {
			if (!rndr_buf(st, ob, n,
			     &n->rndr_entity.text, &sty_bad_ent))
				return 0;
		}
		break;
	case LOWDOWN_BLOCKCODE:
		if (!rndr_buf(st, ob, n, &n->rndr_blockcode.text, NULL))
			return 0;
		break;
	case LOWDOWN_BLOCKHTML:
		if (!rndr_buf(st, ob, n, &n->rndr_blockhtml.text, NULL))
			return 0;
		break;
	case LOWDOWN_CODESPAN:
		if (!rndr_buf(st, ob, n, &n->rndr_codespan.text, NULL))
			return 0;
		break;
	case LOWDOWN_LINK_AUTO:
		if (st->opts & LOWDOWN_SHORTLINK) {
			hbuf_truncate(st->tmp);
			if (!hbuf_shortlink
			    (st->tmp, &n->rndr_autolink.link))
				return 0;
			if (!rndr_buf(st, ob, n, st->tmp, NULL))
				return 0;
		} else {
			if (!rndr_buf(st, ob, n,
			     &n->rndr_autolink.link, NULL))
				return 0;
		}
		break;
	case LOWDOWN_LINK:
		/*
		 * The child content of the link has already been
		 * produced to the output buffer.  Inhibit printing the
		 * link address if requested for all links or if a
		 * relative address and requested only for those.
		 */

		if ((st->opts & LOWDOWN_NOLINK) ||
		    ((st->opts & LOWDOWN_NORELLINK) &&
		     hbuf_isrellink(&n->rndr_link.link)))
			break;

		/* Separate between text and link address. */

		hbuf_truncate(st->tmp);
		if (!hbuf_puts(st->tmp, ifx_link_sep) ||
		    !rndr_buf(st, ob, n, st->tmp, NULL))
			return 0;

		/* Format the link address. */

		if (st->opts & LOWDOWN_SHORTLINK) {
			hbuf_truncate(st->tmp);
			if (!hbuf_shortlink
			    (st->tmp, &n->rndr_link.link))
				return 0;
			if (!rndr_buf(st, ob, n, st->tmp, NULL))
				return 0;
		} else {
			if (!rndr_buf(st, ob, n,
			     &n->rndr_link.link, NULL))
				return 0;
		}
		break;
	case LOWDOWN_IMAGE:
		if (!rndr_image(st, ob, n))
			return 0;
		break;
	case LOWDOWN_NORMAL_TEXT:
		if (!rndr_buf(st, ob, n, &n->rndr_normal_text.text,
		    NULL))
			return 0;
		break;
	default:
		break;
	}

	switch (n->type) {
	case LOWDOWN_IMAGE:
	case LOWDOWN_LINK:
	case LOWDOWN_LINK_AUTO:
		st->in_link = in_link;
		break;
	case LOWDOWN_ROOT:
		/*
		 * If there are footnotes, begin by offsetting with
		 * vertical space.  Then, if there's a footnote block
		 * header, output that followed by vertical space.
		 * Lastly, output the footnotes themselves.
		 */

		if (st->footsz && !rndr_buf_vspace(st, ob, n, 2))
			return 0;
		if (st->footsz) {
			if (!rndr_hrule(st, ob, ifx_foot, n, &sty_foot))
				return 0;
			if (!rndr_buf_vspace(st, ob, n, 2))
				return 0;
		}
		for (i = 0; i < st->footsz; i++)
			if (!hbuf_putb(ob, st->foots[i]) ||
			    !HBUF_PUTSL(ob, "\n"))
				return 0;
		if (!rndr_buf_vspace(st, ob, n, 1))
			return 0;

		/* Strip trailing newlines but for the vmargin. */

		while (ob->size && ob->data[ob->size - 1] == '\n')
			ob->size--;
		if (!HBUF_PUTSL(ob, "\n"))
			return 0;
		for (i = 0; i < st->vmargin; i++)
			if (!HBUF_PUTSL(ob, "\n"))
				return 0;
		break;
	default:
		break;
	}

	return 1;
}

int
lowdown_term_rndr(struct lowdown_buf *ob,
	void *arg, const struct lowdown_node *n)
{
	struct term	*st = arg;
	int		 rc;

	TAILQ_INIT(&st->metaq);
	st->stackpos = 0;
	st->in_link = NULL;
	rc = rndr(ob, st, n);
	rndr_free_footnotes(st);
	lowdown_metaq_free(&st->metaq);
	return rc;
}

void *
lowdown_term_new(const struct lowdown_opts *opts)
{
	struct term	*st;

	if ((st = calloc(1, sizeof(struct term))) == NULL)
		return NULL;

	if (opts != NULL) {
		/*
		 * Compute the width of the content pre-padding.  If
		 * zero, limit to 80 or the number of terminal columns.
		 * Otherwise, truncate to the number of columns.
		 */

		if (opts->term.width == 0) {
			if ((st->width = opts->term.cols) > 80)
				st->width = 80;
		} else if (opts->term.width > opts->term.cols) {
			st->width = opts->term.cols;
		} else
			st->width = opts->term.width;

		/*
		 * Compute the horizontal margin: either as given or, if
		 * centred, computed from the content width.
		 */

		if (opts->term.centre && st->width < opts->term.cols)
			st->hmargin = (opts->term.cols - st->width) / 2;
		else
			st->hmargin = opts->term.hmargin;

		st->hpadding = opts->term.hpadding;
		st->vmargin = opts->term.vmargin;
		st->opts = opts->oflags;
	} else {
		st->width = 80;
		st->hpadding = 4;
	}

	if (st->hpadding >= st->width)
		st->width = 1;
	else
		st->width -= st->hpadding;

	if ((st->tmp = hbuf_new(32)) == NULL) {
		free(st);
		return NULL;
	}
	return st;
}

void
lowdown_term_free(void *arg)
{
	struct term	*st = arg;

	if (st == NULL)
		return;

	hbuf_free(st->tmp);
	free(st->buf);
	free(st->stack);
	free(st);
}
