#!/bin/bash
# Render the test page through macOS's cgpdftoraster with our PPD, run the
# filter on it, then decode the printer stream back to images. Nothing is
# sent to a printer.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=tests/out
mkdir -p "$OUT"
PPD=ppd/CanonMP560.ppd

cupstestppd -I filters -W translations "$PPD" >/dev/null || { cupstestppd -I filters -W translations "$PPD"; exit 1; }

fail=0
for size in letter a4; do
  python3 tests/make-testpage.py "$OUT/test-$size.pdf" "$size"
done

run() { # name pdf options...
  local name=$1 pdf=$2; shift 2
  local opts=()
  for o in "$@"; do opts+=(-o "$o"); done
  cupsfilter -p "$PPD" -m application/vnd.cups-raster "${opts[@]}" "$pdf" \
    > "$OUT/$name.ras" 2>"$OUT/$name.cupsfilter.log"
  ./build/rastertomp560 1 test "$name" 1 "" "$OUT/$name.ras" \
    > "$OUT/$name.bin" 2>"$OUT/$name.filter.log"
  if ./build/mp560decode "$OUT/$name.bin" "$OUT/$name" > "$OUT/$name.decode.log"; then
    echo "PASS $name: $(tail -2 "$OUT/$name.decode.log" | head -1)"
  else
    echo "FAIL $name"; cat "$OUT/$name.decode.log"; fail=1
  fi
  rm -f "$OUT/$name.ras"
}

run letter-color-600 "$OUT/test-letter.pdf" PageSize=Letter ColorModel=RGB cupsPrintQuality=Normal
run letter-gray-600  "$OUT/test-letter.pdf" PageSize=Letter ColorModel=Gray cupsPrintQuality=Normal
run letter-color-300 "$OUT/test-letter.pdf" PageSize=Letter ColorModel=RGB cupsPrintQuality=Draft
run a4-color-600     "$OUT/test-a4.pdf"     PageSize=A4 ColorModel=RGB cupsPrintQuality=Normal InputSlot=Cassette

# multi-page job
python3 tests/make-testpage.py "$OUT/two-pages.pdf" letter 2
run two-pages "$OUT/two-pages.pdf" PageSize=Letter ColorModel=Gray cupsPrintQuality=Draft

exit $fail
