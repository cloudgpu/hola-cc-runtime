HOLACC ?= holacc

.PHONY: all check agents clean

all: btc_monitor

btc_monitor: btc_monitor.hl
	$(HOLACC) build $< -o $@

check:
	$(HOLACC) check btc_monitor.hl

agents:
	$(HOLACC) agents btc_monitor.hl

clean:
	rm -f btc_monitor
