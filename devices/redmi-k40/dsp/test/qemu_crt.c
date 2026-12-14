/*
 * Just enough of a C runtime for a static Hexagon Linux program under qemu-hexagon (no C library for Hexagon is
 * needed or fetched): _start, read, write and exit through Linux's system calls (asm-generic numbers, the number in r6,
 * trap0(#1)), and the memory functions the compiler may call.
 */
#include <stddef.h>
#include <stdint.h>

int main(int argc, char **argv);
void hk_exit(int code) __attribute__((noreturn));

__asm__(".text\n"
        ".globl _start\n"
        ".type _start,@function\n"
        "_start:\n"
        "  r0 = memw(r29+#0)\n"
        "  r1 = add(r29,#4)\n"
        "  r29 = and(r29,#-8)\n"
        "  call main\n"
        "  call hk_exit\n");

static long
sys3(long n, long a, long b, long c)
{
	register long r0 __asm__("r0") = a;
	register long r1 __asm__("r1") = b;
	register long r2 __asm__("r2") = c;
	register long r6 __asm__("r6") = n;

	__asm__ volatile("trap0(#1)" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r6) : "memory");
	return r0;
}

long
hk_write(int fd, const void *p, size_t n)
{
	const uint8_t *b = p;
	size_t done = 0;

	while (done < n) {
		long w = sys3(64 /* write */, fd, (long)(b + done), (long)(n - done));

		if (w <= 0) {
			return -1;
		}
		done += (size_t)w;
	}
	return (long)done;
}

/* up to n bytes from fd, until its end: how many */
long
hk_read_all(int fd, void *p, size_t n)
{
	uint8_t *b = p;
	size_t done = 0;

	while (done < n) {
		long r = sys3(63 /* read */, fd, (long)(b + done), (long)(n - done));

		if (r <= 0) {
			break;
		}
		done += (size_t)r;
	}
	return (long)done;
}

void
hk_exit(int code)
{
	for (;;) {
		sys3(94 /* exit_group */, code, 0, 0);
	}
}

void *
memcpy(void *to, const void *from, size_t n)
{
	uint8_t *t = to;
	const uint8_t *f = from;

	while (n-- > 0) {
		*t++ = *f++;
	}
	return to;
}

void *
memmove(void *to, const void *from, size_t n)
{
	uint8_t *t = to;
	const uint8_t *f = from;

	if (t < f) {
		while (n-- > 0) {
			*t++ = *f++;
		}
	} else {
		while (n-- > 0) {
			t[n] = f[n];
		}
	}
	return to;
}

void *
memset(void *p, int c, size_t n)
{
	uint8_t *b = p;

	while (n-- > 0) {
		*b++ = (uint8_t)c;
	}
	return p;
}

/* a message on stderr */
void
hk_say(const char *s)
{
	size_t n = 0;

	while (s[n] != 0) {
		n++;
	}
	hk_write(2, s, n);
}

void
hk_say_hex(const char *label, uint32_t v)
{
	char b[11] = "0x00000000";

	for (int i = 0; i < 8; i++) {
		b[9 - i] = "0123456789abcdef"[v >> (4 * i) & 15];
	}
	hk_say(label);
	hk_say(b);
	hk_say("\n");
}
