CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror

all: proxy-traffic-collector proxy-traffic-stat

proxy-traffic-collector: src/collector.c src/db.c src/db.h src/sqlite_dl.h
	$(CC) $(CFLAGS) -o $@ src/collector.c src/db.c -ldl

proxy-traffic-stat: src/stat_cli.c src/db.c src/db.h src/sqlite_dl.h
	$(CC) $(CFLAGS) -o $@ src/stat_cli.c src/db.c -ldl -lm

clean:
	rm -f proxy-traffic-collector proxy-traffic-stat
