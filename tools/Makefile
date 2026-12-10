CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
LDLIBS  ?= -lcurl -lcrypto -lcjson -lsqlite3 -lz -lpthread
harvest: harvest.c
	$(CC) $(CFLAGS) -o $@ harvest.c $(LDLIBS)
clean:
	rm -f harvest
ingest: ingest.c
	$(CC) $(CFLAGS) -o $@ ingest.c $(LDLIBS)

names_tui: names_tui.c
	$(CC) $(CFLAGS) -o $@ names_tui.c -lncursesw

names2sql: names2sql.c
	$(CC) $(CFLAGS) -o $@ names2sql.c
