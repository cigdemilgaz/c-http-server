CC = gcc
CFLAGS = -std=c11 -Wall -Wextra -pedantic -g -pthread

server: src/server.c
	$(CC) $(CFLAGS) -o $@ $<

run: server
	./server

test: server
	bash tests/test.sh

clean:
	rm -f server

.PHONY: run test clean
