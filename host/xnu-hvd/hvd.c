// hvd: runs the hosted macOS's Hypervisor.framework VMs (libhvkvm.dylib) on Linux's KVM.
//
// The guest's memory is the macOS process's own. libhvkvm hands it to the GPU bridge as a guest blob, which wires it and
// leaves xnudrmd with a file of those pages ("xnu-foreign"); hvd takes a duplicate of that file (pidfd_getfd), maps it and
// gives the mapping to KVM. While hvd has it mapped, macOS does not reuse the pages. One process per VM: when it ends, for
// whatever reason, KVM and the mappings go with it.
//
// The interrupt controller and PSCI are the client's (QEMU's), the timer is KVM's: Hypervisor.framework's own division.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include "hvproto.h"

#define LISTEN "192.168.77.1"
#define PEER "192.168.77.77"
#define MAXSLOT 256
#define MAXVCPU 16

static int verbose;
#define LOG(...) do { fprintf(stderr, "hvd[%d]: ", getpid()); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)

static int kvm, vm = -1, runsz, gic = -1, gic_ready;
static struct kvm_vcpu_init init_;
static struct slot { uint64_t ipa, size, flags; void *va; } slots[MAXSLOT];
#define NPARK 4
static struct { void *va; uint64_t size; } parked[NPARK];	// unmapped lately; firmware writing to its flash unmaps and maps it thousands of times
static unsigned nextpark;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct vcpu { int fd, id; struct kvm_run *run; pthread_t th; atomic_int kicked, ready; int irq, fiq, pmu; } vcpus[MAXVCPU];
static atomic_int pausing;		// see gicattr_paused
static pthread_mutex_t pauselock = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t runs = PTHREAD_RWLOCK_INITIALIZER;	// held for reading in KVM_RUN

static int rd(int s, void *b, size_t n)
{
	for (char *p = b; n; ) {
		ssize_t r = recv(s, p, n, 0);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return -1;
		p += r; n -= r;
	}
	return 0;
}
static int wr(int s, const void *b, size_t n)
{
	for (const char *p = b; n; ) {
		ssize_t r = send(s, p, n, MSG_NOSIGNAL);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return -1;
		p += r; n -= r;
	}
	return 0;
}

// ---- registers

#define CORE(f) (KVM_REG_ARM64 | KVM_REG_SIZE_U64 | KVM_REG_ARM_CORE | KVM_REG_ARM_CORE_REG(f))
static uint64_t kvmid(uint32_t kind, uint32_t id)
{
	if (kind == 1) return KVM_REG_ARM64 | KVM_REG_SIZE_U128 | KVM_REG_ARM_CORE | (KVM_REG_ARM_CORE_REG(fp_regs.vregs[0]) + id * 4);
	if (kind == 0) {
		if (id < 31) return CORE(regs.regs[0]) + id * 2;
		if (id == 31) return CORE(regs.pc);
		if (id == 34) return CORE(regs.pstate);
		return KVM_REG_ARM64 | KVM_REG_SIZE_U32 | KVM_REG_ARM_CORE |
		    (id == 32 ? KVM_REG_ARM_CORE_REG(fp_regs.fpcr) : KVM_REG_ARM_CORE_REG(fp_regs.fpsr));
	}
	switch (id) {
	case 0xc208: return CORE(regs.sp);		// SP_EL0
	case 0xe208: return CORE(sp_el1);
	case 0xc201: return CORE(elr_el1);
	case 0xc200: return CORE(spsr[0]);		// SPSR_EL1
	case 0xdf1a: return KVM_REG_ARM_TIMER_CVAL;	// KVM has CVAL and CNT the wrong way round
	case 0xdf02: return KVM_REG_ARM_TIMER_CNT;	// setting it moves the virtual counter of the whole VM
	}
	return KVM_REG_ARM64 | KVM_REG_SIZE_U64 | KVM_REG_ARM64_SYSREG | id;
}
static int getreg(int fd, uint32_t kind, uint32_t id, void *v)
{
	struct kvm_one_reg r = { kvmid(kind, id), (uintptr_t)v };
	return ioctl(fd, KVM_GET_ONE_REG, &r) ? -errno : 0;
}
static int setreg(int fd, uint32_t kind, uint32_t id, const void *v)
{
	struct kvm_one_reg r = { kvmid(kind, id), (uintptr_t)v };
	return ioctl(fd, KVM_SET_ONE_REG, &r) ? -errno : 0;
}
static uint64_t greg(struct vcpu *v, uint32_t kind, uint32_t id) { uint64_t x[2] = { 0 }; getreg(v->fd, kind, id, x); return x[0]; }

static void setregs(struct vcpu *v, const struct hvp_reg *r, uint32_t n)
{
	for (; n--; r++) {
		int e = setreg(v->fd, r->kind, r->id, r->v);
		if (!e) continue;
		// ID registers stay KVM's
		if (verbose > 1 || r->kind != 2) LOG("vcpu %d: set kind %u reg %#x = %#llx: %s", v->id, r->kind, r->id, (unsigned long long)r->v[0], strerror(-e));
	}
}

// ---- memory

static int pid_of(const char *name)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	int pid = -1;
	while (d && pid < 0 && (e = readdir(d))) {
		char p[300], c[64] = "";
		int f;
		if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
		snprintf(p, sizeof p, "/proc/%s/comm", e->d_name);
		if ((f = open(p, O_RDONLY)) < 0) continue;
		if (read(f, c, sizeof c - 1) > 0 && (c[strcspn(c, "\n")] = 0, !strcmp(c, name))) pid = atoi(e->d_name);
		close(f);
	}
	if (d) closedir(d);
	return pid;
}
static int cmpdesc(const void *a, const void *b) { return *(const int *)b - *(const int *)a; }

