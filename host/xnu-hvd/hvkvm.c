// libhvkvm.dylib: Hypervisor.framework's calls for a program in the hosted macOS, carried out by hvd on the Linux host's KVM.
//
//   DYLD_INSERT_LIBRARIES=.../libhvkvm.dylib qemu-system-aarch64 -accel hvf -M virt -cpu host ...
//
// Registers are kept here: a set goes out with the next hv_vcpu_run, which answers with the general ones; the first read
// of any other fetches them all. HVKVM_DEBUG=1 says what happens on stderr; HVKVM_PORT is hvd's port when it is not the usual.
#include <Hypervisor/Hypervisor.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <os/log.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "hvproto.h"

#pragma clang diagnostic ignored "-Wunguarded-availability-new"
#define HOST "192.168.77.1"
#define MAXVCPU 16
#define CHUNK (512ull << 20)	// the kext takes at most 1 GiB in one blob

static int debug = -1;
#define DBG(...) do { if (debug < 0) debug = getenv("HVKVM_DEBUG") != NULL; if (debug) { fprintf(stderr, "hvkvm: " __VA_ARGS__); fputc('\n', stderr); } } while (0)
// also in the system log, for a program without a terminal: log show --predicate 'eventMessage BEGINSWITH "hvkvm: "'
#define NOTE(...) do { char b_[256]; snprintf(b_, sizeof b_, "hvkvm: " __VA_ARGS__); os_log_error(OS_LOG_DEFAULT, "%{public}s", b_); } while (0)
#define ERR(...) do { fprintf(stderr, "hvkvm: " __VA_ARGS__); fputc('\n', stderr); NOTE(__VA_ARGS__); } while (0)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int ctl = -1;
static uint32_t vmpid;
static io_connect_t gpu;
static int running;		// vCPUs inside hv_vcpu_run

// what hv_sys_reg_t names on a machine without EL2, SME and an in-kernel GIC
static const uint16_t sysids[] = {
	0x8010, 0x8012, 0xc000, 0xc005, 0xc020, 0xc021, 0xc022, 0xc024, 0xc025, 0xc028, 0xc029, 0xc030, 0xc031, 0xc032, 0xc038, 0xc039, 0xc03a, 0xc03b, 0xc03c,
	0xc080, 0xc081, 0xc082, 0xc100, 0xc101, 0xc102, 0xc108, 0xc109, 0xc10a, 0xc10b, 0xc110, 0xc111, 0xc112, 0xc113, 0xc118, 0xc119,
	0xc200, 0xc201, 0xc208, 0xc288, 0xc289, 0xc290, 0xc300, 0xc3a0, 0xc510, 0xc518, 0xc600, 0xc681, 0xc684, 0xc687, 0xc708,
	0xd000, 0xde82, 0xde83, 0xde87, 0xdf19, 0xdf1a, 0xe208, 0xdf11, 0xdf12,
};
#define NSYS (sizeof sysids / sizeof *sysids)
#define NSYSALL (NSYS + 64)	// and the 16 x 4 debug registers

static struct vcpu {
	int s, used;
	hv_vcpu_exit_t exit;
	uint64_t r[HVP_NREG];
	hv_simd_fp_uchar16_t q[32];
	uint64_t sys[NSYSALL];
	uint8_t rdirty[HVP_NREG], qdirty[32], sdirty[NSYSALL];
	uint8_t kept[NSYSALL];		// an ID register the client set: a read gives that, whatever KVM made of it (QEMU compares)
	int have_gpr, have_all;		// r[0..31], r[34] are current; everything is
	int irq, fiq, vmask;
	uint64_t voff;
	int has_voff;
} vcpus[MAXVCPU];
static uint64_t voff_now;
static int voff_set;

static int sysidx(uint32_t id)
{
	if (id >= 0x8004 && id <= 0x807f && (id & 7) >= 4) return (int)(NSYS + ((id >> 3) & 15) * 4 + (id & 3));
	for (unsigned i = 0; i < NSYS; i++) if (sysids[i] == id) return (int)i;
	return -1;
}
static uint32_t sysid(unsigned i) { return i < NSYS ? sysids[i] : 0x8004 + ((i - NSYS) >> 2) * 8 + ((i - NSYS) & 3); }

static int rd(int s, void *b, size_t n)
{
	for (char *p = b; n; ) {
		ssize_t r = recv(s, p, n, 0);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) { ERR("hvd's connection: %s", r ? strerror(errno) : "closed"); return -1; }
		p += r; n -= (size_t)r;
	}
	return 0;
}
static int wr(int s, const void *b, size_t n)
{
	for (const char *p = b; n; ) {
		ssize_t r = send(s, p, n, 0);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return -1;
		p += r; n -= (size_t)r;
	}
	return 0;
}
static int dial(void)
{
	int port = getenv("HVKVM_PORT") ? atoi(getenv("HVKVM_PORT")) : HVP_PORT;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = inet_addr(HOST) };
	int one = 1, s = socket(AF_INET, SOCK_STREAM, 0);
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	if (connect(s, (void *)&a, sizeof a)) { ERR("no hvd at %s:%d: %s", HOST, port, strerror(errno)); close(s); return -1; }
	return s;
}
static int hdr(int s, uint32_t op, uint32_t arg, uint32_t len)
{
	struct hvp_hdr h = { HVP_MAGIC, op, len, arg };
	return wr(s, &h, sizeof h);
}

