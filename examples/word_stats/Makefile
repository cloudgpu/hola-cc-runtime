HOLACC ?= holacc

.PHONY: all check agents clean

all: word_stats

word_stats: word_stats.hl
	$(HOLACC) build $< -o $@

check:
	$(HOLACC) check word_stats.hl

agents:
	$(HOLACC) agents word_stats.hl

clean:
	rm -f word_stats
