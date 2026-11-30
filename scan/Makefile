# Scanner bridge for the Canon PIXMA MP560. Installs per user, no sudo.

LABEL    = io.github.mrsharath.mp560scan
SUPPORT  = $(HOME)/Library/Application Support/MP560Scan
AGENT    = $(HOME)/Library/LaunchAgents/$(LABEL).plist
LOG      = $(HOME)/Library/Logs/MP560Scan.log
PORT    ?= 8560
NAME    ?= Canon MP560
# Set SHARE=1 to let other Macs and iPhones on the network use the scanner too.
SHARE   ?=

install:
	@test -x /opt/homebrew/bin/scanimage -o -x /usr/local/bin/scanimage || \
	  { echo "Install SANE first: brew install sane-backends"; exit 1; }
	mkdir -p "$(SUPPORT)/sane.d" "$(HOME)/Library/LaunchAgents" "$(HOME)/Library/Logs"
	install -m 755 mp560-escl.py mp560scan "$(SUPPORT)/"
	install -m 644 sane.d/dll.conf sane.d/pixma.conf "$(SUPPORT)/sane.d/"
	sed -e 's|@SUPPORT@|$(SUPPORT)|g' -e 's|@LABEL@|$(LABEL)|g' -e 's|@LOG@|$(LOG)|g' \
	    -e 's|@PORT@|$(PORT)|g' -e 's|@NAME@|$(NAME)|g' \
	    -e 's|@SHARE@|$(if $(SHARE),<string>--share</string>,)|g' \
	    mp560scan.plist.in > "$(AGENT)"
	-launchctl bootout gui/$$(id -u)/$(LABEL) 2>/dev/null
	launchctl bootstrap gui/$$(id -u) "$(AGENT)"
	@echo "Scanner bridge running. Open Image Capture or Preview > File > Import from Scanner."

uninstall:
	-launchctl bootout gui/$$(id -u)/$(LABEL)
	rm -f "$(AGENT)"
	rm -rf "$(SUPPORT)"

status:
	@launchctl print gui/$$(id -u)/$(LABEL) 2>/dev/null | grep -E 'state|pid' || echo "not running"
	@curl -s -m 5 http://localhost:$(PORT)/eSCL/ScannerStatus | grep -o '<pwg:State>[^<]*' | sed 's/<pwg:State>/scanner: /'
	@tail -n 5 "$(LOG)" 2>/dev/null || true

# Run the bridge in the foreground from the checkout, for debugging.
run:
	/usr/bin/python3 mp560-escl.py -v --port $(PORT) --name "$(NAME)"

# Scan a page through ImageCaptureCore (the framework Image Capture uses).
test-ica:
	mkdir -p ../build
	swiftc -O -o ../build/ica-scan-test ica-scan-test.swift
	../build/ica-scan-test ../build 150

.PHONY: install uninstall status run test-ica