// The pages whose first 16 bytes are the nonce, mapped.
static void *find_blob(const struct hvp_map *m)
{
	static int fds[65536];
	int n = 0, pid = pid_of("xnudrmd"), pfd = pid > 0 ? syscall(SYS_pidfd_open, pid, 0) : -1;
	char p[64], l[64];
	void *found = NULL;
	struct dirent *e;
	DIR *d;

	if (pfd < 0) { LOG("no xnudrmd"); return NULL; }
	snprintf(p, sizeof p, "/proc/%d/fd", pid);
	if ((d = opendir(p))) {
		while ((e = readdir(d)) && n < 65536) {
			ssize_t k = readlinkat(dirfd(d), e->d_name, l, sizeof l - 1);
			if (k > 0 && (l[k] = 0, strstr(l, "xnu-foreign"))) fds[n++] = atoi(e->d_name);
		}
		closedir(d);
	}
	qsort(fds, n, sizeof *fds, cmpdesc);
	for (int i = 0; i < n && !found; i++) {
		int f = syscall(SYS_pidfd_getfd, pfd, fds[i], 0);
		if (f < 0) continue;
		uint64_t *q = mmap(NULL, 4096, PROT_READ, MAP_SHARED, f, 0);
		int hit = q != MAP_FAILED && !memcmp(q, m->nonce, 16);
		if (q != MAP_FAILED) munmap(q, 4096);
		if (hit) {
			found = mmap(NULL, m->size, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
			if (found == MAP_FAILED) { LOG("mmap %#llx bytes: %m", (unsigned long long)m->size); found = NULL; }
		}
		close(f);
	}
	close(pfd);
	if (!found) LOG("no blob with the nonce among %d", n);
	return found;
}

static int kslot(int i, uint64_t size, uint64_t flags)
{
	struct kvm_userspace_memory_region r = { .slot = i, .flags = flags & 2 ? 0 : KVM_MEM_READONLY,
		.guest_phys_addr = slots[i].ipa, .memory_size = size, .userspace_addr = (uintptr_t)slots[i].va };
	return ioctl(vm, KVM_SET_USER_MEMORY_REGION, &r) ? -errno : 0;
}
static void park(void *va, uint64_t size)
{
	unsigned i = nextpark++ % NPARK;
	mprotect(va, size, PROT_READ | PROT_WRITE);	// see do_protect
	if (parked[i].size) munmap(parked[i].va, parked[i].size);
	parked[i].va = va;
	parked[i].size = size;
}
static void *unpark(const struct hvp_map *m)
{
	for (int i = 0; i < NPARK; i++) {
		char *p = parked[i].va;
		if (parked[i].size != m->size || memcmp(p, m->nonce, 16) || memcmp(p + m->size - 16, m->nonce, 16)) continue;
		parked[i].size = 0;
		return p;
	}
	return NULL;
}
static int do_map(const struct hvp_map *m, int again)
{
	int i, e;
	for (i = 0; i < MAXSLOT && slots[i].size; i++) ;
	if (i == MAXSLOT) return -ENOSPC;
	void *va = again ? unpark(m) : find_blob(m);
	if (!va) return -ENOENT;
	slots[i] = (struct slot){ m->ipa, m->size, m->flags, va };
	if ((e = kslot(i, m->size, m->flags))) { LOG("slot at %#llx: %s", (unsigned long long)m->ipa, strerror(-e)); munmap(va, m->size); slots[i].size = 0; }
	else if (!again || verbose > 1) LOG("map ipa %#llx size %#llx flags %llu", (unsigned long long)m->ipa, (unsigned long long)m->size, (unsigned long long)m->flags);
	return e;
}
static int do_unmap(const struct hvp_map *m)
{
	for (int i = 0; i < MAXSLOT; i++) {
		struct slot *s = &slots[i];
		if (!s->size || s->ipa + s->size <= m->ipa || s->ipa >= m->ipa + m->size) continue;
		if (s->ipa < m->ipa || s->ipa + s->size > m->ipa + m->size) { LOG("partial unmap of ipa %#llx refused", (unsigned long long)s->ipa); return -EINVAL; }
		kslot(i, 0, s->flags);
		park(s->va, s->size);
		s->size = 0;
		if (verbose > 1) LOG("unmap ipa %#llx", (unsigned long long)s->ipa);
	}
	return 0;
}
// Write protection by the page, for a client that tracks dirty pages (a display): it is this process's mapping that loses the
// write, so KVM_RUN fails with the address when the VM writes there, and no slot is ever missing while other vCPUs run.
static int do_protect(const struct hvp_map *m)
{
	for (int i = 0; i < MAXSLOT; i++) {
		struct slot *s = &slots[i];
		if (!s->size || s->ipa + s->size <= m->ipa || s->ipa >= m->ipa + m->size) continue;
		if (s->flags & 2) {
			uint64_t a = s->ipa > m->ipa ? s->ipa : m->ipa, z = s->ipa + s->size < m->ipa + m->size ? s->ipa + s->size : m->ipa + m->size;
			if (mprotect((char *)s->va + (a - s->ipa), z - a, m->flags & 2 ? PROT_READ | PROT_WRITE : PROT_READ)) { LOG("protect %#llx: %m", (unsigned long long)a); return -errno; }
			continue;
		}
		if (s->ipa < m->ipa || s->ipa + s->size > m->ipa + m->size || !(m->flags & 2)) continue;
		kslot(i, 0, s->flags);		// KVM does not change a slot's read-only flag in place
		s->flags = m->flags;
		int e = kslot(i, s->size, s->flags);
		if (e) return e;
	}
	return 0;
}

// ---- the interrupt controller, KVM's GICv3 when the client asks for one (hv_gic_create); otherwise the client has its own

static int gicattr(int op, uint32_t group, uint64_t attr, void *p)
{
	struct kvm_device_attr a = { .group = group, .attr = attr, .addr = (uintptr_t)p };
	return ioctl(gic, op, &a) ? -errno : 0;
}
// KVM gives the GIC's registers only while it has every vCPU to itself. When it does not, hold them all outside KVM_RUN for
// as long as one register takes; their clients see nothing of it.
static int gicattr_paused(int op, uint32_t group, uint64_t attr, void *p)
{
	int e = gicattr(op, group, attr, p);
	if (e != -EBUSY) return e;
	pthread_mutex_lock(&pauselock);
	atomic_store(&pausing, 1);
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAXVCPU; i++) if (atomic_load(&vcpus[i].ready)) { vcpus[i].run->immediate_exit = 1; pthread_kill(vcpus[i].th, SIGUSR1); }
	pthread_mutex_unlock(&lock);
	pthread_rwlock_wrlock(&runs);
	for (int n = 0; n < 1000 && (e = gicattr(op, group, attr, p)) == -EBUSY; n++) usleep(50);	// one of them is at its registers
	atomic_store(&pausing, 0);
	pthread_rwlock_unlock(&runs);
	pthread_mutex_unlock(&pauselock);
	return e;
}
static int do_gic(uint64_t dist, uint64_t redist)
{
	struct kvm_create_device d = { .type = KVM_DEV_TYPE_ARM_VGIC_V3 };
	uint32_t irqs = 288;	// QEMU's virt: 256 SPIs
	int e;
	if (ioctl(vm, KVM_CREATE_DEVICE, &d)) return -errno;
	gic = d.fd;
	if ((e = gicattr(KVM_SET_DEVICE_ATTR, KVM_DEV_ARM_VGIC_GRP_NR_IRQS, 0, &irqs)) ||
	    (e = gicattr(KVM_SET_DEVICE_ATTR, KVM_DEV_ARM_VGIC_GRP_ADDR, KVM_VGIC_V3_ADDR_TYPE_DIST, &dist)) ||
	    (e = gicattr(KVM_SET_DEVICE_ATTR, KVM_DEV_ARM_VGIC_GRP_ADDR, KVM_VGIC_V3_ADDR_TYPE_REDIST, &redist))) return e;
	LOG("gic: distributor %#llx, redistributors %#llx", (unsigned long long)dist, (unsigned long long)redist);
	return 0;
}
// After KVM's GIC is initialized there can be no more vCPUs. A client that sets up each vCPU's redistributor before it
// creates the next one (Parallels), or moves an SPI, must not cause that: those are kept here until then.
static struct { uint32_t group, enable, set; } early[MAXVCPU];	// GICR_IGROUPR0, GICR_ISENABLER0, whether they were written
static uint32_t early_spi[9];
static void gic_init(void)	// once every vCPU is there: before the first run or any other register
{
	int e;
	if (gic < 0 || gic_ready) return;
	pthread_mutex_lock(&lock);
	if (!gic_ready) {
		if ((e = gicattr(KVM_SET_DEVICE_ATTR, KVM_DEV_ARM_VGIC_GRP_CTRL, KVM_DEV_ARM_VGIC_CTRL_INIT, NULL))) LOG("gic init: %s", strerror(-e));
		for (uint64_t i = 0; i < MAXVCPU; i++) for (int k = 0; k < 2; k++) {
			if (!(early[i].set >> k & 1) || !atomic_load(&vcpus[i].ready)) continue;
			int n = 0;	// busy: another vCPU's thread is at its registers
			while ((e = gicattr(KVM_SET_DEVICE_ATTR, KVM_DEV_ARM_VGIC_GRP_REDIST_REGS, i << 32 | (k ? 0x10100 : 0x10080), k ? &early[i].enable : &early[i].group)) == -EBUSY && n++ < 1000) usleep(50);
			if (e) LOG("gic init: vcpu %llu's redistributor: %s", (unsigned long long)i, strerror(-e));
		}
		for (int i = 32; i < 288; i++) {
			struct kvm_irq_level l = { .irq = KVM_ARM_IRQ_TYPE_SPI << KVM_ARM_IRQ_TYPE_SHIFT | i, .level = 1 };
			if ((early_spi[i / 32] >> i % 32 & 1) && ioctl(vm, KVM_IRQ_LINE, &l)) LOG("spi %d: %m", i);
		}
	}
	gic_ready = 1;
	pthread_mutex_unlock(&lock);
}
static int gic_early(struct hvp_map *m)	// 1: done without KVM's GIC
{
	uint32_t cpu = m->size >> 32, off = m->size;
	int done = 0;
	pthread_mutex_lock(&lock);
	if (gic < 0 || gic_ready) ;
	else if (m->ipa == KVM_DEV_ARM_VGIC_GRP_DIST_REGS && !m->flags && !off) { m->nonce[0] = 0x50; done = 1; }	// GICD_CTLR: ARE, DS
	else if (m->ipa == KVM_DEV_ARM_VGIC_GRP_REDIST_REGS && cpu < MAXVCPU && (off == 0x10080 || off == 0x10100)) {
		if (!early[cpu].set) { early[cpu].group = ~0u; early[cpu].enable = 0xffff; }	// as KVM has them
		uint32_t *r = off == 0x10080 ? &early[cpu].group : &early[cpu].enable;
		if (m->flags) { *r = off == 0x10080 ? (uint32_t)m->nonce[0] : *r | (uint32_t)m->nonce[0]; early[cpu].set |= off == 0x10080 ? 1 : 2; }
		else m->nonce[0] = *r;
		done = 1;
	}
	pthread_mutex_unlock(&lock);
	return done;
}
static void spi(uint32_t id, int level)
{
	struct kvm_irq_level l = { .irq = KVM_ARM_IRQ_TYPE_SPI << KVM_ARM_IRQ_TYPE_SHIFT | id, .level = level };
	pthread_mutex_lock(&lock);
	int later = gic >= 0 && !gic_ready && id < 288;
	if (later) early_spi[id / 32] = (early_spi[id / 32] & ~(1u << id % 32)) | (uint32_t)level << id % 32;
	pthread_mutex_unlock(&lock);
	if (!later && ioctl(vm, KVM_IRQ_LINE, &l)) LOG("spi %u: %m", id);
}
static void ppis(uint32_t cpu, uint32_t bits, int level)
{
	for (int i = 16; i < 32; i++) {
		struct kvm_irq_level l = { .irq = KVM_ARM_IRQ_TYPE_PPI << KVM_ARM_IRQ_TYPE_SHIFT | cpu << KVM_ARM_IRQ_VCPU_SHIFT | i, .level = level };
		if (bits >> i & 1) ioctl(vm, KVM_IRQ_LINE, &l);		// the timer's own PPIs refuse it
	}
}
// KVM has no reset for a GIC: put back what a new one has. No vCPU may be running.
static int do_gicreset(void)
{
	int e = 0;
	if (gic < 0) return -ENODEV;
	if (!gic_ready) return 0;	// it is new
	#define PUT(group, attr, val) do { uint32_t v_ = (val); int e_ = gicattr(KVM_SET_DEVICE_ATTR, group, attr, &v_); if (e_ && !e) { e = e_; LOG("gic reset, group %d attr %#llx: %s", group, (unsigned long long)(attr), strerror(-e_)); } } while (0)
	#define BANK(group, base, n) do { \
		PUT(group, (base) + 0x180 + (n) * 4ull, ~0u);		/* ICENABLER */ \
		PUT(group, (base) + 0x200 + (n) * 4ull, 0);		/* ISPENDR: what is not set goes */ \
		PUT(group, (base) + 0x380 + (n) * 4ull, ~0u);		/* ICACTIVER */ \
		PUT(group, (base) + 0x080 + (n) * 4ull, 0);		/* IGROUPR */ \
		for (int p_ = 0; p_ < 8; p_++) PUT(group, (base) + 0x400 + (n) * 32ull + p_ * 4, 0); } while (0)
	PUT(KVM_DEV_ARM_VGIC_GRP_DIST_REGS, 0ull, 0);
	for (int n = 1; n < 9; n++) {
		BANK(KVM_DEV_ARM_VGIC_GRP_DIST_REGS, 0ull, n);
		for (int c = 0; c < 2; c++) PUT(KVM_DEV_ARM_VGIC_GRP_DIST_REGS, 0xc00ull + n * 8 + c * 4, 0);
	}
	for (int i = 32; i < 288; i++) for (int h = 0; h < 2; h++) PUT(KVM_DEV_ARM_VGIC_GRP_DIST_REGS, 0x6000ull + i * 8 + h * 4, 0);
	for (uint64_t i = 0; i < MAXVCPU; i++) {
		if (!atomic_load(&vcpus[i].ready)) continue;
		ppis(i, ~0u, 0);
		BANK(KVM_DEV_ARM_VGIC_GRP_REDIST_REGS, i << 32 | 0x10000, 0);
	}
	return e;
}
static int do_gicreg(struct hvp_map *m)
{
	// UTM's QEMU notes each new vCPU's CPU interface before the next vCPU exists, and KVM wants them all first
	if (!m->flags && m->ipa == KVM_DEV_ARM_VGIC_GRP_CPU_SYSREGS && !gic_ready) { m->nonce[0] = (m->size & 0xffff) == 0xc665 ? 7 : 0; return 0; }
	if (gic_early(m)) return 0;
	gic_init();
	uint32_t off = m->size, bits = m->nonce[0];
	if (m->flags && m->ipa == KVM_DEV_ARM_VGIC_GRP_REDIST_REGS && (off == 0x10200 || off == 0x10280) && bits) {	// GICR_ISPENDR0, ICPENDR0
		ppis(m->size >> 32, bits, off == 0x10200);	// no vCPU has to stop for the lines
		return 0;
	}
	if (m->flags && m->ipa == KVM_DEV_ARM_VGIC_GRP_CPU_SYSREGS && (m->size & 0xffff) == 0xc664) {	// ICC_CTLR_EL1: EOImode, CBPR; the rest is the host's
		uint64_t v = 0;
		gicattr_paused(KVM_GET_DEVICE_ATTR, m->ipa, m->size, &v);
		m->nonce[0] = (v & ~3ull) | (m->nonce[0] & 3);
	}
	int e = gicattr_paused(m->flags ? KVM_SET_DEVICE_ATTR : KVM_GET_DEVICE_ATTR, m->ipa, m->size, m->nonce);
	if (e) LOG("gic register, group %llu attr %#llx: %s", (unsigned long long)m->ipa, (unsigned long long)m->size, strerror(-e));
	return e;
}

