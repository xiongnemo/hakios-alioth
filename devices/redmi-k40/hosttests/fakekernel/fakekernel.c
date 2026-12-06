/*
 * The fake kernel of the host tests (fakekernel.h): one thread, a clock that moves only when it is moved, a log
 * the test reads, registers and device memory that are the test's.
 */
#define FAKEKERNEL_IMPL 1
#include "fakekernel.h"

int fake_failures;

/* ---- the clock ---------------------------------------------------------------------------------------- */

uint64_t fake_now_ns = 1000 * NSEC_PER_SEC;     /* (not 0: some code takes 0 for "never") */
uint64_t fake_read_step_ns;

uint64_t
mach_absolute_time(void)
{
	fake_now_ns += fake_read_step_ns;
	return fake_now_ns;
}

void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) { *result = abstime; }
void nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result) { *result = nanoseconds; }

void
clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
	*deadline = mach_absolute_time() + (uint64_t)interval * scale;
}

void delay_for_interval(uint32_t interval, uint32_t scale) { fake_now_ns += (uint64_t)interval * scale; }
void delay(int usec) { fake_now_ns += (uint64_t)(usec > 0 ? usec : 0) * NSEC_PER_USEC; }
void IOSleep(unsigned int milliseconds) { fake_now_ns += (uint64_t)milliseconds * NSEC_PER_MSEC; }

/* ---- the processors ------------------------------------------------------------------------------------ */

cpu_data_t fake_cpu_data[MAX_CPUS];
int fake_this_cpu, fake_ncpus = 1, fake_master_cpu;

cpu_data_t *
cpu_datap(int cpu)
{
	return cpu >= 0 && cpu < fake_ncpus ? &fake_cpu_data[cpu] : NULL;
}

int ml_get_max_cpu_number(void) { return fake_ncpus - 1; }
unsigned int ml_get_cpu_count(void) { return (unsigned int)fake_ncpus; }

void
fake_cpus_k40(void)
{
	fake_ncpus = 7;
	fake_master_cpu = 0;
	fake_this_cpu = 0;
	for (int cpu = 0; cpu < MAX_CPUS; cpu++) {
		memset(&fake_cpu_data[cpu], 0, sizeof(fake_cpu_data[cpu]));
		fake_cpu_data[cpu].cpu_number = cpu;
		fake_cpu_data[cpu].cpu_phys_id = cpu == 0 ? 0x700 : (uint32_t)cpu << 8;
	}
}

/* ---- system registers -------------------------------------------------------------------------------------- */

uint64_t (*fake_rsr64_hook)(const char *name, bool *handled);
void (*fake_wsr64_hook)(const char *name, uint64_t value);
void (*fake_wfi_hook)(void);

#define REGS    64
static struct { const char *name; uint64_t value; } regs[REGS];
static unsigned nregs;
#define WRITES  4096
static struct { const char *name; uint64_t value; } writes[WRITES];
static unsigned nwrites;

static int
reg_index(const char *name, bool make)
{
	for (unsigned i = 0; i < nregs; i++) {
		if (strcmp(regs[i].name, name) == 0) {
			return (int)i;
		}
	}
	if (!make || nregs >= REGS) {
		return -1;
	}
	regs[nregs].name = name;
	regs[nregs].value = 0;
	return (int)nregs++;
}

uint64_t
fake_reg(const char *name)
{
	int i = reg_index(name, false);

	return i < 0 ? 0 : regs[i].value;
}

uint64_t
fake_rsr64(const char *name)
{
	if (fake_rsr64_hook != NULL) {
		bool handled = false;
		uint64_t value = fake_rsr64_hook(name, &handled);

		if (handled) {
			return value;
		}
	}
	if (strcmp(name, "MPIDR_EL1") == 0) {
		return 0x80000000ull | fake_cpu_data[fake_this_cpu].cpu_phys_id;     /* (bit 31 reads as one) */
	}
	return fake_reg(name);
}

void
fake_wsr64(const char *name, uint64_t value)
{
	int i = reg_index(name, true);

	if (i >= 0) {
		regs[i].value = value;
	}
	if (nwrites < WRITES) {
		writes[nwrites].name = name;
		writes[nwrites++].value = value;
	}
	if (fake_wsr64_hook != NULL) {
		fake_wsr64_hook(name, value);
	}
}

void
fake_wfi(void)
{
	if (fake_wfi_hook != NULL) {
		fake_wfi_hook();
	}
}

bool
fake_written(const char *name, uint64_t value)
{
	for (unsigned i = 0; i < nwrites; i++) {
		if (strcmp(writes[i].name, name) == 0 && writes[i].value == value) {
			return true;
		}
	}
	return false;
}

unsigned
fake_write_count(const char *name)
{
	unsigned n = 0;

	for (unsigned i = 0; i < nwrites; i++) {
		n += strcmp(writes[i].name, name) == 0;
	}
	return n;
}

