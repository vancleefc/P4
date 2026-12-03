CC      = gcc
CFLAGS  = -Wall -Wextra -g -std=c99 -pthread
LDFLAGS = -pthread

nfsd: nfsd.o filetable.o
	$(CC) $(LDFLAGS) -o $@ $^

nfsd.o: nfsd.c filetable.h
filetable.o: filetable.c filetable.h

# build with AddressSanitizer + ThreadSanitizer-free debug checks
asan: CFLAGS += -fsanitize=address,undefined
asan: LDFLAGS += -fsanitize=address,undefined
asan: clean nfsd

test: nfsd
	python3 test_nfsd.py

clean:
	rm -f nfsd *.o

.PHONY: clean asan test