HOLACC ?= holacc

.PHONY: all check agents clean

all: summarizer

summarizer: summarizer.hl
	$(HOLACC) build $< -o $@

check:
	$(HOLACC) check summarizer.hl

agents:
	$(HOLACC) agents summarizer.hl

clean:
	rm -f summarizer