bool fake_written_at_all(const char *name) { return fake_write_count(name) != 0; }
void fake_writes_clear(void) { nwrites = 0; }

/* ---- locks and threads ------------------------------------------------------------------------------------ */

int fake_locks_held;
thread_continue_t fake_started[8];
unsigned fake_nstarted;
uint64_t fake_wait_deadline;
void (*fake_block_hook)(void);

kern_return_t
kernel_thread_start(thread_continue_t fn, void *arg, thread_t *thread)
{
	(void)arg;
	if (fake_nstarted < sizeof(fake_started) / sizeof(fake_started[0])) {
		fake_started[fake_nstarted++] = fn;
	}
	*thread = (thread_t)(uintptr_t)0x7e57;
	return KERN_SUCCESS;
}

void thread_deallocate(thread_t thread) { (void)thread; }
void thread_set_thread_name(thread_t thread, const char *name) { (void)thread; (void)name; }
thread_t current_thread(void) { return (thread_t)(uintptr_t)0x7e57; }

kern_return_t
thread_terminate(thread_t thread)
{
	(void)thread;
	fprintf(stderr, "thread_terminate(): a thread the tests run by hand ended\n");
	abort();
}

wait_result_t
assert_wait_deadline(event_t event, int interruptible, uint64_t deadline)
{
	(void)event; (void)interruptible;
	fake_wait_deadline = deadline;
	return THREAD_AWAKENED;
}

wait_result_t
assert_wait_timeout(event_t event, int interruptible, uint32_t interval, uint64_t scale)
{
	return assert_wait_deadline(event, interruptible, mach_absolute_time() + interval * scale);
}

wait_result_t assert_wait(event_t event, int interruptible) { return assert_wait_deadline(event, interruptible, 0); }

wait_result_t
thread_block(thread_continue_t continuation)
{
	(void)continuation;
	if (fake_wait_deadline > fake_now_ns) {
		fake_now_ns = fake_wait_deadline;
	}
	fake_wait_deadline = 0;
	if (fake_block_hook != NULL) {
		fake_block_hook();
	}
	return THREAD_TIMED_OUT;
}

void thread_wakeup(event_t event) { (void)event; }
void wakeup(void *channel) { (void)channel; }

kern_return_t clear_wait(thread_t thread, wait_result_t result) { (void)thread; (void)result; fake_wait_deadline = 0; return KERN_SUCCESS; }

/* ---- memory ------------------------------------------------------------------------------------------------------- */

void *kernel_map = &kernel_map;

kern_return_t
kmem_alloc(void *map, vm_offset_t *address, vm_size_t size, int flags, int tag)
{
	void *memory = NULL;

	(void)map; (void)flags; (void)tag;
	if (posix_memalign(&memory, PAGE_SIZE, size) != 0) {
		return KERN_FAILURE;
	}
	memset(memory, 0, size);
	*address = (vm_offset_t)memory;
	return KERN_SUCCESS;
}

void kmem_free(void *map, vm_offset_t address, vm_size_t size) { (void)map; (void)size; free((void *)address); }

/* ---- device memory ------------------------------------------------------------------------------------------- */

static struct { uint64_t phys; void *memory; size_t size; } regions[16];
static unsigned nregions;

void
fake_io_region(uint64_t phys, void *memory, size_t size)
{
	if (nregions < sizeof(regions) / sizeof(regions[0])) {
		regions[nregions].phys = phys;
		regions[nregions].memory = memory;
		regions[nregions++].size = size;
	}
}

vm_offset_t
ml_io_map(vm_offset_t phys, vm_size_t size)
{
	for (unsigned i = 0; i < nregions; i++) {
		if (phys >= regions[i].phys && size <= regions[i].size && phys - regions[i].phys <= regions[i].size - size) {
			return (vm_offset_t)regions[i].memory + (phys - regions[i].phys);
		}
	}
	return 0;
}

vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size) { return ml_io_map(phys, size); }

/* ---- boot-args and the device tree ------------------------------------------------------------------------------ */

const char *boot_args = "";

/* "name=value" among the boot-args: a number (decimal or 0x hex) or a string (as XNU's: the number's low bytes) */
bool
PE_parse_boot_argn(const char *name, void *value, int size)
{
	size_t n = strlen(name);

	for (const char *a = boot_args; *a != 0;) {
		const char *end = strchr(a, ' ');
		size_t length = end ? (size_t)(end - a) : strlen(a);

		if (length > n && strncmp(a, name, n) == 0 && a[n] == '=') {
			char text[64];
			size_t vlen = length - n - 1 < sizeof(text) - 1 ? length - n - 1 : sizeof(text) - 1;

			memcpy(text, a + n + 1, vlen);
			text[vlen] = 0;
			if ((text[0] >= '0' && text[0] <= '9') || (text[0] == '-' && text[1] >= '0' && text[1] <= '9')) {
				uint64_t number = strtoull(text, NULL, 0);

				memcpy(value, &number, (size_t)size < sizeof(number) ? (size_t)size : sizeof(number));
			} else {
				strncpy((char *)value, text, (size_t)size);
				((char *)value)[size - 1] = 0;
			}
			return true;
		}
		a += length;
		while (*a == ' ') {
			a++;
		}
	}
	return false;
}

