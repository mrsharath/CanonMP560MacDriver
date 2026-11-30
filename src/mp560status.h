/*
 * mp560status.h - ink level query for the Canon PIXMA MP560.
 *
 * The printer answers an IVEC "GetStatus" request on the USB back channel
 * with an XML reply holding a BSCCe status string, e.g.
 *
 *   BST:00;...;CTK:PBK,SET,/,M,SET,/,Y,SET,/,BK,SET,/,C,SET;
 *   CIR:PBK=040,M=100,Y=100,BK=100,C=100;...
 *
 * CIR gives the remaining ink per tank in percent (the printer reports it
 * coarsely). We turn that into CUPS marker-* attributes so macOS shows the
 * levels under Printers & Scanners > Options & Supplies > Supply Levels.
 *
 * Licensed under the GNU General Public License v2 or later.
 */
#ifndef MP560STATUS_H
#define MP560STATUS_H

#include <cups/cups.h>
#include <cups/backend.h>
#include <cups/sidechannel.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

static const char MP560_GETSTATUS[] =
  "<?xml version=\"1.0\" encoding=\"utf-8\" ?><cmd xmlns:ivec=\"http://www.canon.com/ns/cmd/2008/07/common/\">"
  "<ivec:contents><ivec:operation>GetStatus</ivec:operation><ivec:param_set servicetype=\"print\">"
  "</ivec:param_set></ivec:contents></cmd>";

typedef struct { const char *code, *name, *color; } mp560_tank_t;

static const mp560_tank_t mp560_tanks[] = {
  { "PBK", "Pigment Black (PGI-220)", "#000000" },
  { "BK",  "Black (CLI-221)",         "#000000" },
  { "C",   "Cyan (CLI-221)",          "#00FFFF" },
  { "M",   "Magenta (CLI-221)",       "#FF00FF" },
  { "Y",   "Yellow (CLI-221)",        "#FFFF00" },
};
#define MP560_NTANKS (int)(sizeof mp560_tanks / sizeof mp560_tanks[0])

/* Parse the last "CIR:" field in buf into levels[] (-1 = unknown).
 * Returns 1 if a CIR field was found. */
static int mp560_parse_cir(const char *buf, int levels[MP560_NTANKS])
{
  const char *cir = NULL, *p = buf;
  while ((p = strstr(p, "CIR:")) != NULL) { cir = p + 4; p += 4; }
  if (!cir) return 0;
  for (int i = 0; i < MP560_NTANKS; i++) levels[i] = -1;
  const char *end = strchr(cir, ';');
  if (!end) end = cir + strlen(cir);
  while (cir < end) {
    const char *eq = memchr(cir, '=', (size_t)(end - cir));
    if (!eq) break;
    const char *comma = memchr(eq, ',', (size_t)(end - eq));
    if (!comma) comma = end;
    for (int i = 0; i < MP560_NTANKS; i++)
      if ((size_t)(eq - cir) == strlen(mp560_tanks[i].code) &&
          !strncmp(cir, mp560_tanks[i].code, (size_t)(eq - cir))) {
        char num[8] = "";
        size_t n = (size_t)(comma - eq - 1);
        if (n < sizeof num) { memcpy(num, eq + 1, n); num[n] = 0; }
        if (num[0] >= '0' && num[0] <= '9') {
          int v = atoi(num);
          levels[i] = v > 100 ? 100 : v;
        }
      }
    cir = comma + 1;
  }
  return 1;
}

static void mp560_report_levels(const int levels[MP560_NTANKS])
{
  fputs("ATTR: marker-names=", stderr);
  for (int i = 0; i < MP560_NTANKS; i++) fprintf(stderr, "%s\"%s\"", i ? "," : "", mp560_tanks[i].name);
  fputs("\nATTR: marker-colors=", stderr);
  for (int i = 0; i < MP560_NTANKS; i++) fprintf(stderr, "%s%s", i ? "," : "", mp560_tanks[i].color);
  fputs("\nATTR: marker-types=", stderr);
  for (int i = 0; i < MP560_NTANKS; i++) fprintf(stderr, "%sink-cartridge", i ? "," : "");
  fputs("\nATTR: marker-low-levels=", stderr);
  for (int i = 0; i < MP560_NTANKS; i++) fprintf(stderr, "%s15", i ? "," : "");
  fputs("\nATTR: marker-high-levels=", stderr);
  for (int i = 0; i < MP560_NTANKS; i++) fprintf(stderr, "%s100", i ? "," : "");
  fputs("\nATTR: marker-levels=", stderr);
  for (int i = 0; i < MP560_NTANKS; i++) fprintf(stderr, "%s%d", i ? "," : "", levels[i]);
  fputs("\n", stderr);

  int low = 0, empty = 0;
  for (int i = 0; i < MP560_NTANKS; i++) {
    if (levels[i] == 0) empty = 1;
    else if (levels[i] > 0 && levels[i] <= 15) low = 1;
  }
  fprintf(stderr, "STATE: %cmarker-supply-empty-warning\n", empty ? '+' : '-');
  fprintf(stderr, "STATE: %cmarker-supply-low-warning\n", low ? '+' : '-');
}

/* Ink status needs the USB back channel. Over Wi-Fi the queue uses LPD,
 * which is send-only, so the query is skipped there. */
static int mp560_status_available(void)
{
  const char *uri = getenv("DEVICE_URI");
  return !uri || !strncmp(uri, "usb:", 4);
}

/* Send GetStatus to the printer on stdout and read the reply from the
 * back channel. Reports levels and returns 1 on success. Does nothing
 * harmful if the backend has no back channel. */
static int mp560_query_levels(double timeout)
{
  fwrite(MP560_GETSTATUS, 1, sizeof MP560_GETSTATUS - 1, stdout);
  fflush(stdout);

  static char buf[32768];
  size_t len = 0;
  int levels[MP560_NTANKS];
  int got = 0;
  time_t start = time(NULL);
  /* Old replies may still be queued in the printer, so keep reading until
   * the line goes quiet and use the newest complete reply. */
  while (difftime(time(NULL), start) < timeout) {
    if (len > sizeof buf / 2) {               /* keep the tail only */
      memmove(buf, buf + len - sizeof buf / 4, sizeof buf / 4);
      len = sizeof buf / 4;
    }
    ssize_t n = cupsBackChannelRead(buf + len, sizeof buf - 1 - len, got ? 0.5 : 1.0);
    if (n > 0) {
      len += (size_t)n;
      buf[len] = 0;
      const char *r = NULL, *p = buf;
      while ((p = strstr(p, "GetStatusResponse")) != NULL) { r = p; p++; }
      if (r && strstr(r, "</cmd>")) got = 1;
    } else if (got) {
      break;                                  /* quiet: done */
    } else if (n < 0 && errno == EBADF) {
      break;                                  /* no back channel */
    }
  }
  if (got) {
    const char *r = NULL, *p = buf;
    while ((p = strstr(p, "GetStatusResponse")) != NULL) { r = p; p++; }
    if (mp560_parse_cir(r, levels)) {
      mp560_report_levels(levels);
      fprintf(stderr, "DEBUG: ink levels PBK=%d BK=%d C=%d M=%d Y=%d\n",
              levels[0], levels[1], levels[2], levels[3], levels[4]);
      return 1;
    }
  }
  fputs("DEBUG: no ink level reply from printer\n", stderr);
  return 0;
}

#endif