// ---- the GPU bridge, which wires our pages and shows them to the host (gpu/xnu-drm in xnulinux)

struct nhdr { uint32_t magic, op, client; int32_t status; uint64_t arg0, arg1; uint32_t payload_len, pad; };

static int gpu_open(void)
{
	io_service_t sv = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuCpuMetalAccelerator"));
	if (!sv) sv = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuDrm"));
	if (!sv) { ERR("no GPU bridge service"); return -1; }
	kern_return_t kr = IOServiceOpen(sv, mach_task_self(), 0x584e4452, &gpu);
	IOObjectRelease(sv);
	if (kr) { ERR("GPU bridge: %#x", kr); return -1; }
	// blobs need a context: DRM_VIRTGPU_CONTEXT_INIT (0x40 + 0x0b) with the capset Venus (4)
	struct { struct nhdr h; uint32_t n, pad; uint64_t params, param, value; } q = {
		{ .magic = 0x4d52444e, .op = 3, .arg0 = 0x4b, .payload_len = 32 }, 1, 0, 16, 1, 4 }, a;
	uint64_t in[4] = { (uintptr_t)&q, sizeof q, (uintptr_t)&a, sizeof a }, out = 0;
	uint32_t nout = 1;
	kr = IOConnectCallScalarMethod(gpu, 0, in, 4, &out, &nout);
	if (kr || a.h.status) { ERR("GPU context: %#x, %d", kr, kr ? 0 : a.h.status); return -1; }
	return 0;
}

static int memop(uint32_t op, struct hvp_map *m)
{
	int32_t e;
	if (ctl < 0 || hdr(ctl, op, 0, sizeof *m) || wr(ctl, m, sizeof *m) || rd(ctl, &e, sizeof e)) return -EIO;
	return e;
}

static uint64_t gic_dist, gic_redist, gicd_ctlr;
static struct hvp_map msi;
static uint64_t remap_max;		// the largest range unmapped so far
static int map_chunk(char *p, uint64_t ipa, uint64_t size, uint64_t flags)
{
	struct hvp_map m = { ipa, size, flags, { 0 } };
	uint64_t in[2] = { (uintptr_t)p, size }, out[2] = { 0 };
	uint32_t nout = 2;
	uint8_t was[16], end[16];

	arc4random_buf(m.nonce, sizeof m.nonce);
	if (size <= remap_max) {	// maybe hvd still has them
		memcpy(was, p, 16);
		memcpy(end, p + size - 16, 16);
		memcpy(p, m.nonce, 16);
		memcpy(p + size - 16, m.nonce, 16);
		__sync_synchronize();
		int e = memop(HVP_REMAP, &m);
		memcpy(p + size - 16, end, 16);
		memcpy(p, was, 16);
		__sync_synchronize();
		if (!e) return 0;
	}
	kern_return_t kr = IOConnectCallScalarMethod(gpu, 4, in, 2, out, &nout);	// wired until hvd lets go and we close
	if (kr) { ERR("the pages at %p (%llu bytes) could not be wired: %#x", p, size, kr); return -1; }
	memcpy(was, p, 16);
	memcpy(p, m.nonce, 16);
	__sync_synchronize();
	int e = memop(HVP_MAP, &m);
	memcpy(p, was, 16);
	__sync_synchronize();
	if (e) ERR("map ipa %#llx: %s", ipa, strerror(-e));
	return e;
}

// ---- the VM

