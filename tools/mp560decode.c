/*
 * mp560decode - parse an MP560 BJRaster3 stream produced by rastertomp560,
 * list its commands and render each page back to a PPM image so the output
 * can be checked without wasting paper.
 *
 *   mp560decode [-v] stream.bin [out-prefix]
 *
 * Writes <out-prefix>-<page>.ppm (default prefix "page"). Exit status is
 * non-zero if the stream is malformed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char *buf;
static size_t len, pos;
static int verbose;

static int fail(const char *m)
{
  fprintf(stderr, "decode error at offset %zu: %s\n", pos, m);
  exit(2);
}

typedef struct { char name; int bits; int lvl_max; unsigned char *img; } plane_t;

static int unpack_line(const unsigned char *p, size_t n, size_t *used, unsigned char *o, size_t omax)
{
  /* PackBits until 0x80 terminator */
  size_t i = 0, w = 0;
  while (1) {
    if (i >= n) fail("unterminated raster line");
    signed char c = (signed char)p[i++];
    if (c == -128) break;
    if (c >= 0) {
      size_t cnt = (size_t)c + 1;
      if (i + cnt > n) fail("literal overruns block");
      for (size_t k = 0; k < cnt; k++) { if (w < omax) o[w] = p[i + k]; w++; }
      i += cnt;
    } else {
      size_t cnt = (size_t)(1 - c);
      if (i >= n) fail("repeat overruns block");
      for (size_t k = 0; k < cnt; k++) { if (w < omax) o[w] = p[i]; w++; }
      i++;
    }
  }
  *used = i;
  if (w > omax) fail("line longer than page width");
  return (int)w;
}

