// Messages between libhvkvm.dylib (macOS) and hvd (Linux). Little-endian, fixed size.
#pragma once
#include <stdint.h>
#define HVP_PORT 3246	// a second hvd: HVD_PORT there, HVKVM_PORT here
#define HVP_MAGIC 0x4d564b48u
enum { HVP_HELLO = 1, HVP_VCPU, HVP_FEATURES, HVP_MAP, HVP_UNMAP, HVP_PROTECT, HVP_EXIT, HVP_RUN, HVP_GET, HVP_SET, HVP_GIC, HVP_SPI, HVP_GICREG, HVP_GICRESET, HVP_REMAP, HVP_SAVE, HVP_LOAD, HVP_MSI, HVP_COUNTER };
// every request: a header, then len bytes
struct hvp_hdr { uint32_t magic, op, len, arg; };
// a MAP names the pages by a nonce their first 16 bytes hold (hvd looks for them among xnudrmd's guest blobs)
struct hvp_map { uint64_t ipa, size, flags, nonce[2]; };
// GIC: ipa and size are the distributor's and the redistributors' addresses. SPI: arg is intid << 1 | level, no reply.
// GICREG: ipa the KVM attribute group, size the attribute, flags 1 to write nonce[0]; the reply is { status, value }
// REMAP: MAP of pages unmapped lately, with the nonce in their last 16 bytes too; -ENOENT when hvd no longer has them
// SAVE: the reply is { int64_t status, len } and len bytes, the GIC and what KVM keeps of each vCPU that hv_sys_reg_t does
// not name (the PMU, for one). LOAD: len is the length of what SAVE gave, which follows; the reply is an int32_t.
// COUNTER: the VM's virtual counter becomes ipa; size is a vCPU that is not running
// MSI: ipa is the frame's address, size the first SPI, flags how many
struct hvp_state { uint32_t magic, ncpu, nent, pad; };
struct hvp_ent { uint32_t kind, cpu; uint64_t attr, v[2]; };	// kind: a KVM_DEV_ARM_VGIC_GRP_*, or 100 for a KVM_*_ONE_REG id
#define HVP_NREG 35	// x0-x30, pc, fpcr, fpsr, cpsr: hv_reg_t's numbers
struct hvp_reg { uint32_t kind, id; uint64_t v[2]; };	// kind 0: hv_reg_t, 1: SIMD, 2: hv_sys_reg_t
struct hvp_run { uint32_t irq, fiq, vtimer_masked, nregs; };	// nregs struct hvp_reg follow
struct hvp_exit { uint32_t reason, pad; uint64_t esr, far, ipa, x[31], pc, cpsr, cntv_ctl, cntv_cval; };
// GET: nregs struct hvp_reg with kind and id; the reply is the same array filled in, v[1] of a sysreg: 1 when KVM has it
enum { HVP_CANCELED, HVP_EXCEPTION, HVP_VTIMER, HVP_UNKNOWN };	// hv_exit_reason_t