static hv_return_t x_vm_create(hv_vm_config_t c)
{
	(void)c;
	int32_t rep[2];
	if (ctl >= 0) return HV_BUSY;
	if (gpu_open()) return HV_NO_DEVICE;
	if ((ctl = dial()) < 0) return HV_NO_DEVICE;
	if (hdr(ctl, HVP_HELLO, 40, 0) || rd(ctl, rep, sizeof rep) || rep[0]) { ERR("hvd made no VM"); return HV_ERROR; }
	vmpid = (uint32_t)rep[1];
	DBG("vm %u", vmpid);
	NOTE("vm %u", vmpid);
	return HV_SUCCESS;
}
static hv_return_t x_vm_destroy(void)
{
	if (ctl < 0) return HV_NO_DEVICE;
	close(ctl);
	ctl = -1;
	if (gpu) IOServiceClose(gpu);
	gpu = 0;
	voff_set = 0;	// what follows is a new VM's (Parallels makes one to look at first)
	msi = (struct hvp_map){ 0 };
	gicd_ctlr = 0;
	return HV_SUCCESS;
}
static hv_return_t x_vm_map(void *addr, hv_ipa_t ipa, size_t size, hv_memory_flags_t flags)
{
	DBG("map %p at %#llx, %#zx, %llu", addr, ipa, size, flags);
	pthread_mutex_lock(&lock);
	int e = 0;
	for (uint64_t o = 0; o < size && !e; o += CHUNK) e = map_chunk((char *)addr + o, ipa + o, size - o < CHUNK ? size - o : CHUNK, flags);
	pthread_mutex_unlock(&lock);
	return e ? HV_ERROR : HV_SUCCESS;
}
static hv_return_t x_vm_unmap(hv_ipa_t ipa, size_t size)
{
	struct hvp_map m = { ipa, size, 0, { 0 } };
	pthread_mutex_lock(&lock);
	int e = memop(HVP_UNMAP, &m);
	if (size > remap_max) remap_max = size;
	pthread_mutex_unlock(&lock);
	return e ? HV_ERROR : HV_SUCCESS;
}
static hv_return_t x_vm_protect(hv_ipa_t ipa, size_t size, hv_memory_flags_t flags)
{
	struct hvp_map m = { ipa, size, flags, { 0 } };
	pthread_mutex_lock(&lock);
	int e = memop(HVP_PROTECT, &m);
	pthread_mutex_unlock(&lock);
	return e ? HV_ERROR : HV_SUCCESS;
}
static hv_return_t x_ipa(uint32_t *b) { *b = 40; return HV_SUCCESS; }
static hv_return_t x_set_ipa(hv_vm_config_t c, uint32_t b) { (void)c; return b <= 40 ? HV_SUCCESS : HV_BAD_ARGUMENT; }
static hv_return_t x_el2(bool *b) { *b = false; return HV_SUCCESS; }
static hv_return_t x_set_el2(hv_vm_config_t c, bool b) { (void)c; return b ? HV_UNSUPPORTED : HV_SUCCESS; }
static hv_return_t x_svl(size_t *n) { *n = 0; return HV_UNSUPPORTED; }
static hv_return_t x_feature(hv_vcpu_config_t c, hv_feature_reg_t reg, uint64_t *v)
{
	(void)c;
	static uint64_t f[18];
	static int have;
	pthread_mutex_lock(&lock);
	if (!have) {
		int s = dial();
		have = s >= 0 && !hdr(s, HVP_FEATURES, 0, 0) && !rd(s, f, sizeof f);
		if (s >= 0) close(s);
	}
	pthread_mutex_unlock(&lock);
	if (!have || reg >= 18) return HV_ERROR;
	*v = f[reg];
	return HV_SUCCESS;
}
// ---- the framework's GIC: KVM's. Its registers have the architecture's offsets and encodings on both sides.

