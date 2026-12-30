// Run with bash devices/redmi-k40/hosttests/sync_prog_test.sh.
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

struct ir3_shader_variant {
	struct { uint16_t sizedwords; } info;
	unsigned instrlen;
};
struct fd6_program_state {
	const ir3_shader_variant *bs, *vs, *hs, *ds, *gs, *fs;
};
// Deliberately omit the uninitialized stage slots of the ordinary draw path.
struct fd6_emit { const fd6_program_state *prog; };
struct fd_batch {
#include "batch.inc"
};

static int64_t now;
static std::atomic<unsigned> clock_reads;
static int64_t os_time_get_nano()
{
	++clock_reads;
	return now;
}

static std::vector<std::string> reports;
static std::mutex log_lock;
static unsigned startup;
__attribute__((format(printf, 1, 2)))
static void mesa_logi(const char *fmt, ...)
{
	char buf[512];
	va_list args;
	va_start(args, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	assert(n > 0 && (size_t)n < sizeof(buf));
	std::lock_guard<std::mutex> lock(log_lock);
	if (strstr(buf, "dt_ms="))
		reports.emplace_back(buf);
	else
		startup++;
}

#define MAX2(x, y) ((x) > (y) ? (x) : (y))
#include "wait.inc"
#define rw_print(...) ((void)0)
static void
#include "arg.inc"

static const char key[] = "HAKIOS_FD_SYNC_PROG";
static void boot_args()
{
	unsetenv(key);
	for (auto arg : {"", "0bad", "00", "1", "-2", "+3", " 4", "1024bad", "65536", "18446744073709551616"}) {
		alioth_sync_prog_arg((std::string("metal_fd_sync_prog=") + arg).c_str());
		assert(!getenv(key));
	}
	for (auto arg : {"0", "2", "1024", "65535"}) {
		std::string line = std::string("xmetal_fd_sync_prog=3\tmetal_fd_sync_prog=") + arg + " other=1";
		alioth_sync_prog_arg(line.c_str());
		assert(getenv(key) && !strcmp(getenv(key), arg));
		alioth_sync_prog_arg("metal_fd_sync_prog=9");
		assert(!strcmp(getenv(key), arg));
		unsetenv(key);
	}
}

static const ir3_shader_variant small{{128}, 4}, equal{{1024}, 32}, big{{1026}, 32}, huge{{4352}, 136};
static const fd6_program_state usual{nullptr, &small, nullptr, nullptr, nullptr, &small};

static bool draw(fd_batch &b, const ir3_shader_variant &fs = small)
{
	auto prog = usual;
	prog.fs = &fs;
	fd6_emit emit{&prog};
	return hakios_sync_prog_waits(&b, &emit);
}

static void windows()
{
	fd_batch b{};
	assert(draw(b));
	assert(!draw(b, equal));
	assert(draw(b, big));
	assert(draw(b, huge));
	now = 1999999999;
	assert(draw(b));
	assert(reports.empty());
	now++;
	assert(!draw(b));
	assert(reports.size() == 1);
	assert(reports[0].find("dt_ms=2000 waits=4 skips=2 first=1 long_prev=2 long_next=2 "
	                       "dwords<=256=3 <=1024=1 <=4096=1 longer=1 max=4352") != std::string::npos);

	// The old count-based trigger must stay silent until time advances.
	std::thread workers[4];
	for (auto &t : workers)
		t = std::thread([] {
			fd_batch batch{};
			for (int i = 0; i < 16384; i++)
				assert(draw(batch) == (i == 0));
		});
	for (auto &t : workers)
		t.join();
	assert(reports.size() == 1);
	now += 2201000000;
	for (auto &t : workers)
		t = std::thread([] { fd_batch batch{}; assert(draw(batch)); });
	for (auto &t : workers)
		t.join();
	assert(reports.size() == 2);
	assert(reports[1].find("dt_ms=2201 waits=5 skips=65532 first=5 long_prev=0 long_next=0 "
	                       "dwords<=256=65537 <=1024=0 <=4096=0 longer=0 max=128") != std::string::npos);
	now += 2000000000;
	assert(!draw(b));
	assert(reports.size() == 3 && reports[2].find("waits=3 skips=1 first=3 ") != std::string::npos);
}

static void batches()
{
	fd_batch a{}, b{};
	assert(draw(a) && draw(b) && !draw(a));
	b = {};
	assert(draw(b)); // Fresh batch at the same address.
	std::thread handoff([&] { assert(draw(a, big)); });
	handoff.join();
	assert(draw(a) && !draw(a));
	for (auto slot : {&fd6_program_state::bs, &fd6_program_state::vs, &fd6_program_state::hs,
	                  &fd6_program_state::ds, &fd6_program_state::gs, &fd6_program_state::fs}) {
		auto p = usual;
		p.*slot = &big;
		fd6_emit emit{&p};
		assert(hakios_sync_prog_waits(&a, &emit) && draw(a) && !draw(a));
	}
}

int main(int argc, char **argv)
{
	assert(argc == 2);
	boot_args();
	std::string value = argv[1];
	if (value == "threads") {
		setenv(key, "1024", 1);
		std::thread workers[4];
		std::atomic<unsigned> ready{0};
		for (auto &t : workers)
			t = std::thread([&] {
				fd_batch b{};
				++ready;
				while (ready < 4)
					std::this_thread::yield();
				assert(draw(b) && !draw(b));
			});
		for (auto &t : workers)
			t.join();
		assert(startup == 1 && clock_reads == 8);
		return 0;
	}

	if (value != "unset")
		setenv(key, argv[1], 1);
	if (value == "1024") {
		windows();
		batches();
		assert(startup == 1);
	} else if (value == "65535") {
		fd_batch b{};
		assert(draw(b) && !draw(b, {{65512}, 2047}));
		fd6_emit missing{};
		assert(hakios_sync_prog_waits(&b, &missing) && draw(b) && !draw(b));
		for (auto v : {ir3_shader_variant{{0}, 2048}, {{32}, 2049}, {{0}, 1}, {{32}, 0}, {{100}, 5}, {{64}, 1}})
			assert(draw(b, v) && draw(b) && !draw(b));
	} else if (value == "2") {
		fd_batch b{};
		assert(draw(b) && draw(b) && clock_reads == 2);
	} else {
		// Neither constant mode may inspect the draw, batch or clock.
		assert(hakios_sync_prog_waits(nullptr, nullptr) == (value != "0"));
		assert(clock_reads == 0);
	}
}
