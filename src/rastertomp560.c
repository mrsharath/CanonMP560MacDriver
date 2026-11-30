/*
 * rastertomp560 - CUPS raster filter for the Canon PIXMA MP560.
 *
 * Converts CUPS raster (8-bit RGB / gray) into the Canon "BJRaster3"
 * command stream (ESC ( commands, multi-line raster blocks, PackBits)
 * wrapped in the IVEC XML job envelope the MP5xx series expects.
 *
 * The command layout follows the reverse-engineered description of the
 * MP560 in Gutenprint's print-canon.c (Copyright Michael Sweet, Robert
 * Krawitz, Gernot Ziegler and others, GPL-2.0-or-later). This file is an
 * independent implementation of that protocol and is distributed under
 * the same licence.
 *
 * Supported: plain paper, 300 dpi (Draft) and 600 dpi (Normal), colour
 * or grayscale, Letter/Legal/A4/A5/B5/Executive/4x6/5x7, rear tray,
 * cassette or automatic source selection, and automatic two-sided
 * printing (long or short edge).
 *
 * Usage (as a CUPS filter):
 *   rastertomp560 job user title copies options [file]
 */

#include <cups/cups.h>
#include <cups/raster.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mp560status.h"

/* ------------------------------------------------------------------ */
/* Printer constants (MP560 entry in Gutenprint canon-printers.h)       */
/* ------------------------------------------------------------------ */

#define MODEL_ID        3       /* "720 dpi series" command dialect      */
#define ESC_r_ARG       0x64
#define BORDER_LEFT     10      /* points */
#define BORDER_RIGHT    10
#define BORDER_TOP      9
#define BORDER_BOTTOM   15

static const char XML_START[] =
  "<?xml version=\"1.0\" encoding=\"utf-8\" ?><cmd xmlns:ivec=\"http://www.canon.com/ns/cmd/2008/07/common/\">"
  "<ivec:contents><ivec:operation>StartJob</ivec:operation><ivec:param_set servicetype=\"print\">"
  "<ivec:jobID>00000001</ivec:jobID><ivec:bidi>0</ivec:bidi></ivec:param_set></ivec:contents></cmd>"
  "<?xml version=\"1.0\" encoding=\"utf-8\" ?><cmd xmlns:ivec=\"http://www.canon.com/ns/cmd/2008/07/common/\" "
  "xmlns:vcn=\"http://www.canon.com/ns/cmd/2008/07/canon/\"><ivec:contents><ivec:operation>VendorCmd</ivec:operation>"
  "<ivec:param_set servicetype=\"print\"><vcn:ijoperation>ModeShift</vcn:ijoperation><vcn:ijmode>1</vcn:ijmode>"
  "<ivec:jobID>00000001</ivec:jobID></ivec:param_set></ivec:contents></cmd>";

static const char XML_END[] =
  "<?xml version=\"1.0\" encoding=\"utf-8\" ?><cmd xmlns:ivec=\"http://www.canon.com/ns/cmd/2008/07/common/\">"
  "<ivec:contents><ivec:operation>EndJob</ivec:operation><ivec:param_set servicetype=\"print\">"
  "<ivec:jobID>00000001</ivec:jobID></ivec:param_set></ivec:contents></cmd>";

/* Paper sizes known to the firmware: code for ESC (P and exact size in
 * 1/600 inch for ESC (p. */
typedef struct {
  const char *name;
  int w_pt, h_pt;         /* nominal size in points */
  unsigned char code;
  int w600, h600;
} paper_t;

static const paper_t papers[] = {
  { "Letter",    612,  792, 0x0d, 5100, 6600 },
  { "Legal",     612, 1008, 0x0f, 5100, 8400 },
  { "A4",        595,  842, 0x03, 4961, 7016 },
  { "A5",        420,  595, 0x01, 3497, 4961 },
  { "B5",        516,  729, 0x08, 4300, 6071 },
  { "Executive", 522,  756, 0x91, 4352, 6300 },
  { "4x6",       288,  432, 0x34, 2400, 3600 },
  { "5x7",       360,  504, 0x37, 3000, 4200 },
};