static hv_return_t x_gic_dist(hv_gic_config_t c, hv_ipa_t a) { (void)c; gic_dist = a; return HV_SUCCESS; }
static hv_return_t x_gic_redist(hv_gic_config_t c, hv_ipa_t a) { (void)c; gic_redist = a; return HV_SUCCESS; }
static hv_return_t x_gic_create(hv_gic_config_t c)
{
	(void)c;
	struct hvp_map m = { gic_dist, gic_redist, 0, { 0 } };
	pthread_mutex_lock(&lock);
	int e = memop(HVP_GIC, &m);
	if (!e && msi.flags) e = memop(HVP_MSI, &msi);
	pthread_mutex_unlock(&lock);
	if (e) ERR("gic: %s", strerror(-e));
	return e ? HV_ERROR : HV_SUCCESS;
}
static hv_return_t x_gic_spi(uint32_t intid, bool level)
{
	if (intid < 32) return HV_SUCCESS;	// Parallels writes 0 to the MSI register as it restores a VM, and stops on an error
	pthread_mutex_lock(&lock);
	int e = ctl < 0 || hdr(ctl, HVP_SPI, intid << 1 | level, 0);
	pthread_mutex_unlock(&lock);
	return e ? HV_ERROR : HV_SUCCESS;
}
// group: KVM_DEV_ARM_VGIC_GRP_DIST_REGS 1, _REDIST_REGS 5 (both 32 bits at a time), _CPU_SYSREGS 6
static hv_return_t gicreg(uint32_t group, hv_vcpu_t cpu, uint64_t reg, uint64_t *val, int write)
{
	uint64_t aff = cpu;	// Aff0: at most 16 vCPUs
	struct hvp_map m = { group, aff << 32 | reg, (uint64_t)write, { *val, 0 } };
	int64_t r[2];
	pthread_mutex_lock(&lock);
	int e = ctl < 0 || hdr(ctl, HVP_GICREG, 0, sizeof m) || wr(ctl, &m, sizeof m) || rd(ctl, r, sizeof r);
	pthread_mutex_unlock(&lock);
	if (e) return HV_ERROR;
	static int said;	// one KVM does not have, as a rule. Clients take an error for the end of the VM, so it is only said
	if (r[0] && (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 20 || debug > 0)) ERR("gic group %u reg %#llx %s: %s", group, reg, write ? "set" : "get", strerror((int)-r[0]));
	if (!write) *val = r[0] ? 0 : (uint64_t)r[1];
	return HV_SUCCESS;
}
static hv_return_t gicreg32(uint32_t group, hv_vcpu_t cpu, uint32_t reg, uint64_t *val, int write)
{
	if (group != 1 || reg < 0x6000 || reg >= 0x8000) return gicreg(group, cpu, reg, val, write);
	uint64_t lo = (uint32_t)*val, hi = *val >> 32;	// GICD_IROUTER
	hv_return_t e = gicreg(group, cpu, reg, &lo, write);
	if (!e) e = gicreg(group, cpu, reg + 4, &hi, write);
	*val = hi << 32 | (uint32_t)lo;
	return e;
}
// Before every hv_vcpu_run Parallels looks for an interrupt to raise: GICD_CTLR, at once GICR_ISPENDR0, then the other
// pending, enable and active bits. KVM delivers them itself, so to that question, and in that order only, nothing is pending.
static __thread int asking;	// 1: GICD_CTLR was read last, 2: and then GICR_ISPENDR0
static int bits(uint32_t r) { return (r >= 0x100 && r < 0x180) || (r >= 0x200 && r < 0x280) || (r >= 0x300 && r < 0x380); }
static hv_return_t x_gicd_get(hv_gic_distributor_reg_t r, uint64_t *v)
{
	if (asking == 2 && bits(r)) { *v = 0; if (r == 0x30c) asking = 0; return HV_SUCCESS; }	// the last of its reads
	asking = !r;
	if (!r) {	// the VM is not stopped for this one: ARE and DS are fixed, the enable bits are as last seen
		if (__atomic_load_n(&running, __ATOMIC_RELAXED)) { *v = __atomic_load_n(&gicd_ctlr, __ATOMIC_RELAXED) | 0x50; return HV_SUCCESS; }
		*v = 0;
		hv_return_t e = gicreg32(1, 0, 0, v, 0);
		__atomic_store_n(&gicd_ctlr, *v, __ATOMIC_RELAXED);
		return e;
	}
	// UTM's QEMU asks for the route of every SPI it raises, to make that vCPU exit. KVM does that itself: name a CPU that
	// is not there.
	if (r >= 0x6000 && r < 0x8000 && __atomic_load_n(&running, __ATOMIC_RELAXED)) { *v = 0xff00ffffffull; return HV_SUCCESS; }
	*v = 0;
	return gicreg32(1, 0, r, v, 0);
}
static hv_return_t x_gicd_set(hv_gic_distributor_reg_t r, uint64_t v)
{
	asking = 0;
	if (!r) __atomic_store_n(&gicd_ctlr, v & 3, __ATOMIC_RELAXED);
	return gicreg32(1, 0, r, &v, 1);
}
static hv_return_t x_gicr_get(hv_vcpu_t c, hv_gic_redistributor_reg_t r, uint64_t *v)
{
	*v = 0;
	if (asking == 1 && r == 0x10200) asking = 2;
	else if (asking != 2 || r < 0x10000 || !bits(r - 0x10000)) asking = 0;
	return asking ? HV_SUCCESS : gicreg32(5, c, r, v, 0);
}
static hv_return_t x_gicr_set(hv_vcpu_t c, hv_gic_redistributor_reg_t r, uint64_t v) { asking = 0; return gicreg32(5, c, r, &v, 1); }
static hv_return_t x_icc_get(hv_vcpu_t c, hv_gic_icc_reg_t r, uint64_t *v) 
{
	*v = 0xff;
	if (r == 0xc65b) return HV_SUCCESS;	// ICC_RPR_EL1: KVM does not have it, and no interrupt is active for the client
	*v = 0;
	return gicreg(6, c, r, v, 0);
}
static hv_return_t x_icc_set(hv_vcpu_t c, hv_gic_icc_reg_t r, uint64_t v) { return gicreg(6, c, r, &v, 1); }

static hv_return_t x_gic_reset(void)
{
	struct hvp_map m = { 0 };
	pthread_mutex_lock(&lock);
	int e = memop(HVP_GICRESET, &m);
	pthread_mutex_unlock(&lock);
	if (e) ERR("gic reset: %s", strerror(-e));
	return e ? HV_ERROR : HV_SUCCESS;
}
// The state object the caller releases is a config of the framework's, and stands for the VM's GIC as it is when the data is
// asked for: Parallels makes one before its vCPUs, notes the size, and takes the data from it at every suspend.
#define STATE_SIZE (512u << 10)	// more than 16 vCPUs need; what follows the last entry is zero
static hv_gic_state_t x_state_create(void) { return ctl < 0 ? NULL : (hv_gic_state_t)hv_gic_config_create(); }
static hv_return_t x_state_size(hv_gic_state_t s, size_t *n) { (void)s; *n = STATE_SIZE; return HV_SUCCESS; }
static hv_return_t x_state_data(hv_gic_state_t s, void *p)
{
	(void)s;
	int64_t r[2] = { -EIO, 0 };
	memset(p, 0, STATE_SIZE);
	pthread_mutex_lock(&lock);
	int e = ctl < 0 || hdr(ctl, HVP_SAVE, 0, 0) || rd(ctl, r, sizeof r);
	if (!e && !r[0]) {
		void *q = r[1] > STATE_SIZE ? malloc((size_t)r[1]) : p;		// too long: read it all the same, more replies follow
		e = !q || rd(ctl, q, (size_t)r[1]);
		if (q != p) { free(q); r[0] = -E2BIG; }
	}
	pthread_mutex_unlock(&lock);
	if (e || r[0]) ERR("gic state: %s", e ? "hvd is gone" : strerror((int)-r[0]));
	return e || r[0] ? HV_ERROR : HV_SUCCESS;
}
static hv_return_t x_state_set(const void *p, size_t n)
{
	int32_t e = -EIO;
	struct hvp_state h;
	if (n < sizeof h) return HV_BAD_ARGUMENT;
	memcpy(&h, p, sizeof h);
	uint64_t len = sizeof h + (uint64_t)h.nent * sizeof(struct hvp_ent);
	if (len > n) return HV_BAD_ARGUMENT;
	pthread_mutex_lock(&lock);
	if (ctl >= 0 && !hdr(ctl, HVP_LOAD, 0, (uint32_t)len) && !wr(ctl, p, len)) rd(ctl, &e, sizeof e);
	for (int i = 0; i < MAXVCPU; i++) vcpus[i].have_all = vcpus[i].have_gpr = 0;
	pthread_mutex_unlock(&lock);
	if (e) ERR("gic state not restored: %s", strerror(-e));
	return e ? HV_BAD_ARGUMENT : HV_SUCCESS;
}

