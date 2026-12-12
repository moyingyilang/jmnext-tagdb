CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
LDLIBS  ?= -lcurl -lcrypto -lcjson -lsqlite3 -lz -lpthread
# 译名工具只需要 cJSON，不需要网络/数据库
LDLIBS_JSON ?= -lcjson

harvest: harvest.c
	$(CC) $(CFLAGS) -o $@ harvest.c $(LDLIBS)

ingest: ingest.c
	$(CC) $(CFLAGS) -o $@ ingest.c $(LDLIBS)

names_tui: names_tui.c
	$(CC) $(CFLAGS) -o $@ names_tui.c -lncursesw

names2sql: names2sql.c
	$(CC) $(CFLAGS) -o $@ names2sql.c

translate_eh: translate_eh.c
	$(CC) $(CFLAGS) -o $@ translate_eh.c $(LDLIBS_JSON)

prune_bad_tags: prune_bad_tags.c
	$(CC) $(CFLAGS) -o $@ prune_bad_tags.c

all: harvest ingest names_tui names2sql translate_eh prune_bad_tags

clean:
	rm -f harvest ingest names_tui names2sql translate_eh prune_bad_tags