int main(int argc, char **argv)
{
  int a = 1;
  if (a < argc && !strcmp(argv[a], "-v")) { verbose = 1; a++; }
  if (a >= argc) { fprintf(stderr, "usage: %s [-v] stream.bin [prefix]\n", argv[0]); return 1; }
  const char *prefix = a + 1 < argc ? argv[a + 1] : "page";
  FILE *f = fopen(argv[a], "rb");
  if (!f) { perror(argv[a]); return 1; }
  fseek(f, 0, SEEK_END); len = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
  buf = malloc(len + 1);
  if (fread(buf, 1, len, f) != len) { perror("read"); return 1; }
  fclose(f);

  int page = 0, dpi = 0, lpb = 0, nch = 0, width_px = 0, height_px = 0;
  int ylines = 0;
  int bits_for[256] = {0};
  plane_t planes[8];
  char order[9] = "";
  int fcount = 0;
  int saw_start = 0, saw_end = 0;

  while (pos < len) {
    if (buf[pos] == '<') {
      const char *end = memmem(buf + pos, len - pos, "</cmd>", 6);
      if (!end) fail("unterminated XML");
      size_t n = (size_t)((const unsigned char *)end - (buf + pos)) + 6;
      if (memmem(buf + pos, n, "StartJob", 8)) saw_start = 1;
      if (memmem(buf + pos, n, "EndJob", 6)) saw_end = 1;
      if (verbose) printf("XML %zu bytes\n", n);
      pos += n;
      continue;
    }
    if (buf[pos] == 0x0c) {
      if (verbose) printf("FF (eject) page %d\n", page);
      /* write page */
      if (nch && width_px) {
        char fn[512];
        snprintf(fn, sizeof fn, "%s-%d.ppm", prefix, page);
        FILE *o = fopen(fn, "wb");
        int H = ylines;
        fprintf(o, "P6\n%d %d\n255\n", width_px, H);
        for (int y = 0; y < H; y++)
          for (int x = 0; x < width_px; x++) {
            double c = 0, m = 0, yy = 0, k = 0;
            for (int i = 0; i < nch; i++) {
              double v = planes[i].img[(size_t)y * width_px + x] / (double)planes[i].lvl_max;
              switch (planes[i].name) {
                case 'C': c = v; break; case 'M': m = v; break;
                case 'Y': yy = v; break; case 'K': k = v; break;
              }
            }
            double r = (1 - c) * (1 - k), g = (1 - m) * (1 - k), b = (1 - yy) * (1 - k);
            putc((int)(r * 255), o); putc((int)(g * 255), o); putc((int)(b * 255), o);
          }
        fclose(o);
        printf("page %d: %dx%d px at %d dpi, %d channels (%s), %d raster blocks -> %s\n",
               page, width_px, H, dpi, nch, order, fcount, fn);
        for (int i = 0; i < nch; i++) free(planes[i].img);
      }
      nch = 0; fcount = 0; ylines = 0;
      pos++;
      continue;
    }
    if (buf[pos] != 0x1b) fail("expected ESC");
    if (pos + 1 >= len) fail("truncated");
    unsigned char c1 = buf[pos + 1];
    if (c1 == '@') { if (verbose) printf("ESC @\n"); pos += 2; continue; }
    if (c1 == '[') {
      if (pos + 7 > len) fail("truncated ESC [");
      int arg = buf[pos + 6];
      if (verbose) printf("ESC [K %02x\n", arg);
      pos += 7;
      if (arg == 0x1f) {
        const char *e = memmem(buf + pos, len - pos, "BJLEND\n", 7);
        if (!e) fail("unterminated BJL");
        size_t n = (size_t)((const unsigned char *)e - (buf + pos)) + 7;
        if (verbose) printf("  BJL: %.*s", (int)n, buf + pos);
        pos += n;
      }
      continue;
    }
    if (c1 != '(') fail("unknown escape");
    if (pos + 5 > len) fail("truncated command");
    unsigned char cmd = buf[pos + 2];
    size_t n = buf[pos + 3] | (buf[pos + 4] << 8);
    const unsigned char *p = buf + pos + 5;
    if (pos + 5 + n > len) fail("command overruns stream");
    if (verbose && cmd != 'F') {
      printf("ESC (%c len %zu:", cmd, n);
      for (size_t i = 0; i < n && i < 48; i++) printf(" %02x", p[i]);
      printf("\n");
    }
    switch (cmd) {
      case 'q': page++; break;
      case 'd': dpi = (p[2] << 8) | p[3]; break;
      case 't':
        if (n != 42) fail("ESC (t length");
        bits_for['C'] = p[3] & 0x1f; bits_for['M'] = p[6] & 0x1f;
        bits_for['Y'] = p[9] & 0x1f; bits_for['K'] = p[12] & 0x1f;
        break;
      case 'p': {
        if (n != 46) fail("ESC (p length");
        long aw = ((long)p[22] << 24) | (p[23] << 16) | (p[24] << 8) | p[25];
        long al = ((long)p[26] << 24) | (p[27] << 16) | (p[28] << 8) | p[29];
        width_px = (int)(aw * dpi / 600);
        height_px = (int)(al * dpi / 600);
        break;
      }
      case 'J': lpb = p[0]; break;
      case 'L':
        nch = (int)n;
        if (nch > 8) fail("too many channels");
        memcpy(order, p, n); order[n] = 0;
        for (int i = 0; i < nch; i++) {
          planes[i].name = (char)p[i];
          planes[i].bits = bits_for[p[i]];
          planes[i].lvl_max = planes[i].bits == 2 ? 2 : 1;
          planes[i].img = calloc((size_t)width_px * (height_px + lpb), 1);
        }
        break;
      case 'F': {
        int ch = fcount % nch;
        if (!nch || !lpb) fail("raster before setup");
        size_t off = 0;
        int linebytes = planes[ch].bits == 2 ? (width_px + 4) / 5 + 2 : (width_px + 7) / 8;
        unsigned char *line = calloc((size_t)linebytes + 256, 1);
        int base = (fcount / nch) * lpb;
        for (int l = 0; l < lpb; l++) {
          size_t used;
          memset(line, 0, (size_t)linebytes + 256);
          unpack_line(p + off, n - off, &used, line, (size_t)linebytes + 255);
          off += used;
          int y = base + l;
          if (y >= height_px + lpb) fail("too many lines");
          unsigned char *dst = planes[ch].img + (size_t)y * width_px;
          for (int x = 0; x < width_px; x++) {
            int v;
            if (planes[ch].bits == 2) {
              static const int div[5] = { 81, 27, 9, 3, 1 };
              int byte = line[x / 5];
              if (byte > 242) fail("invalid 3-level byte");
              v = (byte / div[x % 5]) % 3;
            } else {
              v = (line[x >> 3] >> (7 - (x & 7))) & 1;
            }
            dst[x] = (unsigned char)v;
          }
        }
        if (off != n) fail("block has trailing bytes");
        free(line);
        fcount++;
        if (ch == nch - 1) ylines = base + lpb > height_px ? height_px : base + lpb;
        break;
      }
      default: break;
    }
    pos += 5 + n;
  }
  if (!saw_start || !saw_end) fail("missing IVEC StartJob/EndJob");
  printf("ok: %d page(s)\n", page);
  return 0;
}
