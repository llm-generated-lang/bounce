CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror -pedantic -pthread
LDLIBS ?= -lm -ldl

.PHONY: all check clean native-runtime

all: ballc

ballc: ballc.c banned.h
	$(CC) $(CFLAGS) -o $@ ballc.c $(LDLIBS)

native-runtime: ballc.c banned.h
	$(CC) $(CFLAGS) -march=native -static -DRILL_NATIVE_RUNTIME -o ../native_runtime.core ballc.c $(LDLIBS)
	cat ../native_runtime.core > ../native_runtime
	printf '\nRILL_NATIVE_CSRC_V1\n' >> ../native_runtime
	cat ballc.c >> ../native_runtime
	printf '\nRILL_NATIVE_BANNED_V1\n' >> ../native_runtime
	cat banned.h >> ../native_runtime
	chmod 755 ../native_runtime
	rm -f ../native_runtime.core

check: ballc
	./check.sh

clean:
	rm -f ballc