// KVM's PMU, on PPI 23 as in QEMU's virt. Windows's boot manager reads the cycle counter and dies without one.
static void pmu_init(struct vcpu *v)	// after the GIC, before the first run
{
	int irq = 23;
	struct kvm_device_attr a = { .group = KVM_ARM_VCPU_PMU_V3_CTRL, .attr = KVM_ARM_VCPU_PMU_V3_IRQ, .addr = (uintptr_t)&irq };
	if (v->pmu || !(init_.features[0] & 1 << KVM_ARM_VCPU_PMU_V3)) return;
	v->pmu = 1;
	if (gic >= 0 && ioctl(v->fd, KVM_SET_DEVICE_ATTR, &a)) LOG("vcpu %d: pmu irq: %m", v->id);
	a.attr = KVM_ARM_VCPU_PMU_V3_INIT;
	if (ioctl(v->fd, KVM_SET_DEVICE_ATTR, &a)) LOG("vcpu %d: pmu: %m", v->id);
}

// Everything the framework's opaque GIC state stands for, and the KVM registers the client cannot see.
#define DIST KVM_DEV_ARM_VGIC_GRP_DIST_REGS
#define REDIST KVM_DEV_ARM_VGIC_GRP_REDIST_REGS
#define LEVEL KVM_DEV_ARM_VGIC_GRP_LEVEL_INFO
static struct hvp_ent *ents;
static uint32_t nents, maxents;
static struct hvp_ent *ent(uint32_t kind, uint32_t cpu, uint64_t attr)
{
	if (nents == maxents) ents = realloc(ents, (maxents = maxents ? maxents * 2 : 4096) * sizeof *ents);
	ents[nents] = (struct hvp_ent){ kind, cpu, attr, { 0 } };
	return &ents[nents++];
}
static int gicent(uint32_t kind, uint64_t attr)
{
	uint32_t v = 0;
	int e = gicattr(KVM_GET_DEVICE_ATTR, kind, attr, &v);
	if (e) LOG("save: gic group %u attr %#llx: %s", kind, (unsigned long long)attr, strerror(-e));
	ent(kind, 0, attr)->v[0] = v;
	return e;
}
static int bank(uint32_t kind, uint64_t base, int n)	// 32 interrupts, in the order they are put back
{
	uint64_t cpu = base & ~0xffffffffull;
	int e = gicent(kind, base + 0x080 + n * 4);				// IGROUPR
	for (int c = n ? 0 : 1; c < 2; c++) e |= gicent(kind, base + 0xc00 + n * 8 + c * 4);	// ICFGR
	for (int p = 0; p < 8; p++) e |= gicent(kind, base + 0x400 + n * 32 + p * 4);	// IPRIORITYR
	e |= gicent(LEVEL, cpu | n * 32);
	e |= gicent(kind, base + 0x200 + n * 4);				// ISPENDR
	e |= gicent(kind, base + 0x300 + n * 4);				// ISACTIVER
	return e | gicent(kind, base + 0x100 + n * 4);				// ISENABLER
}
static int hidden(uint64_t id)	// a KVM register the client neither has nor should have
{
	static const uint16_t timers[] = { 0xdf01, 0xdf02, 0xdf10, 0xdf11, 0xdf12, 0xdf18, 0xdf19, 0xdf1a };
	if ((id & KVM_REG_ARM_COPROC_MASK) != KVM_REG_ARM64_SYSREG || (id & KVM_REG_SIZE_MASK) != KVM_REG_SIZE_U64) return 0;
	for (unsigned i = 0; i < sizeof timers / sizeof *timers; i++) if ((id & 0xffff) == timers[i]) return 0;
	return 1;
}
static int do_save(void)
{
	int e = 0;
	nents = 0;
	if (gic < 0) return -ENODEV;
	gic_init();
	e |= gicent(DIST, 0);	// GICD_CTLR first: KVM queues no interrupt that becomes pending while the distributor is off
	for (int n = 1; n < 9; n++) e |= bank(DIST, 0, n);
	for (int i = 32; i < 288; i++) for (int h = 0; h < 2; h++) e |= gicent(DIST, 0x6000 + i * 8 + h * 4);
	for (uint64_t c = 0; c < MAXVCPU; c++) {
		struct { struct kvm_reg_list l; uint64_t id[2048]; } l = { .l.n = 2048 };
		if (!atomic_load(&vcpus[c].ready)) continue;
		e |= gicent(REDIST, c << 32 | 0x14);				// GICR_WAKER
		e |= bank(REDIST, c << 32 | 0x10000, 0);
		if (ioctl(vcpus[c].fd, KVM_GET_REG_LIST, &l)) { LOG("save: register list: %m"); return -EIO; }
		for (uint64_t i = 0; i < l.l.n; i++) {
			if (!hidden(l.l.reg[i])) continue;
			struct hvp_ent *t = ent(100, c, l.l.reg[i]);
			struct kvm_one_reg r = { t->attr, (uintptr_t)t->v };
			if (ioctl(vcpus[c].fd, KVM_GET_ONE_REG, &r)) nents--;
		}
	}
	return e ? -EIO : 0;
}
static int do_counter(const struct hvp_map *m)
{
	if (m->size >= MAXVCPU || !atomic_load(&vcpus[m->size].ready)) return -EINVAL;
	uint64_t v = m->ipa;
	return setreg(vcpus[m->size].fd, 2, 0xdf02, &v);
}
// KVM remembers the level each timer last raised and says nothing while it stays the same, so a vCPU that has run must
// forget it. Only a reset does that; every register is put back.
static void timer_forget(struct vcpu *v)
{
	struct { struct kvm_reg_list l; uint64_t id[2048]; } l = { .l.n = 2048 };
	static __uint128_t val[2048];
	struct kvm_vcpu_init in = init_;
	if (ioctl(v->fd, KVM_GET_REG_LIST, &l)) return;
	for (uint64_t i = 0; i < l.l.n; i++) {
		struct kvm_one_reg r = { l.l.reg[i], (uintptr_t)&val[i] };
		if ((r.id & KVM_REG_SIZE_MASK) > KVM_REG_SIZE_U128 || ioctl(v->fd, KVM_GET_ONE_REG, &r)) l.l.reg[i] = 0;
	}
	if (ioctl(v->fd, KVM_ARM_VCPU_INIT, &in)) LOG("load: vcpu init: %m");
	for (uint64_t i = 0; i < l.l.n; i++) {
		struct kvm_one_reg r = { l.l.reg[i], (uintptr_t)&val[i] };
		if (r.id) ioctl(v->fd, KVM_SET_ONE_REG, &r);
	}
}
static int do_load(const void *p, uint32_t len)
{
	gic_init();
	const struct hvp_state *h = p;
	const struct hvp_ent *t = (void *)(h + 1);
	uint32_t ncpu = 0;
	int e, bad = 0;
	for (int c = 0; c < MAXVCPU; c++) if (atomic_load(&vcpus[c].ready)) { ncpu++; pmu_init(&vcpus[c]); timer_forget(&vcpus[c]); }
	if (gic < 0) return -ENODEV;
	if (len < sizeof *h || h->magic != HVP_MAGIC || h->ncpu != ncpu || len != sizeof *h + (uint64_t)h->nent * sizeof *t) return -EINVAL;
	if ((e = do_gicreset())) return e;
	// The memory was replaced under a VM that may have run: its page tables are other ones now, and nothing told the TLB.
	// Taking the slots away flushes what this VM has there.
	for (int i = 0; i < MAXSLOT; i++) if (slots[i].size && ((e = kslot(i, 0, slots[i].flags)) || (e = kslot(i, slots[i].size, slots[i].flags)))) return e;
	for (uint32_t i = 0; i < h->nent; i++, t++) {
		uint64_t v[2] = { t->v[0], t->v[1] };
		if (t->kind == 100) {
			struct kvm_one_reg r = { t->attr, (uintptr_t)v };
			if (t->cpu >= MAXVCPU || !atomic_load(&vcpus[t->cpu].ready)) return -EINVAL;
			if (ioctl(vcpus[t->cpu].fd, KVM_SET_ONE_REG, &r)) LOG("load: vcpu %u reg %#llx = %#llx: %m", t->cpu, (unsigned long long)t->attr, (unsigned long long)v[0]);
			continue;
		}
		if (t->kind != DIST && t->kind != REDIST && t->kind != LEVEL) return -EINVAL;
		if ((e = gicattr(KVM_SET_DEVICE_ATTR, t->kind, t->attr, v)) && !bad++) LOG("load: gic group %u attr %#llx: %s", t->kind, (unsigned long long)t->attr, strerror(-e));
	}
	LOG("load: %u values, %d refused by the gic", h->nent, bad);
	return bad ? -EIO : 0;
}

