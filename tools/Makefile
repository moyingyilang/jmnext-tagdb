CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
LDLIBS  ?= -lcurl -lcrypto -lcjson -lsqlite3 -lz -lpthread
harvest: harvest.c
	$(CC) $(CFLAGS) -o $@ harvest.c $(LDLIBS)
clean:
	rm -f harvest
ingest: ingest.c
	$(CC) $(CFLAGS) -o $@ ingest.c $(LDLIBS)
