CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=c11
OFI_CFLAGS ?= $(shell pkg-config --cflags libfabric)
OFI_LIBS ?= $(shell pkg-config --libs libfabric)
UCX_CFLAGS ?= $(shell pkg-config --cflags ucx)
UCX_LIBS ?= $(shell pkg-config --libs ucx)
PDC_CFLAGS ?=
PDC_LIBS ?= -lpdc

.PHONY: all test clean
all: ofi-relay ucx-relay

ofi-relay: ofi-relay.c
	$(CC) $(CFLAGS) $(OFI_CFLAGS) $< $(OFI_LIBS) -o $@

ucx-relay: ucx-relay.c
	$(CC) $(CFLAGS) $(UCX_CFLAGS) $< $(UCX_LIBS) -o $@

pdc-store: pdc-store.c
	$(CC) $(CFLAGS) $(PDC_CFLAGS) $< $(PDC_LIBS) -o $@

test:
	node smoke.mjs

clean:
	rm -f ofi-relay ucx-relay pdc-store