// MSIs: the framework's GIC has a GICv2m frame
static hv_return_t x_msi_base(hv_gic_config_t c, hv_ipa_t a) { (void)c; msi.ipa = a; return HV_SUCCESS; }
static hv_return_t x_msi_range(hv_gic_config_t c, uint32_t first, uint32_t n)
{
	(void)c;
	if (first < 32 || first + n > 288) return HV_BAD_ARGUMENT;
	msi.size = first;
	msi.flags = n;
	return HV_SUCCESS;
}
static hv_return_t x_msi_send(hv_ipa_t a, uint32_t intid)
{
	if (a != msi.ipa + 0x40 && a != msi.ipa) return HV_BAD_ARGUMENT;
	hv_return_t e = x_gic_spi(intid, true);
	return e ? e : x_gic_spi(intid, false);
}
static hv_return_t x_msi_get(hv_gic_msi_reg_t r, uint64_t *v) { *v = r == 8 ? msi.size << 16 | msi.flags : 0; return HV_SUCCESS; }
static hv_return_t x_msi_set(hv_gic_msi_reg_t r, uint64_t v) { return r == 0x40 ? x_msi_send(msi.ipa + 0x40, (uint32_t)v) : HV_SUCCESS; }
static hv_return_t x_gic_intid(hv_gic_intid_t k, uint32_t *id)
{
	switch (k) {
	case HV_GIC_INT_PERFORMANCE_MONITOR: *id = 23; return HV_SUCCESS;
	case HV_GIC_INT_MAINTENANCE: *id = 25; return HV_SUCCESS;
	case HV_GIC_INT_EL2_PHYSICAL_TIMER: *id = 26; return HV_SUCCESS;
	case HV_GIC_INT_EL1_VIRTUAL_TIMER: *id = 27; return HV_SUCCESS;
	case HV_GIC_INT_EL1_PHYSICAL_TIMER: *id = 30; return HV_SUCCESS;
	default: return HV_BAD_ARGUMENT;
	}
}
static hv_return_t x_gic_align(size_t *n) { *n = 0x10000; return HV_SUCCESS; }
static hv_return_t x_gic_rsize(size_t *n) { *n = 0x20000; return HV_SUCCESS; }
static hv_return_t x_gic_spis(uint32_t *base, uint32_t *n) { *base = 32; *n = 256; return HV_SUCCESS; }	// as many as hvd asks KVM for
static hv_return_t x_granule(hv_vm_config_t c, hv_ipa_granule_t g) { (void)c; (void)g; return HV_SUCCESS; }

// ---- a vCPU

static struct vcpu *get(hv_vcpu_t id) { return id < MAXVCPU && vcpus[id].used ? &vcpus[id] : NULL; }

static hv_return_t x_vcpu_create(hv_vcpu_t *id, hv_vcpu_exit_t **exit, hv_vcpu_config_t c)
{
	(void)c;
	int32_t e = 1;
	unsigned i;
	pthread_mutex_lock(&lock);
	for (i = 0; i < MAXVCPU && vcpus[i].used; i++) ;
	if (i < MAXVCPU) { memset(&vcpus[i], 0, sizeof vcpus[i]); vcpus[i].used = 1; vcpus[i].s = -1; }
	pthread_mutex_unlock(&lock);
	if (i == MAXVCPU) return HV_NO_RESOURCES;
	struct vcpu *v = &vcpus[i];
	if ((v->s = dial()) < 0) return HV_NO_DEVICE;
	if (hdr(v->s, HVP_VCPU, vmpid, 0) || hdr(v->s, HVP_VCPU, i, 0) || (errno = 0, rd(v->s, &e, sizeof e)) || e) { ERR("no vcpu %u: %d, %s", i, e, strerror(errno)); return HV_ERROR; }
	*id = i;
	*exit = &v->exit;
	DBG("vcpu %u", i);
	return HV_SUCCESS;
}
static hv_return_t x_vcpu_destroy(hv_vcpu_t id)
{
	struct vcpu *v = get(id);
	if (!v) return HV_BAD_ARGUMENT;
	close(v->s);
	v->used = 0;
	return HV_SUCCESS;
}

