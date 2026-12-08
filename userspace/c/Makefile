CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Werror -std=c11 -I../../include
LDFLAGS ?=

.PHONY: all static clean

all: tgw_ctl

tgw_ctl: tgw_ctl.c ../../include/uapi/tgw_ring.h
	$(CC) $(CFLAGS) -o $@ tgw_ctl.c $(LDFLAGS)

static: tgw_ctl.c ../../include/uapi/tgw_ring.h
	$(CC) $(CFLAGS) -static -o tgw_ctl-static tgw_ctl.c $(LDFLAGS)

clean:
	rm -f tgw_ctl tgw_ctl-static