/* Print modes. Each channel is described by bits-per-pixel and number of
 * dot levels as reported to the printer in ESC (t. */
typedef struct {
  int bits;               /* 1 = 1 bit/pixel, 2 = 3-level packed 5px/byte */
  int levels;             /* 2 or 3 */
} ink_t;

typedef struct {
  int dpi;
  int quality;            /* ESC (c quality byte */
  int lines_per_block;    /* ESC (J */
  unsigned char t_hdr[3]; /* ESC (t header */
  ink_t c, m, y, k;
  int has_k_sub;          /* inkset slot 6 ('k') declared but unused */
} pmode_t;

static const pmode_t mode_300 = {   /* "300x300dpi", inkset 13_C2M2Y2K2 */
  300, 1, 8, { 0x80, 0x00, 0x01 },
  { 1, 2 }, { 1, 2 }, { 1, 2 }, { 1, 2 }, 0
};

static const pmode_t mode_600 = {   /* "600x600dpi", inkset 13_C3M3Y2K2y3_c */
  600, 2, 16, { 0x80, 0x80, 0x01 },
  { 2, 3 }, { 2, 3 }, { 1, 2 }, { 1, 2 }, 1
};

/* ------------------------------------------------------------------ */
/* Output helpers                                                       */
/* ------------------------------------------------------------------ */

static FILE *out;

static void put8(int v)  { putc(v & 0xff, out); }
static void put16le(int v) { put8(v); put8(v >> 8); }
static void put16be(int v) { put8(v >> 8); put8(v); }
static void put32be(long v) { put8(v >> 24); put8(v >> 16); put8(v >> 8); put8(v); }
static void putbuf(const void *p, size_t n) { fwrite(p, 1, n, out); }

/* ESC ( <cmd> <len16le> <args...> */
static void esc_cmd(int cmd, int n, const unsigned char *args)
{
  put8(0x1b); put8('('); put8(cmd); put16le(n);
  if (n) putbuf(args, n);
}

static void esc_cmd_v(int cmd, int n, ...)
{
  unsigned char a[64];
  va_list ap;
  va_start(ap, n);
  for (int i = 0; i < n; i++) a[i] = (unsigned char)va_arg(ap, int);
  va_end(ap);
  esc_cmd(cmd, n, a);
}

static void bjl_control(const char *cmd)
{
  static const unsigned char k[] = { 0x1b, '[', 'K', 0x02, 0x00, 0x00, 0x1f };
  putbuf(k, sizeof k);
  fputs("BJLSTART\nControlMode=Common\n", out);
  fputs(cmd, out);
  fputs("\nBJLEND\n", out);
}

static void reset_printer(void)
{
  static const unsigned char k[] = { 0x1b, '[', 'K', 0x02, 0x00, 0x00, 0x0f };
  bjl_control("SetSilent=OFF");
  putbuf(k, sizeof k);
}

/* ------------------------------------------------------------------ */
/* Compression                                                          */
/* ------------------------------------------------------------------ */

/* TIFF PackBits. Returns compressed length. Trailing zero bytes dropped. */
static size_t packbits(const unsigned char *in, size_t n, unsigned char *o)
{
  unsigned char *start = o;
  while (n && in[n - 1] == 0) n--;
  size_t i = 0;
  while (i < n) {
    size_t run = 1;
    while (i + run < n && run < 128 && in[i + run] == in[i]) run++;
    if (run >= 2) {
      *o++ = (unsigned char)(1 - (int)run);
      *o++ = in[i];
      i += run;
    } else {
      size_t lit = 1;
      while (i + lit < n && lit < 128) {
        if (i + lit + 1 < n && in[i + lit] == in[i + lit + 1]) break;
        lit++;
      }
      *o++ = (unsigned char)(lit - 1);
      memcpy(o, in + i, lit);
      o += lit;
      i += lit;
    }
  }
  return (size_t)(o - start);
}