static int fetch(struct vcpu *v)	// every register that has not been set here since
{
	struct hvp_reg r[HVP_NREG + 32 + NSYSALL];
	unsigned n = 0, i;
	if (v->have_all) return 0;
	for (i = 0; i < HVP_NREG; i++) r[n++] = (struct hvp_reg){ 0, i, { 0 } };
	for (i = 0; i < 32; i++) r[n++] = (struct hvp_reg){ 1, i, { 0 } };
	for (i = 0; i < NSYSALL; i++) r[n++] = (struct hvp_reg){ 2, sysid(i), { 0 } };
	if (hdr(v->s, HVP_GET, 0, sizeof r) || wr(v->s, r, sizeof r) || rd(v->s, r, sizeof r)) return -1;
	for (n = 0, i = 0; i < HVP_NREG; i++, n++) if (!v->rdirty[i]) v->r[i] = r[n].v[0];
	for (i = 0; i < 32; i++, n++) if (!v->qdirty[i]) memcpy(&v->q[i], r[n].v, 16);
	for (i = 0; i < NSYSALL; i++, n++) if (!v->sdirty[i] && !v->kept[i] && r[n].v[1]) v->sys[i] = r[n].v[0];
	v->have_all = v->have_gpr = 1;
	return 0;
}

static hv_return_t x_get_reg(hv_vcpu_t id, hv_reg_t reg, uint64_t *val)
{
	struct vcpu *v = get(id);
	if (!v || reg >= HVP_NREG) return HV_BAD_ARGUMENT;
	int fp = reg == HV_REG_FPCR || reg == HV_REG_FPSR;
	if (!v->rdirty[reg] && !(v->have_gpr && !fp) && fetch(v)) return HV_ERROR;
	*val = v->r[reg];
	return HV_SUCCESS;
}
static hv_return_t x_set_reg(hv_vcpu_t id, hv_reg_t reg, uint64_t val)
{
	struct vcpu *v = get(id);
	if (!v || reg >= HVP_NREG) return HV_BAD_ARGUMENT;
	v->r[reg] = val;
	v->rdirty[reg] = 1;
	return HV_SUCCESS;
}
static hv_return_t x_get_q(hv_vcpu_t id, hv_simd_fp_reg_t reg, hv_simd_fp_uchar16_t *val)
{
	struct vcpu *v = get(id);
	if (!v || reg >= 32) return HV_BAD_ARGUMENT;
	if (!v->qdirty[reg] && fetch(v)) return HV_ERROR;
	*val = v->q[reg];
	return HV_SUCCESS;
}
static hv_return_t x_set_q(hv_vcpu_t id, hv_simd_fp_reg_t reg, hv_simd_fp_uchar16_t val)
{
	struct vcpu *v = get(id);
	if (!v || reg >= 32) return HV_BAD_ARGUMENT;
	v->q[reg] = val;
	v->qdirty[reg] = 1;
	return HV_SUCCESS;
}
static hv_return_t x_get_sys(hv_vcpu_t id, hv_sys_reg_t reg, uint64_t *val)
{
	struct vcpu *v = get(id);
	int i = sysidx(reg);
	if (!v) return HV_BAD_ARGUMENT;
	if (i < 0) { DBG("get of sysreg %#x", reg); *val = 0; return HV_SUCCESS; }
	int timer = v->have_gpr && (reg == HV_SYS_REG_CNTV_CTL_EL0 || reg == HV_SYS_REG_CNTV_CVAL_EL0);	// came with the exit
	if (!v->sdirty[i] && !timer && fetch(v)) return HV_ERROR;
	*val = v->sys[i];
	return HV_SUCCESS;
}
static hv_return_t x_set_sys(hv_vcpu_t id, hv_sys_reg_t reg, uint64_t val)
{
	struct vcpu *v = get(id);
	int i = sysidx(reg);
	if (!v) return HV_BAD_ARGUMENT;
	if (i < 0) { DBG("set of sysreg %#x to %#llx", reg, val); return HV_SUCCESS; }
	if (v->have_all && !v->sdirty[i] && v->sys[i] == val) return HV_SUCCESS;
	v->sys[i] = val;
	v->sdirty[i] = 1;
	if (reg >= 0xc000 && reg < 0xc040) v->kept[i] = 1;
	return HV_SUCCESS;
}