// ---- running

static void onsig(int s) { (void)s; }

static int run1(struct vcpu *v, int immediate)
{
	if (immediate) v->run->immediate_exit = 1;
	return ioctl(v->fd, KVM_RUN, 0) ? -errno : 0;
}

// Hypervisor.framework leaves an MMIO access to the client: which register, and the PC past it. KVM does both itself and
// does not say which register it was. A write's is any register that holds the value; a read is completed with a value no
// register has, and the one that has it afterwards was the target. Both leave the PC at the instruction again.
static uint64_t mmio_esr(struct vcpu *v)
{
	struct kvm_run *r = v->run;
	uint32_t len = r->mmio.len, srt = 31, sse = 0;
	uint64_t mask = len == 8 ? ~0ull : (1ull << (len * 8)) - 1, x[31], pc = greg(v, 0, 31), val = 0;

	for (int i = 0; i < 31; i++) x[i] = greg(v, 0, i);
	if (r->mmio.is_write) {
		memcpy(&val, r->mmio.data, len);
		if (val & mask) for (srt = 0; srt < 31 && (x[srt] & mask) != (val & mask); srt++) ;
	} else {
		uint64_t sign = 1ull << (len * 8 - 1);
		for (unsigned t = 0; t < 128; t++) {	// 128 candidates, 31 registers
			int used = 0;
			val = (t * 0x0101010101010101ull | sign) & mask;
			if (len > 1) val = (val & ~0xffull) | t;
			for (int i = 0; i < 31; i++) used |= (x[i] & mask) == val;
			if (!used) break;
		}
		memcpy(r->mmio.data, &val, len);
	}
	int e = run1(v, 1);
	if (e != -EINTR) LOG("mmio completion: %d, exit %u", e, r->exit_reason);
	if (!r->mmio.is_write) {
		for (int i = 0; i < 31; i++) {
			uint64_t now = greg(v, 0, i);
			if (now == x[i]) continue;
			srt = i;
			sse = len < 8 && now >> (len * 8);
			setreg(v->fd, 0, i, &x[i]);
		}
	}
	setreg(v->fd, 0, 31, &pc);
	return 0x24ull << 26 | 1 << 25 | 1 << 24 | (uint64_t)__builtin_ctz(len) << 22 | sse << 21 | srt << 16 | 1 << 15 |
	    (r->mmio.is_write ? 1 << 6 | 0xf : 0) | 7;
}

