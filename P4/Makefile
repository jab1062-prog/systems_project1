CC ?= cc
CFLAGS ?= -std=c99 -Wall -Wextra -Wpedantic -O2

.PHONY: all clean

all: nfsd

nfsd: nfsd.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread $(LDFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f nfsd