static struct { const char *path, *name; const void *value; unsigned int size; } dt[16];
static unsigned ndt;

void
fake_dt_set(const char *path, const char *name, const void *value, unsigned int size)
{
	if (ndt < sizeof(dt) / sizeof(dt[0])) {
		dt[ndt].path = path;
		dt[ndt].name = name;
		dt[ndt].value = value;
		dt[ndt++].size = size;
	}
}

int
SecureDTLookupEntry(const DTEntry search, const char *path, DTEntry *entry)
{
	(void)search;
	for (unsigned i = 0; i < ndt; i++) {
		if (strcmp(dt[i].path, path) == 0) {
			*entry = (DTEntry)dt[i].path;
			return kSuccess;
		}
	}
	return kError;
}

int
SecureDTGetProperty(const DTEntry entry, const char *name, void const **value, unsigned int *size)
{
	for (unsigned i = 0; i < ndt; i++) {
		if ((const char *)entry == dt[i].path && strcmp(dt[i].name, name) == 0) {
			*value = dt[i].value;
			*size = dt[i].size;
			return kSuccess;
		}
	}
	return kError;
}

/* ---- sysctls --------------------------------------------------------------------------------------------------- */

int
fake_sysctl_out(struct sysctl_req *req, const void *data, size_t size)
{
	if (req->oldptr != NULL && size <= req->oldlen) {
		memcpy(req->oldptr, data, size);
	}
	req->oldidx = size;
	return 0;
}

int
fake_sysctl_in(struct sysctl_req *req, void *data, size_t size)
{
	if (req->newptr == NULL || size > req->newlen) {
		return EINVAL;
	}
	memcpy(data, req->newptr, size);
	return 0;
}

int
sysctl_handle_int(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	int value = arg1 != NULL ? *(int *)arg1 : arg2;

	(void)oidp;
	if (req->newptr != NULL && arg1 != NULL) {
		memcpy(arg1, req->newptr, sizeof(int));
	}
	return fake_sysctl_out(req, &value, sizeof(value));
}

/* ---- the log ---------------------------------------------------------------------------------------------------- */

static char log_buffer[1 << 20];
static size_t log_length;

void
loader_log_putc(char c)
{
	if (log_length + 1 < sizeof(log_buffer)) {
		log_buffer[log_length++] = c;
		log_buffer[log_length] = 0;
	}
	if (getenv("HOSTTESTS_VERBOSE") != NULL) {
		fputc(c, stderr);
	}
}

void
loader_log_line(const char *line)
{
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
}

static void
log_va(const char *format, va_list arguments)
{
	char line[1024];

	vsnprintf(line, sizeof(line), format, arguments);
	loader_log_line(line);
}

void fake_printf(const char *format, ...) { va_list a; va_start(a, format); log_va(format, a); va_end(a); }
void hakios_tl(const char *format, ...) { va_list a; va_start(a, format); log_va(format, a); va_end(a); }
void kprintf(const char *format, ...) { va_list a; va_start(a, format); log_va(format, a); va_end(a); }
void IOLog(const char *format, ...) { va_list a; va_start(a, format); log_va(format, a); va_end(a); }
bool ml_get_interrupts_enabled(void) { return false; }

bool logged(const char *text) { return strstr(log_buffer, text) != NULL; }
const char *log_text(void) { return log_buffer; }
void fake_log_clear(void) { log_length = 0; log_buffer[0] = 0; }

unsigned
log_count(const char *text)
{
	unsigned n = 0;

	for (const char *at = strstr(log_buffer, text); at != NULL; at = strstr(at + 1, text)) {
		n++;
	}
	return n;
}

/* ---- panic ---------------------------------------------------------------------------------------------------- */

jmp_buf fake_panic_jmp;
bool fake_panic_armed;
char fake_panic_text[512];
unsigned fake_panics;

void
fake_panic(const char *format, ...)
{
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(fake_panic_text, sizeof(fake_panic_text), format, arguments);
	va_end(arguments);
	fake_panics++;
	if (fake_panic_armed) {
		fake_panic_armed = false;
		longjmp(fake_panic_jmp, 1);
	}
	fprintf(stderr, "panic: %s\n", fake_panic_text);
	abort();
}

/* ---- main ------------------------------------------------------------------------------------------------------ */

int
fake_main(int argc, char **argv, const struct fake_scenario *scenarios, unsigned count)
{
	if (argc < 2) {
		for (unsigned i = 0; i < count; i++) {
			fprintf(stdout, "%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < count; i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			if (fake_failures != 0 && getenv("HOSTTESTS_LOG") != NULL) {
				fprintf(stderr, "---- the kernel's log ----\n%s\n", log_buffer);
			}
			return fake_failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