static uint64_t msi_base;		// a GICv2m frame, when the client asked the framework for one
static uint32_t msi_spi, msi_n;
static void pulse(uint32_t spi)
{
	struct kvm_irq_level l = { .irq = KVM_ARM_IRQ_TYPE_SPI << KVM_ARM_IRQ_TYPE_SHIFT | spi, .level = 1 };
	if (spi < 32 || spi >= 288) return;
	if (ioctl(vm, KVM_IRQ_LINE, &l)) LOG("msi %u: %m", spi);
	l.level = 0;
	ioctl(vm, KVM_IRQ_LINE, &l);
}
static int msi_mmio(struct kvm_run *r)	// KVM finishes the access itself at the next KVM_RUN
{
	uint32_t v = 0, off = r->mmio.phys_addr - msi_base;
	if (!msi_n || r->mmio.phys_addr < msi_base || off >= 0x10000) return 0;
	if (r->mmio.is_write) {
		memcpy(&v, r->mmio.data, r->mmio.len < 4 ? r->mmio.len : 4);
		if (off == 0x40 && v >= msi_spi && v < msi_spi + msi_n) pulse(v);
	} else {
		if (off == 8) v = msi_spi << 16 | msi_n;	// MSI_TYPER
		memset(r->mmio.data, 0, 8);
		memcpy(r->mmio.data, &v, 4);
	}
	return 1;
}

static void line(struct vcpu *v, int irq, int level)
{
	struct kvm_irq_level l = { .irq = KVM_ARM_IRQ_TYPE_CPU << KVM_ARM_IRQ_TYPE_SHIFT | v->id << KVM_ARM_IRQ_VCPU_SHIFT | irq, .level = level };
	if (ioctl(vm, KVM_IRQ_LINE, &l)) LOG("irq line: %m");
}