/* ------------------------------------------------------------------ */
/* Raster channels                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
  char name;              /* 'C','M','Y','K' */
  ink_t ink;
  unsigned char *line;    /* packed pixel line for the current row      */
  size_t line_len;
  unsigned char *block;   /* compressed multi-line block                */
  size_t block_len, block_cap;
  int *err[2];            /* error diffusion rows (current / next)       */
  unsigned char *levels;  /* per-pixel quantised level for current row   */
} channel_t;

static void block_append(channel_t *ch, const unsigned char *p, size_t n)
{
  if (ch->block_len + n > ch->block_cap) {
    ch->block_cap = (ch->block_len + n) * 2;
    ch->block = realloc(ch->block, ch->block_cap);
    if (!ch->block) { fputs("ERROR: out of memory\n", stderr); exit(1); }
  }
  memcpy(ch->block + ch->block_len, p, n);
  ch->block_len += n;
}

/* Floyd-Steinberg error diffusion of one row of 0..255 ink amounts into
 * ch->levels (0..levels-1). Serpentine scan. */
static void dither_row(channel_t *ch, const unsigned char *val, int width, int row)
{
  int *cur = ch->err[row & 1], *nxt = ch->err[(row + 1) & 1];
  int maxl = ch->ink.levels - 1;
  memset(nxt, 0, sizeof(int) * (width + 2));
  int dir = (row & 1) ? -1 : 1;
  int x = dir > 0 ? 0 : width - 1;
  for (int n = 0; n < width; n++, x += dir) {
    int v = val[x] * 16 + cur[x + 1];         /* fixed point, x16 */
    int lvl = (v * maxl + 255 * 8) / (255 * 16);
    if (lvl < 0) lvl = 0;
    if (lvl > maxl) lvl = maxl;
    if (val[x] == 0) { ch->levels[x] = 0; continue; }  /* keep paper white */
    ch->levels[x] = (unsigned char)lvl;
    int e = v - lvl * 255 * 16 / maxl;
    cur[x + 1 + dir] += e * 7 / 16;
    nxt[x + 1 - dir] += e * 3 / 16;
    nxt[x + 1]       += e * 5 / 16;
    nxt[x + 1 + dir] += e * 1 / 16;
  }
}

/* Pack ch->levels into the printer's line format. */
static void pack_row(channel_t *ch, int width)
{
  memset(ch->line, 0, ch->line_len);
  if (ch->ink.bits == 1) {
    for (int x = 0; x < width; x++)
      if (ch->levels[x]) ch->line[x >> 3] |= (unsigned char)(0x80 >> (x & 7));
  } else {
    /* 3-level pixels, 5 per byte, base 3, leftmost pixel most significant */
    static const int w[5] = { 81, 27, 9, 3, 1 };
    for (int x = 0; x < width; x++)
      if (ch->levels[x]) ch->line[x / 5] += (unsigned char)(ch->levels[x] * w[x % 5]);
  }
}

static void channel_init(channel_t *ch, char name, ink_t ink, int width)
{
  memset(ch, 0, sizeof *ch);
  ch->name = name;
  ch->ink = ink;
  int padded = (width + 7) & ~7;
  ch->line_len = ink.bits == 1 ? (size_t)padded / 8 : (size_t)(padded + 4) / 5;
  ch->line = calloc(ch->line_len, 1);
  ch->levels = calloc(width, 1);
  ch->err[0] = calloc(width + 2, sizeof(int));
  ch->err[1] = calloc(width + 2, sizeof(int));
  ch->block_cap = ch->line_len * 2 + 64;
  ch->block = malloc(ch->block_cap);
  if (!ch->line || !ch->levels || !ch->err[0] || !ch->err[1] || !ch->block) {
    fputs("ERROR: out of memory\n", stderr);
    exit(1);
  }
}