static uint64_t counter(uint64_t mach)
{
	static mach_timebase_info_data_t t;
	uint64_t hz;
	if (!t.denom) mach_timebase_info(&t);
	__asm__("mrs %0, cntfrq_el0" : "=r"(hz));
	return (uint64_t)((unsigned __int128)mach * t.numer * hz / t.denom / 1000000000u);
}
// Parallels' monitor scales the guest's time by CNTFRQ and takes it from mach_absolute_time(), as if both ran at one rate.
// Here they do not (1 GHz and 24 MHz), and a VM's clock would jump at each resume. All its uses of mach time are for the
// guest's timers, so it, and nothing else in the process, gets the time at CNTFRQ's rate, and its offsets are in that.
static uintptr_t mon, mon_end;
static void image_added(const struct mach_header *h, intptr_t slide)
{
	(void)slide;
	Dl_info i;
	unsigned long n = 0;
	if (mon || !dladdr(h, &i) || !i.dli_fname || !strstr(i.dli_fname, "/libMonitorArm.dylib")) return;
	const uint8_t *text = getsegmentdata((const struct mach_header_64 *)h, "__TEXT", &n);
	mon_end = (uintptr_t)text + n;
	__atomic_store_n(&mon, (uintptr_t)text, __ATOMIC_RELEASE);
}
__attribute__((constructor)) static void watch(void) { _dyld_register_func_for_add_image(image_added); }
static uint64_t x_mach_time(void)
{
	uintptr_t from = (uintptr_t)__builtin_return_address(0), m = __atomic_load_n(&mon, __ATOMIC_ACQUIRE);
	return m && from >= m && from < mon_end ? counter(mach_absolute_time()) : mach_absolute_time();
}
static hv_return_t x_run(hv_vcpu_t id)
{
	struct vcpu *v = get(id);
	struct { struct hvp_hdr h; struct hvp_run q; struct hvp_reg r[1 + HVP_NREG + 32 + NSYSALL]; } m;
	struct hvp_exit x;
	unsigned n = 0, i;

	if (!v) return HV_BAD_ARGUMENT;
	asking = 0;
	// CNTVCT is mach_absolute_time() less the offset; the VM's is moved when the offset changes (a VM that was paused, or
	// loaded), not once per vCPU. This machine's counter runs at 1 GHz, mach time at 24 MHz.
	pthread_mutex_lock(&lock);
	if (v->has_voff && (!voff_set || voff_now != v->voff)) {
		// under the lock and answered: no other vCPU runs with the old one in between, or the VM's clock stands still
		// until it has caught up
		struct hvp_map c = { mon ? counter(mach_absolute_time()) - v->voff : counter(mach_absolute_time() - v->voff), id, 0, { 0 } };
		if (memop(HVP_COUNTER, &c)) ERR("the VM's counter was not set");
		voff_set = 1;
		voff_now = v->voff;
	}
	pthread_mutex_unlock(&lock);
	for (i = 0; i < NSYSALL; i++) if (v->sdirty[i]) m.r[n++] = (struct hvp_reg){ 2, sysid(i), { v->sys[i], 0 } };
	for (i = 0; i < HVP_NREG; i++) if (v->rdirty[i]) m.r[n++] = (struct hvp_reg){ 0, i, { v->r[i], 0 } };
	for (i = 0; i < 32; i++) if (v->qdirty[i]) { m.r[n] = (struct hvp_reg){ 1, i, { 0 } }; memcpy(m.r[n++].v, &v->q[i], 16); }
	m.q = (struct hvp_run){ (uint32_t)v->irq, (uint32_t)v->fiq, (uint32_t)v->vmask, n };
	m.h = (struct hvp_hdr){ HVP_MAGIC, HVP_RUN, (uint32_t)(sizeof m.q + n * sizeof *m.r), 0 };
	memset(v->rdirty, 0, sizeof v->rdirty);
	memset(v->qdirty, 0, sizeof v->qdirty);
	memset(v->sdirty, 0, sizeof v->sdirty);
	v->irq = v->fiq = 0;	// a pending interrupt lasts for one run
	__atomic_add_fetch(&running, 1, __ATOMIC_RELAXED);
	int gone = wr(v->s, &m, sizeof m.h + m.h.len) || rd(v->s, &x, sizeof x);
	__atomic_sub_fetch(&running, 1, __ATOMIC_RELAXED);
	if (gone) { ERR("vcpu %llu: hvd is gone", id); return HV_ERROR; }
	memcpy(v->r, x.x, sizeof x.x);
	v->r[HV_REG_PC] = x.pc;
	v->r[HV_REG_CPSR] = x.cpsr;
	v->sys[sysidx(HV_SYS_REG_CNTV_CTL_EL0)] = x.cntv_ctl;
	v->sys[sysidx(HV_SYS_REG_CNTV_CVAL_EL0)] = x.cntv_cval;
	v->have_gpr = 1;
	v->have_all = 0;
	v->exit.reason = x.reason;
	v->exit.exception.syndrome = x.esr;
	v->exit.exception.virtual_address = x.far;
	v->exit.exception.physical_address = x.ipa;
	if (x.reason == HV_EXIT_REASON_VTIMER_ACTIVATED) v->vmask = 1;
	if (x.reason == HV_EXIT_REASON_UNKNOWN) { ERR("vcpu %llu stopped at pc %#llx (hvd's log says why)", id, x.pc); return HV_ILLEGAL_GUEST_STATE; }
	return HV_SUCCESS;
}
static hv_return_t x_vcpus_exit(hv_vcpu_t *ids, uint32_t n)
{
	pthread_mutex_lock(&lock);
	for (uint32_t i = 0; i < n; i++) if (ctl >= 0) hdr(ctl, HVP_EXIT, (uint32_t)ids[i], 0);
	pthread_mutex_unlock(&lock);
	return HV_SUCCESS;
}
static hv_return_t x_pending(hv_vcpu_t id, hv_interrupt_type_t t, bool on)
{
	struct vcpu *v = get(id);
	if (!v) return HV_BAD_ARGUMENT;
	if (t == HV_INTERRUPT_TYPE_IRQ) v->irq = on; else v->fiq = on;
	return HV_SUCCESS;
}
static hv_return_t x_vmask(hv_vcpu_t id, bool m) { struct vcpu *v = get(id); if (!v) return HV_BAD_ARGUMENT; v->vmask = m; return HV_SUCCESS; }
static hv_return_t x_voff(hv_vcpu_t id, uint64_t o) { struct vcpu *v = get(id); if (!v) return HV_BAD_ARGUMENT; v->voff = o; v->has_voff = 1; return HV_SUCCESS; }
static hv_return_t x_exec_time(hv_vcpu_t id, uint64_t *t) { (void)id; *t = 0; return HV_SUCCESS; }
static hv_return_t x_trap(hv_vcpu_t id, bool on) { if (on) ERR("vcpu %llu: no debug traps here", id); return HV_SUCCESS; }