// A write to a page do_protect took the write from: KVM_RUN says EFAULT, and on ARM not where. The kernel's kvm_guest_fault
// tracepoint does, so do_run runs the instruction once more with that on, for this thread only.
static __thread int trace = -1;
static __thread struct perf_event_mmap_page *ring;
#define RING 65536
static int trace_on(void)
{
	if (trace < 0) {
		struct perf_event_attr a = { .type = PERF_TYPE_TRACEPOINT, .size = sizeof a, .sample_period = 1, .sample_type = PERF_SAMPLE_RAW, .disabled = 1 };
		FILE *f = fopen("/sys/kernel/tracing/events/kvm/kvm_guest_fault/id", "r");
		int id = -1;
		if (f) { if (fscanf(f, "%d", &id) != 1) id = -1; fclose(f); }
		a.config = id;
		if (id < 0 || (trace = syscall(SYS_perf_event_open, &a, 0, -1, -1, PERF_FLAG_FD_CLOEXEC)) < 0) { LOG("kvm_guest_fault: %m"); return 0; }
		ring = mmap(NULL, 4096 + RING, PROT_READ | PROT_WRITE, MAP_SHARED, trace, 0);
		if (ring == MAP_FAILED) { LOG("kvm_guest_fault: %m"); close(trace); trace = -1; return 0; }
	}
	__atomic_store_n(&ring->data_tail, __atomic_load_n(&ring->data_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
	return !ioctl(trace, PERF_EVENT_IOC_ENABLE, 0);
}
static int trace_last(struct hvp_exit *x)	// the last fault taken since trace_on
{
	uint64_t head = __atomic_load_n(&ring->data_head, __ATOMIC_ACQUIRE), at = ring->data_tail;
	int found = 0;
	while (at < head) {
		uint8_t b[256];
		struct perf_event_header h;
		struct { uint32_t size; uint8_t raw[40]; } __attribute__((packed)) t;
		for (unsigned i = 0; i < sizeof b; i++) b[i] = ((uint8_t *)ring + 4096)[(at + i) % RING];
		memcpy(&h, b, sizeof h);
		if (!h.size) break;
		memcpy(&t, b + sizeof h, sizeof t);
		if (h.type == PERF_RECORD_SAMPLE && t.size >= sizeof t.raw) {
			uint64_t far;
			memcpy(&x->esr, t.raw + 16, 8);
			memcpy(&far, t.raw + 24, 8);
			memcpy(&x->ipa, t.raw + 32, 8);
			x->ipa = (x->ipa & ~0xfffull) | (far & 0xfff);
			found = 1;
		}
		at += h.size;
	}
	return found;
}

static void do_run(struct vcpu *v, const struct hvp_run *q, struct hvp_exit *x)
{
	struct kvm_run *r = v->run;
	int traced = 0;

	*x = (struct hvp_exit){ .reason = HVP_UNKNOWN };
	gic_init();
	pmu_init(v);
	if (gic < 0 && (int)q->irq != v->irq) line(v, KVM_ARM_IRQ_CPU_IRQ, v->irq = q->irq);
	if (gic < 0 && (int)q->fiq != v->fiq) line(v, KVM_ARM_IRQ_CPU_FIQ, v->fiq = q->fiq);
	for (;;) {
		r->immediate_exit = 0;
		if (atomic_exchange(&v->kicked, 0)) { x->reason = HVP_CANCELED; break; }
		if (gic < 0 && !q->vtimer_masked && (r->s.regs.device_irq_level & KVM_ARM_DEV_EL1_VTIMER) && (greg(v, 2, 0xdf19) & 7) == 5) {
			x->reason = HVP_VTIMER;
			break;
		}
		if (atomic_load(&pausing)) { pthread_mutex_lock(&pauselock); pthread_mutex_unlock(&pauselock); continue; }
		pthread_rwlock_rdlock(&runs);
		int e = run1(v, 0);
		pthread_rwlock_unlock(&runs);
		if (traced) ioctl(trace, PERF_EVENT_IOC_DISABLE, 0);
		if (e == -EFAULT) {
			if (traced && trace_last(x)) { x->reason = HVP_EXCEPTION; break; }
			if (!traced && (traced = trace_on())) continue;
		}
		traced = 0;
		if (e == -EINTR || e == -EAGAIN) continue;	// a kick, or the timer's level changed
		if (e) { LOG("vcpu %d: KVM_RUN: %s, pc %#llx", v->id, strerror(-e), (unsigned long long)greg(v, 0, 31)); break; }
		if (r->exit_reason == KVM_EXIT_INTR) continue;
		if (r->exit_reason == KVM_EXIT_MMIO && msi_mmio(r)) continue;
		if (r->exit_reason == KVM_EXIT_MMIO) {
			x->reason = HVP_EXCEPTION;
			x->ipa = r->mmio.phys_addr;
			x->esr = mmio_esr(v);
			break;
		}
		if (r->exit_reason == KVM_EXIT_ARM_NISV) {	// a pair or SIMD access outside memory: the client decides
			x->reason = HVP_EXCEPTION;
			x->ipa = r->arm_nisv.fault_ipa;
			x->esr = 0x24ull << 26 | 1 << 25 | (r->arm_nisv.esr_iss & 0xffffff);
			break;
		}
		if (r->exit_reason == KVM_EXIT_HYPERCALL) {
			x->reason = HVP_EXCEPTION;
			x->esr = (r->hypercall.flags & KVM_HYPERCALL_EXIT_SMC ? 0x17ull : 0x16ull) << 26 | 1 << 25;
			if (r->hypercall.flags & KVM_HYPERCALL_EXIT_SMC) {	// a trapped SMC leaves the PC at it, KVM has moved on
				uint64_t pc = greg(v, 0, 31) - 4;
				setreg(v->fd, 0, 31, &pc);
			}
			break;
		}
		LOG("vcpu %d: exit %u at pc %#llx", v->id, r->exit_reason, (unsigned long long)greg(v, 0, 31));
		if (r->exit_reason == KVM_EXIT_INTERNAL_ERROR) LOG("  suberror %u", r->internal.suberror);
		break;
	}
	for (int i = 0; i < 31; i++) x->x[i] = greg(v, 0, i);
	x->pc = greg(v, 0, 31);
	x->cpsr = greg(v, 0, 34);
	x->cntv_ctl = greg(v, 2, 0xdf19);
	x->cntv_cval = greg(v, 2, 0xdf1a);
}

static int new_vcpu(int id)
{
	struct vcpu *v = &vcpus[id];
	if (id >= MAXVCPU || v->ready) return -EINVAL;
	v->id = id;
	// KVM keeps a vCPU as long as its VM: one the client destroyed (QEMU 10 makes one to read the ID registers) is reset
	if (!v->run && (v->fd = ioctl(vm, KVM_CREATE_VCPU, id)) < 0) return -errno;
	struct kvm_vcpu_init in = init_;
	if (ioctl(v->fd, KVM_ARM_VCPU_INIT, &in)) { LOG("vcpu init: %m"); return -errno; }
	if (v->run) return 0;
	v->run = mmap(NULL, runsz, PROT_READ | PROT_WRITE, MAP_SHARED, v->fd, 0);
	if (v->run == MAP_FAILED) { v->run = NULL; return -errno; }
	return 0;
}

static void *vcpu_main(void *arg)
{
	int s = (intptr_t)arg;
	static __thread uint8_t buf[65536];
	struct hvp_hdr h;
	struct vcpu *v = NULL;

	while (!rd(s, &h, sizeof h)) {
		if (h.magic != HVP_MAGIC || h.len > sizeof buf || (h.len && rd(s, buf, h.len))) break;
		if (h.op == HVP_VCPU) {
			int32_t e;
			pthread_mutex_lock(&lock);
			e = h.arg < MAXVCPU ? new_vcpu(h.arg) : -EINVAL;
			if (!e) { v = &vcpus[h.arg]; v->th = pthread_self(); atomic_store(&v->ready, 1); }
			pthread_mutex_unlock(&lock);
			LOG("vcpu %u: %s", h.arg, e ? strerror(-e) : "ready");
			if (wr(s, &e, sizeof e) || e) break;
			continue;
		}
		if (!v) break;
		if (h.op == HVP_RUN) {
			struct hvp_run *q = (void *)buf;
			struct hvp_exit x;
			if (h.len < sizeof *q || q->nregs != (h.len - sizeof *q) / sizeof(struct hvp_reg)) break;
			setregs(v, (void *)(q + 1), q->nregs);
			do_run(v, q, &x);
			if (verbose > 1) LOG("vcpu %d: reason %u esr %#llx ipa %#llx pc %#llx", v->id, x.reason, (unsigned long long)x.esr, (unsigned long long)x.ipa, (unsigned long long)x.pc);
			if (wr(s, &x, sizeof x)) break;
		} else if (h.op == HVP_GET) {
			struct hvp_reg *r = (void *)buf;
			for (uint32_t i = 0; i < h.len / sizeof *r; i++) {
				r[i].v[0] = r[i].v[1] = 0;
				int e = getreg(v->fd, r[i].kind, r[i].id, r[i].v);
				if (r[i].kind != 1) r[i].v[1] = !e;
			}
			if (wr(s, buf, h.len)) break;
		} else if (h.op == HVP_SET) {
			setregs(v, (void *)buf, h.len / sizeof(struct hvp_reg));
		} else break;
	}
	// its client destroyed it, or is gone, and then the VM's connection says so
	pthread_mutex_lock(&lock);
	if (v) atomic_store(&v->ready, 0);
	pthread_mutex_unlock(&lock);
	close(s);
	return NULL;
}

// ---- a VM

static void features(uint64_t *out)	// ID registers of a vCPU like ours, by hv_feature_reg_t
{
	static const uint16_t ids[] = { 0xc028, 0xc029, 0xc030, 0xc031, 0xc038, 0xc039, 0xc03a, 0xc020, 0xc021, 0xd801, 0xc801, 0xd807,
		0xc025, 0xc024, 0xc032, 0xc022, 0xc03b, 0xc03c };
	int m = ioctl(kvm, KVM_CREATE_VM, 0), c = ioctl(m, KVM_CREATE_VCPU, 0);
	struct kvm_vcpu_init in = init_;
	if (c < 0 || ioctl(c, KVM_ARM_VCPU_INIT, &in)) LOG("scratch vcpu: %m");
	for (int i = 0; i < 18; i++) { uint64_t x[2] = { 0 }; if (getreg(c, 2, ids[i], x)) x[0] = 0; out[i] = x[0]; }
	close(c); close(m);
}

// A vCPU has one kind of core's ID registers and performance counters: keep the VM on the fastest kind.
static void big_cores(void)
{
	static unsigned long midr[CPU_SETSIZE];
	int cap[CPU_SETSIZE] = { 0 }, best = -1;
	cpu_set_t set;
	CPU_ZERO(&set);
	for (int i = 0; i < CPU_SETSIZE; i++) {
		char p[96];
		FILE *f;
		snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/regs/identification/midr_el1", i);
		if (!(f = fopen(p, "r"))) continue;
		if (fscanf(f, "%lx", &midr[i]) != 1) midr[i] = 0;
		fclose(f);
		snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpu_capacity", i);
		if ((f = fopen(p, "r"))) { if (fscanf(f, "%d", &cap[i]) != 1) cap[i] = 0; fclose(f); }
		if (midr[i] && (best < 0 || cap[i] > cap[best])) best = i;
	}
	if (best < 0) return;
	for (int i = 0; i < CPU_SETSIZE; i++) if (midr[i] == midr[best]) CPU_SET(i, &set);
	if (sched_setaffinity(0, sizeof set, &set)) LOG("affinity: %m");
}

static int make_vm(int ipa)
{
	big_cores();
	vm = ioctl(kvm, KVM_CREATE_VM, KVM_VM_TYPE_ARM_IPA_SIZE(ipa));
	if (vm < 0) return -errno;
	struct kvm_enable_cap cap = { .cap = KVM_CAP_ARM_NISV_TO_USER };
	if (ioctl(vm, KVM_ENABLE_CAP, &cap)) LOG("nisv: %m");
	struct kvm_enable_cap imp = { .cap = KVM_CAP_ARM_WRITABLE_IMP_ID_REGS };
	if (ioctl(vm, KVM_ENABLE_CAP, &imp)) LOG("writable midr: %m");
	// PSCI is the client's, and so are the calls of an OEM (Parallels has some)
	static const struct { uint32_t base, n; } calls[] = { { 0x84000000, 32 }, { 0xc4000000, 32 }, { 0x83000000, 0x10000 }, { 0xc3000000, 0x10000 } };
	for (int i = 0; i < 4; i++) {
		struct kvm_smccc_filter f = { .base = calls[i].base, .nr_functions = calls[i].n, .action = KVM_SMCCC_FILTER_FWD_TO_USER };
		struct kvm_device_attr a = { .group = KVM_ARM_VM_SMCCC_CTRL, .attr = KVM_ARM_VM_SMCCC_FILTER, .addr = (uintptr_t)&f };
		if (ioctl(vm, KVM_SET_DEVICE_ATTR, &a)) LOG("smccc filter: %m");
	}
	return 0;
}

static int listen_un(char *name)	// where the vcpu connections of this VM are handed to its process
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	int n = snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "%s", name);
	if (bind(s, (void *)&a, offsetof(struct sockaddr_un, sun_path) + 1 + n)) { LOG("bind: %m"); exit(1); }
	return s;
}
static void *vcpu_accept(void *arg)
{
	int u = (intptr_t)arg;
	for (;;) {
		char b, c[CMSG_SPACE(sizeof(int))];
		struct iovec io = { &b, 1 };
		struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = c, .msg_controllen = sizeof c };
		if (recvmsg(u, &m, MSG_CMSG_CLOEXEC) < 0) continue;
		struct cmsghdr *h = CMSG_FIRSTHDR(&m);
		if (!h || h->cmsg_type != SCM_RIGHTS) continue;
		int fd = *(int *)CMSG_DATA(h);
		pthread_t t;
		pthread_create(&t, NULL, vcpu_main, (void *)(intptr_t)fd);
		pthread_detach(t);
	}
	return NULL;
}
static int hand_over(int fd, uint32_t vmpid)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	char b = 0, c[CMSG_SPACE(sizeof(int))] = { 0 };
	int n = snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "hvd-%u", vmpid), s = socket(AF_UNIX, SOCK_DGRAM, 0);
	struct iovec io = { &b, 1 };
	struct msghdr m = { .msg_name = &a, .msg_namelen = offsetof(struct sockaddr_un, sun_path) + 1 + n, .msg_iov = &io, .msg_iovlen = 1,
		.msg_control = c, .msg_controllen = sizeof c };
	struct cmsghdr *h = CMSG_FIRSTHDR(&m);
	h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
	*(int *)CMSG_DATA(h) = fd;
	return sendmsg(s, &m, 0) < 0 ? -errno : 0;
}

