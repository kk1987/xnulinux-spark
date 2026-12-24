// The smallest VM: code in this process's memory runs, writes back into it, and leaves for MMIO, HVC, a kick and the timer.
#include <Hypervisor/Hypervisor.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define OK(x) do { hv_return_t r_ = (x); if (r_) { printf("FAIL %s: %#x\n", #x, r_); return 1; } } while (0)
#define CHECK(c, ...) do { printf("%s ", (c) ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); bad |= !(c); } while (0)
#define RAM 0x40000000ull
static hv_vcpu_t cpu;
static void *kick(void *a) { usleep(200000); hv_vcpus_exit(&cpu, 1); return a; }

// The framework's interrupt controller with an MSI frame: one MSI from the VM, one from here.
static int gic(void)
{
	static const uint32_t code[] = { 0xb9000022, 0xd4000002 };	// str w2, [x1]; hvc #0
	int bad = 0;
	uint64_t frame = 0x08020000, v = 0;
	hv_vcpu_exit_t *x;
	void *ram = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	hv_gic_config_t c = hv_gic_config_create();

	memcpy(ram, code, sizeof code);
	OK(hv_vm_create(NULL));
	OK(hv_gic_config_set_distributor_base(c, 0x08000000));
	OK(hv_gic_config_set_redistributor_base(c, 0x080a0000));
	OK(hv_gic_config_set_msi_region_base(c, frame));
	OK(hv_gic_config_set_msi_interrupt_range(c, 64, 32));
	OK(hv_gic_create(c));
	OK(hv_vm_map(ram, RAM, 1 << 20, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
	OK(hv_vcpu_create(&cpu, &x, NULL));
	OK(hv_gic_set_distributor_reg((hv_gic_distributor_reg_t)0xc10, 0xaaaaaaaa));	// 64-79 are edges, as MSIs are
	OK(hv_vcpu_set_reg(cpu, HV_REG_PC, RAM));
	OK(hv_vcpu_set_reg(cpu, HV_REG_CPSR, 0x3c5));
	OK(hv_vcpu_set_reg(cpu, HV_REG_X1, frame + 0x40));
	OK(hv_vcpu_set_reg(cpu, HV_REG_X2, 70));
	OK(hv_vcpu_set_reg(cpu, HV_REG_X0, 0x84000000));	// a call the bridge passes on
	OK(hv_vcpu_run(cpu));
	hv_gic_get_distributor_reg((hv_gic_distributor_reg_t)0x208, &v);
	CHECK(x->exception.syndrome >> 26 == 0x16 && v == 1 << 6, "an MSI from the VM: pending %#llx", v);
	OK(hv_gic_send_msi(frame + 0x40, 71));
	hv_gic_get_distributor_reg((hv_gic_distributor_reg_t)0x208, &v);
	CHECK(v == 3 << 6, "an MSI from the client: pending %#llx", v);
	printf(bad ? "FAIL\n" : "PASS\n");
	return bad;
}

// The calls in the order Parallels makes them with the framework's interrupt controller: a VM to look at, the GIC and its
// state before any vCPU, each vCPU's redistributor on that vCPU's thread, a look for interrupts before every run.
static hv_vcpu_t pcpu[2];
static hv_vcpu_exit_t *pexit[2];
static pthread_mutex_t plock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pcond = PTHREAD_COND_INITIALIZER;
static int pready, pgo, pbad;
static uint64_t reg(int i, hv_reg_t r) { uint64_t v = 0; hv_vcpu_get_reg(pcpu[i], r, &v); return v; }
static uint64_t gicd(uint32_t r) { uint64_t v = ~0ull; return hv_gic_get_distributor_reg((hv_gic_distributor_reg_t)r, &v) ? ~0ull : v; }
static uint64_t gicr(int i, uint32_t r) { uint64_t v = ~0ull; return hv_gic_get_redistributor_reg(pcpu[i], (hv_gic_redistributor_reg_t)r, &v) ? ~0ull : v; }
static int look(int i)	// 1: something to raise, -1: what Parallels gives up at
{
	if (!(gicd(0) & 1 << 4)) return -1;
	int found = (gicr(i, 0x10200) & gicr(i, 0x10100) & ~gicr(i, 0x10300)) != 0;
	for (uint32_t n = 4; n < 16; n += 4) found |= (gicd(0x200 + n) & gicd(0x100 + n) & ~gicd(0x300 + n)) != 0;
	return found;
}
static int enter(int i)
{
	int l = look(i);
	if (l < 0) { printf("FAIL vcpu %d: GICD_CTLR without ARE\n", i); return 1; }
	if (l) OK(hv_vcpu_set_pending_interrupt(pcpu[i], HV_INTERRUPT_TYPE_IRQ, true));
	OK(hv_vcpu_run(pcpu[i]));
	return 0;
}
static int pinit(int i)
{
	uint64_t g;
	OK(hv_vcpu_create(&pcpu[i], &pexit[i], NULL));
	OK(hv_vcpu_set_reg(pcpu[i], HV_REG_CPSR, 0x3c5));
	OK(hv_vcpu_set_sys_reg(pcpu[i], HV_SYS_REG_MPIDR_EL1, 0x80000000u | i));
	OK(hv_gic_set_redistributor_reg(pcpu[i], (hv_gic_redistributor_reg_t)0x10100, 0xffff));
	OK(hv_gic_get_redistributor_reg(pcpu[i], (hv_gic_redistributor_reg_t)0x10080, &g));
	OK(hv_gic_set_redistributor_reg(pcpu[i], (hv_gic_redistributor_reg_t)0x10080, (uint32_t)g | 0x48000000));
	return 0;
}
static void *spinner(void *a)
{
	int bad = pinit(1);
	pthread_mutex_lock(&plock);
	pready = 1;
	pbad |= bad;
	pthread_cond_broadcast(&pcond);
	while (!pgo) pthread_cond_wait(&pcond, &plock);
	pthread_mutex_unlock(&plock);
	if (bad) return a;
	hv_vcpu_set_reg(pcpu[1], HV_REG_PC, RAM + 0x100);
	if (enter(1)) pbad = 1;
	return a;
}
static int parallels(void)
{
	static const uint32_t code[] = {
		0xb9400025,	// ldr w5, [x1]         GICD_ISPENDR1
		0x528000a0,	// mov w0, #5
		0x72b06000,	// movk w0, #0x8300, lsl #16
		0xd4000002,	// hvc #0
		0xaa0003f3,	// mov x19, x0
		0x52800020,	// mov w0, #1
		0x72b86000,	// movk w0, #0xc300, lsl #16
		0xd4000002,	// hvc #0
		0x52b08000,	// mov w0, #0x84000000
		0xd4000003,	// smc #0
		0xd4000002,	// hvc #0
	};
	int bad = 0;
	size_t n = 0;
	uint32_t base, count, id;
	uint64_t v;
	pthread_t t;
	char *ram = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	memcpy(ram, code, sizeof code);
	((uint32_t *)ram)[64] = 0x14000000;	// b .

	OK(hv_vm_create(NULL));
	OK(hv_vm_destroy());
	OK(hv_vm_create(NULL));
	hv_gic_config_t c = hv_gic_config_create();
	OK(hv_gic_config_set_distributor_base(c, 0x2010000));
	OK(hv_gic_config_set_redistributor_base(c, 0x2500000));
	OK(hv_gic_config_set_msi_region_base(c, 0x2250000));
	OK(hv_gic_config_set_msi_interrupt_range(c, 53, 64));
	OK(hv_gic_create(c));
	OK(hv_gic_reset());
	OK(hv_gic_get_spi_interrupt_range(&base, &count));
	hv_gic_state_t s = hv_gic_state_create();
	CHECK(s && !hv_gic_state_get_size(s, &n) && n, "the GIC's state before any vCPU: %zu bytes", n);
	OK(hv_gic_get_intid(HV_GIC_INT_PERFORMANCE_MONITOR, &id));
	OK(hv_vm_map(ram, RAM, 1 << 20, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
	OK(hv_gic_set_spi(40, true));
	OK(hv_gic_set_spi(41, true));
	OK(hv_gic_set_spi(41, false));
	if (pinit(0)) return 1;
	pthread_create(&t, NULL, spinner, NULL);
	pthread_mutex_lock(&plock);
	while (!pready) pthread_cond_wait(&pcond, &plock);
	CHECK(!pbad, "a second vCPU after the first one's redistributor was set up");
	pgo = 1;
	pthread_cond_broadcast(&pcond);
	pthread_mutex_unlock(&plock);
	if (pbad) return 1;
	usleep(200000);		// vCPU 1 runs from here on

	OK(hv_vcpu_set_reg(pcpu[0], HV_REG_PC, RAM));
	OK(hv_vcpu_set_reg(pcpu[0], HV_REG_X1, 0x2010204));
	if (enter(0)) return 1;
	CHECK(reg(0, HV_REG_X5) == 1 << 8, "an SPI raised before the vCPUs were there: pending %#llx", reg(0, HV_REG_X5));
	CHECK(pexit[0]->exception.syndrome >> 26 == 0x16 && reg(0, HV_REG_X0) == 0x83000005, "an OEM call: esr %#llx x0 %#llx", pexit[0]->exception.syndrome, reg(0, HV_REG_X0));
	OK(hv_vcpu_set_reg(pcpu[0], HV_REG_X0, 0x1234));
	if (enter(0)) return 1;
	CHECK(reg(0, HV_REG_X19) == 0x1234 && reg(0, HV_REG_X0) == 0xc3000001, "its answer arrives: %#llx, then the 64-bit kind: x0 %#llx", reg(0, HV_REG_X19), reg(0, HV_REG_X0));
	if (enter(0)) return 1;
	v = reg(0, HV_REG_PC);
	CHECK(pexit[0]->exception.syndrome >> 26 == 0x17 && v == RAM + 36, "SMC, pc at the instruction: esr %#llx pc %#llx", pexit[0]->exception.syndrome, v);
	OK(hv_vcpu_set_reg(pcpu[0], HV_REG_PC, v + 4));
	if (enter(0)) return 1;
	CHECK(pexit[0]->exception.syndrome >> 26 == 0x16 && reg(0, HV_REG_PC) == RAM + 44, "and on past it: pc %#llx", reg(0, HV_REG_PC));

	// the other vCPU still runs
	OK(hv_gic_set_distributor_reg((hv_gic_distributor_reg_t)0x104, 0xf0));
	v = gicd(0x104);
	CHECK(v == 0xf0, "a GIC register while a vCPU runs: %#llx", v);
	CHECK(gicr(0, 0x10080) >> 24 == 0xff && (gicr(1, 0x10100) & 0xffff) == 0xffff, "the redistributors have what was set early: %#llx %#llx", gicr(0, 0x10080), gicr(1, 0x10100));
	uint64_t t0 = mach_absolute_time();
	for (int i = 0; i < 1000; i++) if (look(0) < 0) { CHECK(0, "GICD_CTLR without ARE"); break; }
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	printf("     a look before a run takes %.1f us\n", (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1000 / 1000);
	t0 = mach_absolute_time();
	for (int i = 0; i < 1000; i++) gicd(0x104);
	printf("     a register while a vCPU runs %.1f us\n", (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1000 / 1000);
	OK(hv_vcpus_exit(&pcpu[1], 1));
	pthread_join(t, NULL);
	CHECK(!pbad && pexit[1]->reason == HV_EXIT_REASON_CANCELED, "vCPU 1 stops when told: reason %u", pexit[1]->reason);

	// a suspend: the state object from the beginning, the data now
	char *data = malloc(n);
	OK(hv_gic_state_get_data(s, data));
	OK(hv_gic_set_distributor_reg((hv_gic_distributor_reg_t)0x184, 0xf0));	// ICENABLER1
	CHECK(gicd(0x104) == 0, "disabled again: %#llx", gicd(0x104));
	OK(hv_gic_set_state(data, n));
	CHECK(gicd(0x104) == 0xf0, "and back from the state: %#llx", gicd(0x104));
	printf(bad ? "FAIL\n" : "PASS\n");
	return bad;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "gic")) return gic();
	if (argc > 1 && !strcmp(argv[1], "parallels")) return parallels();
	static const uint32_t code[] = {
		0xd2a80001,	// mov x1, #0x40000000
		0xd2800542,	// mov x2, #42
		0xf9080022,	// str x2, [x1, #0x1000]
		0xd2a12003,	// mov x3, #0x09000000
		0xb9000062,	// str w2, [x3]         MMIO write
		0x39400464,	// ldrb w4, [x3, #1]    MMIO read
		0xf9080424,	// str x4, [x1, #0x1008]
		0xd2b08000,	// mov x0, #0x84000000  PSCI_VERSION
		0xd4000002,	// hvc #0
		0xf9080820,	// str x0, [x1, #0x1010]
		0xb9000062,	// loop: str w2, [x3]
		0xf1000529,	// subs x9, x9, #1
		0x54ffffc1,	// b.ne loop
		0xd503207f,	// wfi
		0x17ffffff,	// b wfi
	};
	int bad = 0;
	size_t size = 16 << 20;
	volatile uint64_t *ram = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	hv_vcpu_exit_t *x;
	uint64_t v;
	pthread_t t;

	memcpy((void *)ram, code, sizeof code);
	OK(hv_vm_create(NULL));
	OK(hv_vm_map((void *)ram, RAM, size, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
	OK(hv_vcpu_create(&cpu, &x, NULL));
	OK(hv_vcpu_set_reg(cpu, HV_REG_PC, RAM));
	OK(hv_vcpu_set_reg(cpu, HV_REG_CPSR, 0x3c5));
	OK(hv_vcpu_set_reg(cpu, HV_REG_X9, 2000));

	OK(hv_vcpu_run(cpu));
	uint32_t srt = x->exception.syndrome >> 16 & 31;
	hv_vcpu_get_reg(cpu, srt, &v);
	CHECK(ram[512] == 42, "the VM wrote 42 into our memory: %llu", ram[512]);
	CHECK(x->reason == HV_EXIT_REASON_EXCEPTION && x->exception.physical_address == 0x09000000 && (x->exception.syndrome >> 6 & 1) && (uint32_t)v == 42,
	    "MMIO write: esr %#llx ipa %#llx value %llu", x->exception.syndrome, x->exception.physical_address, v);
	hv_vcpu_get_reg(cpu, HV_REG_PC, &v);
	CHECK(v == RAM + 16, "pc at the instruction: %#llx", v);
	hv_vcpu_set_reg(cpu, HV_REG_PC, v + 4);

	OK(hv_vcpu_run(cpu));
	srt = x->exception.syndrome >> 16 & 31;
	CHECK(x->exception.physical_address == 0x09000001 && !(x->exception.syndrome >> 6 & 1) && srt == 4 && !(x->exception.syndrome >> 22 & 3),
	    "MMIO read of a byte into w%u: esr %#llx", srt, x->exception.syndrome);
	hv_vcpu_set_reg(cpu, srt, 0x77);
	hv_vcpu_get_reg(cpu, HV_REG_PC, &v);
	hv_vcpu_set_reg(cpu, HV_REG_PC, v + 4);

	OK(hv_vcpu_run(cpu));
	hv_vcpu_get_reg(cpu, HV_REG_X0, &v);
	CHECK(x->exception.syndrome >> 26 == 0x16 && v == 0x84000000 && ram[513] == 0x77, "HVC with x0 %#llx, the byte read was %#llx", v, ram[513]);
	hv_vcpu_set_reg(cpu, HV_REG_X0, 0x10001);

	uint64_t t0 = mach_absolute_time();
	for (int i = 0; i < 2000; i++) {
		OK(hv_vcpu_run(cpu));
		if (x->reason != HV_EXIT_REASON_EXCEPTION) { CHECK(0, "exit %d: reason %u", i, x->reason); break; }
		hv_vcpu_get_reg(cpu, HV_REG_PC, &v);
		hv_vcpu_set_reg(cpu, HV_REG_PC, v + 4);
	}
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	CHECK(ram[514] == 0x10001, "2000 exits, %.1f us each", (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 2000 / 1000);

	pthread_create(&t, NULL, kick, NULL);
	OK(hv_vcpu_run(cpu));
	CHECK(x->reason == HV_EXIT_REASON_CANCELED, "a kick out of WFI: reason %u", x->reason);
	pthread_join(t, NULL);

	OK(hv_vcpu_set_sys_reg(cpu, HV_SYS_REG_CNTV_CVAL_EL0, 1));
	OK(hv_vcpu_set_sys_reg(cpu, HV_SYS_REG_CNTV_CTL_EL0, 1));
	OK(hv_vcpu_run(cpu));
	CHECK(x->reason == HV_EXIT_REASON_VTIMER_ACTIVATED, "the timer: reason %u", x->reason);
	pthread_create(&t, NULL, kick, NULL);
	OK(hv_vcpu_run(cpu));
	CHECK(x->reason == HV_EXIT_REASON_CANCELED, "masked, it stays quiet: reason %u", x->reason);
	pthread_join(t, NULL);

	// one 16 KB page without the write, its neighbour with it
	uint64_t page = RAM + 0x8000;
	((uint32_t *)ram)[64] = 0xf9000022;	// str x2, [x1]
	((uint32_t *)ram)[65] = 0xf9200022;	// str x2, [x1, #0x4000]
	((uint32_t *)ram)[66] = 0xd4000002;	// hvc #0
	OK(hv_vcpu_set_sys_reg(cpu, HV_SYS_REG_CNTV_CTL_EL0, 0));
	OK(hv_vm_protect(page, 0x4000, HV_MEMORY_READ | HV_MEMORY_EXEC));
	OK(hv_vcpu_set_reg(cpu, HV_REG_PC, RAM + 256));
	OK(hv_vcpu_set_reg(cpu, HV_REG_X1, page));
	OK(hv_vcpu_set_reg(cpu, HV_REG_X2, 77));
	OK(hv_vcpu_set_reg(cpu, HV_REG_X0, 0x84000000));
	OK(hv_vcpu_run(cpu));
	CHECK(x->reason == HV_EXIT_REASON_EXCEPTION && x->exception.syndrome >> 26 == 0x24 && (x->exception.syndrome >> 6 & 1) &&
	    x->exception.physical_address >> 14 == page >> 14 && !ram[0x1000], "a write to a protected page: esr %#llx ipa %#llx", x->exception.syndrome, x->exception.physical_address);
	OK(hv_vm_protect(page, 0x4000, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
	OK(hv_vcpu_run(cpu));
	CHECK(x->exception.syndrome >> 26 == 0x16 && ram[0x1000] == 77 && ram[0x1800] == 77, "and with the protection gone: %llu %llu", ram[0x1000], ram[0x1800]);
	printf(bad ? "FAIL\n" : "PASS\n");
	return bad;
}
