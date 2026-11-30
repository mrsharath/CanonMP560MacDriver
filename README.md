# Canon PIXMA MP560 driver for macOS

A small CUPS driver that lets a current Mac print to a Canon PIXMA MP560
over USB. Canon never shipped a driver for recent macOS versions, and the
printer speaks no PostScript, PCL, PDF or AirPrint, so macOS can't drive it
out of the box.

It has three parts:

* `rastertomp560`, a CUPS filter that converts CUPS raster into the
  printer's native command stream (Canon "BJRaster3": `ESC (` setup
  commands, multi-line raster blocks with PackBits compression, wrapped in
  the IVEC XML job envelope the MP5xx series expects).
* `commandtomp560`, a CUPS command filter for `ReportLevels`. It and
  `rastertomp560` (at the start of each job) ask the printer for its ink
  status with an IVEC `GetStatus` request on the USB back channel and report
  the BSCCe `CIR:` levels as CUPS `marker-*` attributes, so macOS can show
  them. The MP560 reports levels coarsely, so expect values like 100 or 40.
* `CanonMP560.ppd`, a PPD that matches the printer's IEEE 1284 device ID
  (`MFG:Canon;MDL:MP560 series;CMD:BJL,BJRaster3,...`). It uses macOS's
  built-in `cgpdftoraster` and the standard `usb` backend.

## What works

| Setting | Options |
|---|---|
| Quality | Draft (300 dpi), Normal (600 dpi) |
| Color | Color (CMYK, 3-level cyan/magenta at 600 dpi), Grayscale (black ink only) |
| Paper | Letter, Legal, A4, A5, B5 (JIS), Executive, 4x6, 5x7 |
| Source | Automatic, Rear tray, Cassette |
| Two-sided | Off, Long-Edge Binding, Short-Edge Binding (built-in duplex unit) |
| Media | Plain paper |
| Ink levels | Shown in Printers & Scanners > Options & Supplies > Supply Levels |

Tested on a real MP560 over USB: the 600 dpi colour test page and a
two-sided (long-edge) 4-page job print correctly on Letter plain paper,
and ink levels show up in macOS Supply Levels.

Not supported yet: photo paper modes, borderless printing, and ink levels
over Wi-Fi. Margins are 10 pt left/right, 9 pt top and 15 pt bottom.

## Build and test

Needs the Xcode command line tools.

```bash
make
```

```bash
make test
```

`make test` renders a test chart through `cupsfilter` with the PPD, runs the
filter, and decodes the resulting printer stream back into images under
`tests/out/` (with `tools/mp560decode`) so the output can be checked without
printing.

## Install

`make install` copies files into `/Library` and needs `sudo`. `make queue` runs
`lpadmin`, which works from an admin account without `sudo`.

```bash
sudo make install
```

```bash
make queue
```

For Wi-Fi, add a second queue that sends the same printer data to the
printer's network LPD service (found through Bonjour):

```bash
make queue-wifi
```

This adds `Canon_MP560_WiFi`. Printing, quality, colour and two-sided all
work the same way. Ink levels are only read over USB, because LPD can't send
anything back to the Mac.

`make install` copies the filter to
`/Library/Printers/MP560Driver/Filter/` and the PPD to
`/Library/Printers/PPDs/Contents/Resources/`. `make queue` finds the printer
on USB with `lpinfo` and adds a queue called `Canon_MP560`. You can also add
the printer from System Settings > Printers & Scanners and choose
"Canon PIXMA MP560 (rastertomp560)" as the driver.

Print the test page:

```bash
python3 tests/make-testpage.py /tmp/mp560-test.pdf letter && lp -d Canon_MP560 /tmp/mp560-test.pdf
```

To check two-sided printing (4 pages on 2 sheets; "Page N" sits at the
bottom of every page, so on long-edge output both sides read the same way up
when you flip the sheet like a book):

```bash
python3 tests/make-testpage.py /tmp/mp560-duplex.pdf letter 4 && lp -d Canon_MP560 -o Duplex=DuplexNoTumble /tmp/mp560-duplex.pdf
```

Remove everything with `sudo make uninstall`.

## Scanning

The MP560's scanner speaks Canon's own protocol, which macOS doesn't know.
SANE's `pixma` backend does, so `scan/` adds two ways to use it:

* `mp560-escl.py`, a small eSCL (AirScan) bridge. It advertises the scanner
  to this Mac through Bonjour, the same way AirPrint scanners show up, and
  runs each scan with SANE's `scanimage`. Image Capture, Preview
  (File > Import from Scanner) and Printers & Scanners then see a scanner
  called "Canon MP560". It offers the flatbed at 75, 150, 300 and 600 dpi,
  colour or grayscale, any scan area, as JPEG, PNG or PDF.
* `mp560scan`, a command-line tool for one page:
  `scan/mp560scan -r 300 page.pdf` (`-g` for grayscale, `-a x,y,w,h` in mm
  for an area, up to 2400 dpi).

Both work with the printer on Wi-Fi (BJNP, found as `CanonMP560.local`; edit
`scan/sane.d/pixma.conf` if yours has another name) or on USB.

Install SANE from Homebrew, then the bridge. Both install for your user
only and need no `sudo`:

```bash
brew install sane-backends
```

```bash
make -C scan install
```

This copies the bridge to `~/Library/Application Support/MP560Scan/` and
starts it at login with a LaunchAgent. It listens on port 8560 and is only
advertised to this Mac; `make -C scan install SHARE=1` also advertises it to
other devices on the network. `make -C scan status` shows whether it's
running (log: `~/Library/Logs/MP560Scan.log`), and `make -C scan uninstall`
removes it.

Tested on a real MP560 over Wi-Fi: JPEG and PDF scans through the eSCL
bridge, cancelling a scan part way, and a full-page colour scan through
ImageCaptureCore (the framework Image Capture uses; `make -C scan test-ica`
repeats it). A full page takes about 20 seconds at 150 dpi.

## Troubleshooting

* Job errors show up in `/var/log/cups/error_log`. Run
  `sudo cupsctl --debug-logging` for the filter's `DEBUG:` lines.
* To look at exactly what would be sent to the printer, run the filter on a
  raster file and decode it:
  `./build/mp560decode -v stream.bin out` lists every command and writes
  `out-1.ppm`.

* `./build/mp560usb` prints the printer's USB device ID, and
  `./build/mp560usb send file.xml` sends raw data and prints the replies
  (use it only while nothing is printing).
* To refresh the ink levels by hand:
  `printf '#CUPS-COMMAND\nReportLevels\n' > /tmp/levels.cmd && lp -d Canon_MP560 -o document-format=application/vnd.cups-command /tmp/levels.cmd`

* Scanning: run the bridge in the foreground with `make -C scan run` to see
  every eSCL request, or test SANE directly with
  `SANE_CONFIG_DIR=scan/sane.d scanimage -L`.

## Credits and licence

The command sequence follows the reverse-engineered MP560 description in
[Gutenprint](https://gimp-print.sourceforge.io/)'s `print-canon.c`. This is
an independent, much smaller implementation of that protocol. Scanning uses
[SANE](http://www.sane-project.org/)'s `pixma` backend through `scanimage`.
Everything here is released under
the GNU General Public License v2 or later (see `LICENSE`).
