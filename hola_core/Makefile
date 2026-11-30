# Hola Agent Core — C implementation (slice shipped with hola-cc-runtime).
# Builds lib/libhola.a only. GPL-3.0-or-later.
CC       ?= gcc
CFLAGS   ?= -O2 -Wall -Wextra -Wno-error -std=c11 -D_GNU_SOURCE -Iinclude -Ithird_party -fPIC
LDFLAGS  ?= -lcurl -lsqlite3 -lpthread -ldl -lm

SRCDIR   := src
OBJDIR   := build
BINDIR   := bin

SRCS := $(wildcard $(SRCDIR)/*.c) third_party/cJSON.c
OBJS := $(patsubst %.c,$(OBJDIR)/%.o,$(notdir $(SRCS)))
LIB      := $(BINDIR)/libhola.a

.PHONY: dirs lib clean

all: lib

dirs:
	@mkdir -p $(OBJDIR) $(BINDIR)

lib: dirs $(LIB)

$(LIB): $(OBJS)
	ar rcs $@ $(OBJS)

$(OBJDIR)/%.o: $(SRCDIR)/%.c Makefile | dirs
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/%.o: third_party/%.c Makefile | dirs
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(BINDIR)