static void channel_free(channel_t *ch)
{
  free(ch->line); free(ch->levels); free(ch->err[0]); free(ch->err[1]); free(ch->block);
}

/* ------------------------------------------------------------------ */
/* Page setup                                                           */
/* ------------------------------------------------------------------ */

static const paper_t *find_paper(int w_pt, int h_pt)
{
  for (size_t i = 0; i < sizeof papers / sizeof papers[0]; i++)
    if (abs(papers[i].w_pt - w_pt) <= 2 && abs(papers[i].h_pt - h_pt) <= 2)
      return &papers[i];
  return NULL;
}

static void write_page_header(const pmode_t *md, int mono, int slot_code,
                              const paper_t *pp, int pw_pt, int ph_pt,
                              int nch, const char *order)
{
  int page_w = pw_pt - BORDER_LEFT - BORDER_RIGHT;  /* imageable, points */
  int page_h = ph_pt - BORDER_TOP - BORDER_BOTTOM;

  esc_cmd_v('b', 1, 0x01);                         /* compression on   */
  esc_cmd_v('q', 1, 0x01);                         /* page id          */
  esc_cmd_v('d', 4, md->dpi >> 8, md->dpi & 255,   /* resolution y, x  */
                    md->dpi >> 8, md->dpi & 255);

  /* ESC (t: image format, 13 ink slots x 3 bytes */
  {
    unsigned char t[42];
    memset(t, 0, sizeof t);
    memcpy(t, md->t_hdr, 3);
    const ink_t *inks[4] = { &md->c, &md->m, &md->y, &md->k };
    for (int i = 0; i < 4; i++) {
      t[3 + i * 3 + 0] = inks[i]->bits == 2 ? (unsigned char)((1 << 5) | 2) : 1;
      t[3 + i * 3 + 2] = (unsigned char)inks[i]->levels;
    }
    if (md->has_k_sub) {
      t[3 + 6 * 3 + 0] = (1 << 5) | 2;
      t[3 + 6 * 3 + 2] = 3;
    }
    esc_cmd('t', sizeof t, t);
  }

  esc_cmd_v('c', 3, (MODEL_ID << 4) | (mono ? 1 : 0), 0x00 /* plain */, md->quality);

  /* ESC (p: page geometry, long (46 byte) form */
  {
    int unit = 600;
    put8(0x1b); put8('('); put8('p'); put16le(46);
    put16be((page_h + 1) * 5 / 6); put16be(0);
    put16be((page_w + 1) * 5 / 6); put16be(0);
    put32be(0);
    put16be(unit);
    put32be(BORDER_LEFT * unit / 72);
    put32be(BORDER_TOP * unit / 72);
    put32be((long)page_w * unit / 72);
    put32be((long)page_h * unit / 72);
    put32be(0);
    put32be(0);
    if (pp) {
      put32be(pp->w600);
      put32be(pp->h600);
    } else {
      put32be((long)pw_pt * unit / 72);
      put32be((long)ph_pt * unit / 72);
    }
  }

  esc_cmd_v('P', 6, 0x00, pp ? pp->code : 0x00, 0x00, 0x00 /* plain */, 0x01, 0x00);
  esc_cmd_v('l', 3, (MODEL_ID << 4) | (slot_code & 0x0f), 0x00, 0x00);
  esc_cmd_v('r', 1, ESC_r_ARG);
  esc_cmd_v('I', 1, 0x01);
  esc_cmd_v('J', 1, md->lines_per_block);
  esc_cmd('L', nch, (const unsigned char *)order);
}

static void flush_block(channel_t *chs, int nch, int lines_in_block, int lpb)
{
  for (int i = 0; i < nch; i++) {
    for (int l = lines_in_block; l < lpb; l++) {
      unsigned char t = 0x80;
      block_append(&chs[i], &t, 1);
    }
    put8(0x1b); put8('('); put8('F'); put16le((int)chs[i].block_len);
    putbuf(chs[i].block, chs[i].block_len);
    chs[i].block_len = 0;
  }
}