#define INTERPOSE(mine, theirs) \
	__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *a, *b; } ip_##theirs = { (const void *)mine, (const void *)theirs }
INTERPOSE(x_vm_create, hv_vm_create);
INTERPOSE(x_vm_destroy, hv_vm_destroy);
INTERPOSE(x_vm_map, hv_vm_map);
INTERPOSE(x_vm_unmap, hv_vm_unmap);
INTERPOSE(x_vm_protect, hv_vm_protect);
INTERPOSE(x_ipa, hv_vm_config_get_default_ipa_size);
INTERPOSE(x_ipa, hv_vm_config_get_max_ipa_size);
INTERPOSE(x_set_ipa, hv_vm_config_set_ipa_size);
INTERPOSE(x_el2, hv_vm_config_get_el2_supported);
INTERPOSE(x_set_el2, hv_vm_config_set_el2_enabled);
INTERPOSE(x_svl, hv_sme_config_get_max_svl_bytes);
INTERPOSE(x_feature, hv_vcpu_config_get_feature_reg);
INTERPOSE(x_granule, hv_vm_config_set_ipa_granule);
INTERPOSE(x_gic_reset, hv_gic_reset);
INTERPOSE(x_state_create, hv_gic_state_create);
INTERPOSE(x_state_size, hv_gic_state_get_size);
INTERPOSE(x_state_data, hv_gic_state_get_data);
INTERPOSE(x_state_set, hv_gic_set_state);
INTERPOSE(x_msi_base, hv_gic_config_set_msi_region_base);
INTERPOSE(x_msi_range, hv_gic_config_set_msi_interrupt_range);
INTERPOSE(x_gic_align, hv_gic_get_msi_region_base_alignment);
INTERPOSE(x_msi_send, hv_gic_send_msi);
INTERPOSE(x_msi_get, hv_gic_get_msi_reg);
INTERPOSE(x_msi_set, hv_gic_set_msi_reg);
INTERPOSE(x_gic_intid, hv_gic_get_intid);
INTERPOSE(x_gic_align, hv_gic_get_distributor_base_alignment);
INTERPOSE(x_gic_align, hv_gic_get_redistributor_base_alignment);
INTERPOSE(x_gic_rsize, hv_gic_get_redistributor_size);
INTERPOSE(x_gic_spis, hv_gic_get_spi_interrupt_range);
INTERPOSE(x_gic_create, hv_gic_create);
INTERPOSE(x_gic_dist, hv_gic_config_set_distributor_base);
INTERPOSE(x_gic_redist, hv_gic_config_set_redistributor_base);
INTERPOSE(x_gic_spi, hv_gic_set_spi);
INTERPOSE(x_gicd_get, hv_gic_get_distributor_reg);
INTERPOSE(x_gicd_set, hv_gic_set_distributor_reg);
INTERPOSE(x_gicr_get, hv_gic_get_redistributor_reg);
INTERPOSE(x_gicr_set, hv_gic_set_redistributor_reg);
INTERPOSE(x_icc_get, hv_gic_get_icc_reg);
INTERPOSE(x_icc_set, hv_gic_set_icc_reg);
INTERPOSE(x_vcpu_create, hv_vcpu_create);
INTERPOSE(x_vcpu_destroy, hv_vcpu_destroy);
INTERPOSE(x_get_reg, hv_vcpu_get_reg);
INTERPOSE(x_set_reg, hv_vcpu_set_reg);
INTERPOSE(x_get_q, hv_vcpu_get_simd_fp_reg);
INTERPOSE(x_set_q, hv_vcpu_set_simd_fp_reg);
INTERPOSE(x_get_sys, hv_vcpu_get_sys_reg);
INTERPOSE(x_set_sys, hv_vcpu_set_sys_reg);
INTERPOSE(x_run, hv_vcpu_run);
INTERPOSE(x_vcpus_exit, hv_vcpus_exit);
INTERPOSE(x_pending, hv_vcpu_set_pending_interrupt);
INTERPOSE(x_vmask, hv_vcpu_set_vtimer_mask);
INTERPOSE(x_voff, hv_vcpu_set_vtimer_offset);
INTERPOSE(x_mach_time, mach_absolute_time);
INTERPOSE(x_exec_time, hv_vcpu_get_exec_time);
INTERPOSE(x_trap, hv_vcpu_set_trap_debug_exceptions);
INTERPOSE(x_trap, hv_vcpu_set_trap_debug_reg_accesses);
