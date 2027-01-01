# Does a function of the JIT library write past its output buffer?
#
# The library is RV64 code, which no memory checker sees.  So compile its source
# for this machine, with AddressSanitizer, and give every function a buffer of
# exactly LBUF_SIZE bytes.
#
CC      ?= cc
MUX      = ../../mux
CFLAGS   = -std=gnu17 -O1 -g -fsanitize=address -fno-builtin -w \
           -I$(MUX)/include -I$(MUX)/rv64/src
RENAME   = -Dmemcpy=x_memcpy -Dmemcmp=x_memcmp -Dmemset=x_memset \
           -Dmemchr=x_memchr -Dstrlen=x_strlen -Dqsort=x_qsort \
           -Dsnprintf=x_snprintf -Dmemswap=x_memswap

test: test_bounds
	./test_bounds

# The calls to the host become no-ops, except the one for memory, and the
# fixed-width types come from here.
#
softlib_host.c: $(MUX)/rv64/src/softlib.c Makefile
	( printf '#include <stdint.h>\n#include <stddef.h>\nvoid *malloc(size_t);\n'; \
	  sed -E -e 's/register long (x[0-9]+) __asm__\("[a-z0-9]+"\)/long \1/' \
	      -e '/^typedef (unsigned long|long) +(uint64_t|size_t|int64_t);/d' \
	      -e 's/^(#define RV64_DSCRATCH_ADDR).*/static double dscratch[32768];\n\1 dscratch/' \
	      -e '/rv64_alloc\(unsigned long n\) *\{/s/\{.*/{ return malloc(n); }/' \
	      $(MUX)/rv64/src/softlib.c \
	  | awk '/__asm__ volatile/ { skip = 1 } \
	         skip { if (/;/) { skip = 0; print "    return x10;" } next } \
	         { print }' ) > $@

# Every function with the calling convention of the library, except those which
# only compiled code calls, with values that it computed itself.
#
functions.inc: softlib_host.c
	sed -n -E 's/^char \*([a-z][a-z0-9_]*)\(char \*out, const char \*\*fargs, int nfargs\) *\{.*/F(\1)/p' \
	    softlib_host.c | sort -u | grep -v 'rv64_split_token\|rv64_append' > $@

test_bounds: test_bounds.c functions.inc softlib_host.c $(MUX)/lib/color_ops.c
	$(CC) $(CFLAGS) $(RENAME) -DLBUF_SIZE=32768 -c softlib_host.c -o softlib_host.o
	$(CC) $(CFLAGS) -c $(MUX)/lib/color_ops.c -o color_ops.o
	$(CC) $(CFLAGS) -c $(MUX)/rv64/src/unicode_tables.c -o unicode_tables.o
	$(CC) $(CFLAGS) -c test_bounds.c -o test_bounds.o
	$(CC) -fsanitize=address -o $@ test_bounds.o softlib_host.o color_ops.o unicode_tables.o -lm

clean:
	rm -f test_bounds softlib_host.c functions.inc *.o

.PHONY: test clean
