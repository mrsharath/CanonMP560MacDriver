/*
 * commandtomp560 - CUPS command filter for the Canon PIXMA MP560.
 *
 * Handles the "ReportLevels" command (sent by macOS when it refreshes
 * supply levels) by asking the printer for its ink status over the USB
 * back channel and reporting it as CUPS marker-* attributes.
 *
 * Licensed under the GNU General Public License v2 or later.
 */
#include "mp560status.h"
#include <fcntl.h>
#include <unistd.h>

int main(int argc, char *argv[])
{
  FILE *in = stdin;
  if (argc < 6 || argc > 7) {
    fprintf(stderr, "Usage: %s job user title copies options [file]\n", argv[0]);
    return 1;
  }
  if (argc == 7 && !(in = fopen(argv[6], "r"))) {
    perror("ERROR: Unable to open command file");
    return 1;
  }
  setbuf(stderr, NULL);

  char line[1024];
  int status = 0;
  while (fgets(line, sizeof line, in)) {
    line[strcspn(line, "\r\n")] = 0;
    if (line[0] == '#' || !line[0]) continue;
    if (!strcasecmp(line, "ReportLevels")) {
      if (!mp560_status_available()) {
        fputs("INFO: Ink levels are only available when the printer is connected by USB\n", stderr);
        continue;
      }
      fputs("STATE: +cups-waiting-for-job-completed\n", stderr);
      if (!mp560_query_levels(10.0)) {
        fputs("WARNING: Printer did not report ink levels\n", stderr);
        status = 1;
      }
      fputs("STATE: -cups-waiting-for-job-completed\n", stderr);
    } else {
      fprintf(stderr, "INFO: Command \"%s\" is not supported\n", line);
    }
  }
  if (in != stdin) fclose(in);
  return status;
}