static void session(int s)
{
	struct hvp_hdr h;
	char name[32];
	pthread_t t;

	if (rd(s, &h, sizeof h) || h.magic != HVP_MAGIC) return;
	if (h.op == HVP_VCPU) {	// arg: the VM's process; what follows is for that
		int e = hand_over(s, h.arg);
		if (e) LOG("no VM %u: %s", h.arg, strerror(-e));
		return;
	}
	if (h.op == HVP_FEATURES) {
		uint64_t f[18];
		features(f);
		wr(s, f, sizeof f);
		return;
	}
	if (h.op != HVP_HELLO) return;
	int32_t e = make_vm(h.arg);
	snprintf(name, sizeof name, "hvd-%d", getpid());
	pthread_create(&t, NULL, vcpu_accept, (void *)(intptr_t)listen_un(name));
	int32_t rep[2] = { e, getpid() };
	LOG("vm, %u-bit ipa: %s", h.arg, e ? strerror(-e) : "ok");
	if (wr(s, rep, sizeof rep) || e) return;
	while (!rd(s, &h, sizeof h) && h.magic == HVP_MAGIC) {
		struct hvp_map m;
		if (h.op == HVP_EXIT) {
			struct vcpu *v = &vcpus[h.arg % MAXVCPU];
			if (!atomic_load(&v->ready)) continue;
			atomic_store(&v->kicked, 1);
			v->run->immediate_exit = 1;
			pthread_kill(v->th, SIGUSR1);
			continue;
		}
		if (h.op == HVP_SPI) {
			spi(h.arg >> 1, h.arg & 1);
			continue;
		}
		if (h.op == HVP_SAVE) {
			int64_t r[2] = { do_save(), 0 };
			struct hvp_state st = { HVP_MAGIC, 0, nents, 0 };
			for (int c = 0; c < MAXVCPU; c++) st.ncpu += atomic_load(&vcpus[c].ready);
			r[1] = r[0] ? 0 : (int64_t)(sizeof st + nents * sizeof *ents);
			if (wr(s, r, sizeof r) || (!r[0] && (wr(s, &st, sizeof st) || wr(s, ents, nents * sizeof *ents)))) break;
			continue;
		}
		if (h.op == HVP_LOAD) {
			void *p = h.len <= 16 << 20 ? malloc(h.len) : NULL;
			if (!p || rd(s, p, h.len)) break;
			e = do_load(p, h.len);
			free(p);
			if (wr(s, &e, sizeof e)) break;
			continue;
		}
		if (h.len != sizeof m || rd(s, &m, sizeof m)) break;
		if (h.op == HVP_MSI) { msi_base = m.ipa; msi_spi = m.size; msi_n = m.flags; }
		if (h.op == HVP_GICREG) {
			int64_t r[2] = { do_gicreg(&m), 0 };
			r[1] = m.nonce[0];
			if (wr(s, r, sizeof r)) break;
			continue;
		}
		pthread_mutex_lock(&lock);
		e = h.op == HVP_MAP || h.op == HVP_REMAP ? do_map(&m, h.op == HVP_REMAP) : h.op == HVP_UNMAP ? do_unmap(&m) : h.op == HVP_PROTECT ? do_protect(&m) :
		    h.op == HVP_GICRESET ? do_gicreset() : h.op == HVP_GIC ? do_gic(m.ipa, m.size) : h.op == HVP_COUNTER ? do_counter(&m) : h.op == HVP_MSI ? 0 : -EINVAL;
		pthread_mutex_unlock(&lock);
		if (wr(s, &e, sizeof e)) break;
	}
	LOG("vm over");
}

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "-v")) verbose++;
	struct sigaction sa = { .sa_handler = onsig };
	sigaction(SIGUSR1, &sa, NULL);
	signal(SIGCHLD, SIG_IGN);
	kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0) { perror("/dev/kvm"); return 1; }
	runsz = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	int t = ioctl(kvm, KVM_CREATE_VM, 0);
	if (t < 0 || ioctl(t, KVM_ARM_PREFERRED_TARGET, &init_)) { perror("kvm"); return 1; }
	if (ioctl(t, KVM_CHECK_EXTENSION, KVM_CAP_ARM_PTRAUTH_ADDRESS) > 0 && ioctl(t, KVM_CHECK_EXTENSION, KVM_CAP_ARM_PTRAUTH_GENERIC) > 0)
		init_.features[0] |= 1 << KVM_ARM_VCPU_PTRAUTH_ADDRESS | 1 << KVM_ARM_VCPU_PTRAUTH_GENERIC;
	if (ioctl(t, KVM_CHECK_EXTENSION, KVM_CAP_ARM_PMU_V3) > 0) init_.features[0] |= 1 << KVM_ARM_VCPU_PMU_V3;
	if (ioctl(t, KVM_CHECK_EXTENSION, KVM_CAP_ARM_USER_IRQ) <= 0) { fprintf(stderr, "no KVM_CAP_ARM_USER_IRQ\n"); return 1; }
	close(t);

	int port = getenv("HVD_PORT") ? atoi(getenv("HVD_PORT")) : HVP_PORT;
	int one = 1, l = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = inet_addr(LISTEN) };
	setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	setsockopt(l, SOL_IP, IP_FREEBIND, &one, sizeof one);
	if (bind(l, (void *)&a, sizeof a) || listen(l, 32)) { perror("listen"); return 1; }
	LOG("serving %s:%d", LISTEN, port);
	for (;;) {
		socklen_t n = sizeof a;
		int s = accept4(l, (void *)&a, &n, SOCK_CLOEXEC);
		if (s < 0) continue;
		if (a.sin_addr.s_addr != inet_addr(PEER)) { close(s); continue; }
		setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
		if (!fork()) { close(l); session(s); exit(0); }
		close(s);
	}
}