/* ------------------------------------------------------------------ */
/* Colour conversion                                                    */
/* ------------------------------------------------------------------ */

/* Simple device-RGB -> CMYK with full gray-component replacement, so text
 * and gray areas print with black ink only. */
static void rgb_to_cmyk(int r, int g, int b, unsigned char *c, unsigned char *m,
                        unsigned char *y, unsigned char *k)
{
  int cc = 255 - r, mm = 255 - g, yy = 255 - b;
  int kk = cc < mm ? cc : mm;
  if (yy < kk) kk = yy;
  *c = (unsigned char)(cc - kk);
  *m = (unsigned char)(mm - kk);
  *y = (unsigned char)(yy - kk);
  *k = (unsigned char)kk;
}

/* ------------------------------------------------------------------ */
/* Main                                                                 */
/* ------------------------------------------------------------------ */

static volatile sig_atomic_t canceled = 0;
static void on_term(int s) { (void)s; canceled = 1; }

int main(int argc, char *argv[])
{
  int fd = 0;
  if (argc < 6 || argc > 7) {
    fprintf(stderr, "Usage: %s job user title copies options [file]\n", argv[0]);
    return 1;
  }
  if (argc == 7 && (fd = open(argv[6], O_RDONLY)) < 0) {
    fprintf(stderr, "ERROR: Unable to open raster file: %s\n", strerror(errno));
    return 1;
  }
  signal(SIGTERM, on_term);
  setbuf(stderr, NULL);
  out = stdout;

  cups_raster_t *ras = cupsRasterOpen(fd, CUPS_RASTER_READ);
  if (!ras) { fputs("ERROR: Unable to read raster stream\n", stderr); return 1; }

  cups_page_header2_t h;
  int page = 0;
  unsigned char *row = NULL;

  while (!canceled && cupsRasterReadHeader2(ras, &h)) {
    page++;
    fprintf(stderr, "PAGE: %d %d\n", page, h.NumCopies ? (int)h.NumCopies : 1);

    if (h.cupsBitsPerColor != 8) {
      fprintf(stderr, "ERROR: Unsupported bits per color %u\n", h.cupsBitsPerColor);
      return 1;
    }
    int cs = (int)h.cupsColorSpace;
    int gray_in = (cs == CUPS_CSPACE_W || cs == CUPS_CSPACE_SW || cs == CUPS_CSPACE_K);
    int rgb_in = (cs == CUPS_CSPACE_RGB || cs == CUPS_CSPACE_SRGB || cs == CUPS_CSPACE_ADOBERGB);
    if ((!gray_in && !rgb_in) || h.cupsColorOrder != CUPS_ORDER_CHUNKED) {
      fprintf(stderr, "ERROR: Unsupported color space %d / order %d\n", cs, (int)h.cupsColorOrder);
      return 1;
    }
    int bpp = gray_in ? 1 : 3;
    int mono = gray_in;

    int dpi = (int)h.HWResolution[0];
    const pmode_t *md = dpi <= 300 ? &mode_300 : &mode_600;
    if ((int)h.HWResolution[0] != md->dpi || (int)h.HWResolution[1] != md->dpi)
      fprintf(stderr, "WARNING: raster is %ux%u dpi; printing as %d dpi\n",
              h.HWResolution[0], h.HWResolution[1], md->dpi);

    int pw_pt = (int)h.PageSize[0], ph_pt = (int)h.PageSize[1];
    const paper_t *pp = find_paper(pw_pt, ph_pt);
    if (pp) { pw_pt = pp->w_pt; ph_pt = pp->h_pt; }
    else fprintf(stderr, "WARNING: page size %dx%d pt is not a known MP560 size\n", pw_pt, ph_pt);

    /* MediaPosition: 0 = automatic, 1 = rear tray, 2 = cassette */
    int slot_code = h.MediaPosition == 1 ? 0x4 : h.MediaPosition == 2 ? 0x8 : 0xe;

    int page_w_pt = pw_pt - BORDER_LEFT - BORDER_RIGHT;
    int page_h_pt = ph_pt - BORDER_TOP - BORDER_BOTTOM;
    int out_w = page_w_pt * md->dpi / 72;
    int out_h = page_h_pt * md->dpi / 72;

    /* Raster -> printer pixel mapping. macOS cgpdftoraster renders only
     * the imaging box; other RIPs may render the whole sheet. Work out
     * where the raster's top-left corner sits on the paper. */
    double org_x = 0, org_y = 0;   /* points from paper left / top edge */
    {
      double bw = h.cupsImagingBBox[2] - h.cupsImagingBBox[0];
      double bh = h.cupsImagingBBox[3] - h.cupsImagingBBox[1];
      double rw = h.cupsWidth * 72.0 / h.HWResolution[0];
      double rh = h.cupsHeight * 72.0 / h.HWResolution[1];
      if (bw > 0 && bh > 0 && rw < h.PageSize[0] - 2 && rw <= bw + 2 && rh <= bh + 2) {
        org_x = h.cupsImagingBBox[0];
        org_y = h.PageSize[1] - h.cupsImagingBBox[3];
      }
    }
    double sx = (double)h.HWResolution[0] / md->dpi;
    double sy = (double)h.HWResolution[1] / md->dpi;
    int x0 = (int)((BORDER_LEFT - org_x) * h.HWResolution[0] / 72.0 + 0.5);
    int y0 = (int)((BORDER_TOP - org_y) * h.HWResolution[1] / 72.0 + 0.5);
    fprintf(stderr, "DEBUG: raster %ux%u @%u dpi, origin %.1f,%.1f pt, printing %dx%d @%d dpi%s\n",
            h.cupsWidth, h.cupsHeight, h.HWResolution[0], org_x, org_y, out_w, out_h,
            md->dpi, mono ? " gray" : " color");

    channel_t chs[4];
    int nch;
    char order[5];
    if (mono) {
      channel_init(&chs[0], 'K', md->k, out_w);
      nch = 1; strcpy(order, "K");
    } else {
      channel_init(&chs[0], 'C', md->c, out_w);
      channel_init(&chs[1], 'M', md->m, out_w);
      channel_init(&chs[2], 'Y', md->y, out_w);
      channel_init(&chs[3], 'K', md->k, out_w);
      nch = 4; strcpy(order, "CMYK");
    }

    /* Two-sided printing. The duplexer turns the sheet over along its
     * long edge, so for long-edge binding every back side (2nd, 4th ...
     * page) is rotated 180 degrees. Short-edge binding needs no rotation. */
    int duplex = h.Duplex != 0;
    int rotate = duplex && !h.Tumble && (page % 2) == 0;

    if (page == 1) {
      if (mp560_status_available())
        mp560_query_levels(5.0);                   /* ink levels for macOS */
      putbuf(XML_START, sizeof XML_START - 1);
      reset_printer();
      if (duplex)                                  /* ESC ($: duplex on */
        esc_cmd_v('$', 9, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02);
    }
    fprintf(stderr, "DEBUG: page %d %s%s\n", page, duplex ? "duplex" : "simplex",
            duplex ? (h.Tumble ? " short-edge" : " long-edge") : "");
    write_page_header(md, mono, slot_code, pp, pw_pt, ph_pt, nch, order);

    row = realloc(row, h.cupsBytesPerLine);
    unsigned char *val[4];
    for (int i = 0; i < 4; i++) val[i] = calloc(out_w, 1);
    unsigned char *pkbuf = malloc(chs[0].line_len * 2 + 16);
    size_t pkcap = chs[0].line_len * 2 + 16;
    for (int i = 1; i < nch; i++)
      if (chs[i].line_len * 2 + 16 > pkcap) { pkcap = chs[i].line_len * 2 + 16; pkbuf = realloc(pkbuf, pkcap); }

    /* For rotated pages the whole raster is buffered first. */
    unsigned char *pagebuf = NULL;
    if (rotate) {
      pagebuf = malloc((size_t)h.cupsBytesPerLine * h.cupsHeight);
      if (!pagebuf) { fputs("ERROR: out of memory\n", stderr); return 1; }
      for (unsigned r = 0; r < h.cupsHeight; r++) {
        unsigned char *dst = pagebuf + (size_t)r * h.cupsBytesPerLine;
        if (cupsRasterReadPixels(ras, dst, h.cupsBytesPerLine) != h.cupsBytesPerLine)
          memset(dst, cs == CUPS_CSPACE_K ? 0 : 255, h.cupsBytesPerLine);
      }
    }

    unsigned src_y = rotate ? h.cupsHeight : 0;
    int have_row = rotate;
    int lines_in_block = 0;
    for (int y = 0; y < out_h && !canceled; y++) {
      int yo = rotate ? out_h - 1 - y : y;
      int want = y0 + (int)(yo * sy);
      /* read raster rows up to the one we need */
      while (want >= 0 && src_y <= (unsigned)want && src_y < h.cupsHeight) {
        if (cupsRasterReadPixels(ras, row, h.cupsBytesPerLine) != h.cupsBytesPerLine) {
          memset(row, gray_in && cs == CUPS_CSPACE_K ? 0 : 255, h.cupsBytesPerLine);
        }
        src_y++;
        have_row = 1;
      }
      int blank_src = !have_row || want < 0 || (unsigned)want >= h.cupsHeight;
      const unsigned char *src = rotate && !blank_src
                                 ? pagebuf + (size_t)want * h.cupsBytesPerLine : row;

      for (int x = 0; x < out_w; x++) {
        int sxp = x0 + (int)((rotate ? out_w - 1 - x : x) * sx);
        unsigned char c = 0, m = 0, yy = 0, k = 0;
        if (!blank_src && sxp >= 0 && (unsigned)sxp < h.cupsWidth) {
          const unsigned char *p = src + sxp * bpp;
          if (gray_in)
            k = cs == CUPS_CSPACE_K ? p[0] : (unsigned char)(255 - p[0]);
          else
            rgb_to_cmyk(p[0], p[1], p[2], &c, &m, &yy, &k);
        }
        if (mono) val[0][x] = k;
        else { val[0][x] = c; val[1][x] = m; val[2][x] = yy; val[3][x] = k; }
      }

      for (int i = 0; i < nch; i++) {
        dither_row(&chs[i], val[i], out_w, y);
        pack_row(&chs[i], out_w);
        size_t n = packbits(chs[i].line, chs[i].line_len, pkbuf);
        block_append(&chs[i], pkbuf, n);
        unsigned char t = 0x80;                   /* end of line */
        block_append(&chs[i], &t, 1);
      }
      if (++lines_in_block == md->lines_per_block) {
        flush_block(chs, nch, lines_in_block, md->lines_per_block);
        lines_in_block = 0;
      }
    }
    if (lines_in_block)
      flush_block(chs, nch, lines_in_block, md->lines_per_block);

    /* drain any rows we did not use */
    while (src_y < h.cupsHeight) {
      cupsRasterReadPixels(ras, row, h.cupsBytesPerLine);
      src_y++;
    }

    free(pagebuf);

    put8(0x0c);                                   /* eject */
    esc_cmd_v('b', 1, 0x00);

    for (int i = 0; i < 4; i++) free(val[i]);
    free(pkbuf);
    for (int i = 0; i < nch; i++) channel_free(&chs[i]);
    fflush(out);
  }

  if (page > 0) {
    put8(0x1b); put8('@');
    putbuf(XML_END, sizeof XML_END - 1);
  } else {
    fputs("ERROR: No pages found\n", stderr);
  }
  fflush(out);
  free(row);
  cupsRasterClose(ras);
  if (fd) close(fd);
  return page > 0 ? 0 : 1;
}
