CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -Wno-deprecated-declarations
ARCHS   ?= -arch arm64 -arch x86_64

PREFIX_DIR = /Library/Printers/MP560Driver
FILTER_DIR = $(PREFIX_DIR)/Filter
PPD_DIR    = /Library/Printers/PPDs/Contents/Resources
QUEUE     ?= Canon_MP560
DEVICE_URI ?= $(shell lpinfo -v 2>/dev/null | awk '/usb:\/\/Canon\/MP560/ {print $$2; exit}')
WIFI_QUEUE ?= Canon_MP560_WiFi
WIFI_URI  ?= $(shell lpinfo -v 2>/dev/null | awk '/dnssd:\/\/Canon%20MP560/ {print $$2; exit}')

BUILD = build

all: $(BUILD)/rastertomp560 $(BUILD)/commandtomp560 $(BUILD)/mp560decode $(BUILD)/mp560usb

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/rastertomp560: src/rastertomp560.c src/mp560status.h | $(BUILD)
	$(CC) $(CFLAGS) $(ARCHS) -o $@ $< -lcups

$(BUILD)/commandtomp560: src/commandtomp560.c src/mp560status.h | $(BUILD)
	$(CC) $(CFLAGS) $(ARCHS) -o $@ $< -lcups

$(BUILD)/mp560usb: tools/mp560usb.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $< -framework IOKit -framework CoreFoundation

$(BUILD)/mp560decode: tools/mp560decode.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $<

test: all
	./tests/run-tests.sh

# --- install/uninstall need sudo; queue works as an admin user ----------

install: $(BUILD)/rastertomp560 $(BUILD)/commandtomp560
	install -d -o root -g wheel -m 755 $(FILTER_DIR)
	install -o root -g wheel -m 755 $(BUILD)/rastertomp560 $(FILTER_DIR)/rastertomp560
	install -o root -g wheel -m 755 $(BUILD)/commandtomp560 $(FILTER_DIR)/commandtomp560
	install -o root -g wheel -m 644 ppd/CanonMP560.ppd $(PPD_DIR)/CanonMP560.ppd

queue:
	@test -n "$(DEVICE_URI)" || { echo "MP560 not found on USB (set DEVICE_URI=...)"; exit 1; }
	lpadmin -p $(QUEUE) -E -v "$(DEVICE_URI)" -P $(PPD_DIR)/CanonMP560.ppd \
	  -D "Canon MP560" -L "USB" -o printer-is-shared=false

# Wi-Fi queue: the printer's Bonjour LPD service, same driver.
queue-wifi:
	@test -n "$(WIFI_URI)" || { echo "MP560 not found on the network (set WIFI_URI=lpd://<printer>/auto)"; exit 1; }
	lpadmin -p $(WIFI_QUEUE) -E -v "$(WIFI_URI)" -P $(PPD_DIR)/CanonMP560.ppd \
	  -D "Canon MP560 (Wi-Fi)" -L "Wi-Fi" -o printer-is-shared=false

uninstall:
	-lpadmin -x $(QUEUE)
	-lpadmin -x $(WIFI_QUEUE)
	rm -f $(FILTER_DIR)/rastertomp560 $(FILTER_DIR)/commandtomp560 $(PPD_DIR)/CanonMP560.ppd
	-rmdir $(FILTER_DIR) $(PREFIX_DIR)

clean:
	rm -rf $(BUILD) tests/out

.PHONY: all test install queue queue-wifi uninstall clean
