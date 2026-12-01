/* Copyright (C) 2026-present PortareOS */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Run the Xbox guest CPU through KVM on x86-64 Linux. Guest code runs at CPL 3 with IOPL 3
 * for Xbox-style CLI, STI, PUSHFD, POPFD and port I/O. Privileged instructions such as SIDT
 * under UMIP trap to a ring-0 stub that exits through HLT. Report system operations to the
 * kernel in the same frame format as FEX.
 *
 * Use one RAM memslot backed by vm->phys. Device windows have no memslot, so accesses exit as
 * KVM_EXIT_MMIO. Mirror vm.c's page mappings and protections through nc_vm_prot_hook. The
 * GDT, IDT, TSS and stubs use supervisor-only pages at 0x1000–0x6FFF.
 *
 * Emulate port and MMIO accesses, then complete them with KVM_RUN using immediate_exit before
 * invoking the kernel. Otherwise KVM could finish the access on a frame already replaced by a
 * thread switch. Stubs preserve general registers. Read and write EIP, EFLAGS and ESP through
 * the ring-0 exception frame for IRET.
 */
#include "native/cpu/cpu.h"
#include "native/core/vm.h"
#include "native/core/mmio.h"
#include "native/cpu/kvm_rsqrt.h"
#include "native/cpu/kvm_fault_guest.h"
#include "native/cpu/kvm_rsqrt_guest.h"
#include "native/cpu/kvm_rsqrt_scan.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

const char nc_cpu_backend[] = "kvm";

/* Guest physical: RAM at 0, the backend's own pages at SYS_GPA. */
#define SYS_GPA   0x40000000u
#define SYS_PD0   0x000000u /* two identical page directories: CR3 moved between */
#define SYS_PD1   0x001000u /* them flushes the guest's TLB */
#define SYS_PT    0x002000u /* page table i: VAs i << 22 */
#define SYS_LOW   (SYS_PT + 1024u * NC_PAGE)
/* the guest's view of them: linear 0x1000.., supervisor-only */
#define LIN_GDT   0x1000u
#define LIN_IDT   0x2000u
#define LIN_TSS   0x3000u
#define LIN_STUBS 0x4000u
#define LIN_STACK 0x7000u /* top of two pages: ESP0 */
/* in-guest RSQRT and RCP: kvm_rsqrt_guest.h's #BP handler and lane
 * routines, a routine per form (scalar or packed, destination, source or
 * memory) for both families, the Intel mantissas, the armed sites and
 * from the end down a stub per memory form; up to where titles load */
#define LIN_RSQ_CODE  0x7000u
#define LIN_RSQ_LANE  0x7100u
#define LIN_RCP_LANE  0x7180u
#define LIN_RSQ_FAM   0x7200u /* {lane, table} of family 0 RSQRT, 1 RCP */
#define LIN_RSQ_HITS  0x7210u /* the handler's corrections, counted (64 bits a family) */
#define LIN_RSQ_RTN   0x8000u /* register forms: 64 packed of 64 bytes, 64 scalar of 32 */
#define LIN_RSQ_MRTN  0x9800u /* memory forms: 16 of 64 bytes, by scalar and destination */
#define LIN_RSQ_MEM   0x9C00u /* rsqrt_guest_mem */
#define RSQ_STUB      16u
#define LIN_RCP_TABLE 0xA000u /* 2048 u16 */
#define LIN_RSQ_TABLE 0xB000u /* 2048 u16 */
#define LIN_RSQ_SITES 0xC000u /* count, then {eip, u16 routine, u8 length, u8 family} each, ascending */
#define RSQ_GUEST_MAX ((LIN_END - LIN_RSQ_SITES - 4u) / 8u)
/* Guest #PF and NMI handlers, saved CR2, and TLB invalidation list. */
#define LIN_FLT_PF   0x7400u
#define LIN_FLT_NMI  0x7440u
#define LIN_FLT_CR2  0x7800u
#define LIN_FLT_INV  0x7804u
#define INV_MAX      32u
#define LIN_END   0x10000u
#define SYS_SIZE  (SYS_LOW + (LIN_END - LIN_GDT))

#define SEL_CODE0 0x08u
#define SEL_DATA0 0x10u
#define SEL_CODE3 0x1Bu
#define SEL_DATA3 0x23u
#define SEL_FS    0x2Bu
#define SEL_TSS   0x30u

#define PTE_P   0x001u
#define PTE_RW  0x002u
#define PTE_US  0x004u
#define PTE_PCD 0x010u

#define EFL_TF   0x100u
#define EFL_IF   0x200u
#define EFL_IOPL 0x3000u

#define GUEST_KHZ 733333u
#define STUB_HLT  8u /* stub v's HLT ends at LIN_STUBS + 16 v + STUB_HLT */
#define KICK_SIGNAL (SIGRTMIN + 3)

struct NcFrame {
    NcCpu *cpu;
    uint64_t regs[8]; /* x86 order (nc_frame_regs); ESP the title's */
    uint64_t rip;
    uint32_t eflags;
    bool fpu_valid, fpu_dirty;
    struct kvm_fpu fpu;
};

/* A guest thread's state while it isn't running (NcCpuContext's blob). */
typedef struct KvmContext {
    uint64_t regs[8];
    uint64_t rip;
    uint32_t eflags, pad;
    struct kvm_fpu fpu;
} KvmContext;
_Static_assert(sizeof(KvmContext) <= sizeof(NcCpuContext), "KvmContext outgrew NcCpuContext");

typedef struct Hook {
    uint32_t eip;
    uint8_t orig;
} Hook;
#define MAX_HOOKS 64

typedef struct RsqrtSite {
    uint32_t eip, pa;
    uint8_t bytes[15];
    unsigned len;
    bool armed;
    uint8_t dst, src;           /* as decoded when armed */
    bool scalar, mem;
    bool rcp;                   /* RCPSS/RCPPS */
    bool left;                  /* an RCP register form left to the host CPU, counted once */
} RsqrtSite;

struct NcCpu {
    NcCpuConfig cfg;
    NcVm *vm;
    int kvm, vmfd, vcpu;
    struct kvm_run *run;
    size_t run_size;
    struct kvm_xsave *xsave; /* fpu_get / fpu_set's buffer; NULL: KVM_GET/SET_FPU */
    size_t xsave_size;
    bool xsave2;           /* KVM_GET_XSAVE2 reads it (larger than struct kvm_xsave) */
    uint8_t *sys;          /* host view of SYS_GPA */
    bool sync;             /* KVM_CAP_SYNC_REGS: the general registers travel in cpu->run (regs_get) */
    bool sync_valid;       /* cpu->run's copy is the vCPU's: a KVM_RUN returned, or regs_set wrote it */
    struct kvm_coalesced_mmio_ring *quiet; /* writes KVM kept back for direct_pages' quiet registers */
    uint32_t fs_base;
    struct kvm_sregs sregs; /* the ring-3 state's, CR3 the current directory */
    bool pd1;              /* CR3 at SYS_PD1 */
    pthread_t thread;      /* nc_cpu_run's */
    bool running;
    volatile int irq;      /* nc_cpu_request_interrupt */
    volatile int flush;    /* pending full TLB flush */
    bool guest_fault;      /* guest CR2 capture and per-page TLB invalidation */
    volatile int inv_lock;
    uint32_t inv[INV_MAX]; /* pending invalidations, protected by inv_lock */
    unsigned ninv;
    uint64_t inv_sent, inv_pages, flushes;
    volatile int in_guest; /* from before the flush check to KVM_RUN's return */
    volatile uint64_t exits; /* KVM_RUN returns, counted at once */
    NcFrame frame;
    bool in_stub;          /* the frame is a stub exit's (ring-0 stack holds the title's EIP...) */
    uint32_t stub_esp;
    uint32_t last_eip;
    /* time */
    uint32_t host_khz;
    uint64_t paused;       /* host ticks left out of the guest's count */
    bool tsc_soft;         /* trap guest RDTSC with CR4.TSD */
    uint64_t tsc_traps;
    /* hooks: int3 over each, the title's byte kept */
    Hook hooks[MAX_HOOKS];
    unsigned nhooks;
    uint32_t stepping;     /* a hook's EIP run once with TF set (nc_frame_bypass_hook), 0 none */
    bool rsqrt_on;      /* an AMD host with sites to correct */
    RsqrtSite *rsqrt_sites;     /* ascending by eip */
    unsigned nrsqrt;
    uint64_t rsqrt_hits;
    bool rsqrt_inguest;         /* register forms in the guest's #BP handler */
    bool rsqrt_guest_stale;     /* a site armed or disarmed since the guest's table was written */
    uint64_t rcp_hits;
    unsigned reg_armed[2];      /* armed register forms, RSQRT and RCP: RCP's are all in the guest's table */
    unsigned rcp_left_full;
};

/* A register form's routine. */
static uint32_t rsqrt_rtn(bool scalar, unsigned dst, unsigned src)
{
    const uint32_t form = dst << 3 | src;
    return scalar ? LIN_RSQ_RTN + 64 * 64 + form * 32 : LIN_RSQ_RTN + form * 64;
}

static void rsqrt_patch(NcCpu *cpu, uint32_t va, uint32_t len);
static void direct_pages(NcCpu *cpu);
static void rsqrt_emit(NcCpu *cpu, uint32_t at, bool scalar, unsigned dst, unsigned src);
static void rsqrt_emit_mem(NcCpu *cpu, uint32_t at, bool scalar, unsigned dst);
static bool sysop(NcCpu *cpu, enum NcSysOp op, unsigned size);
static void rsqrt_restore(NcCpu *cpu);

static NcCpu *g_cpu; /* the one CPU, for nc_vm_prot_hook */
static struct sigaction g_prev_kick; /* the kick signal's handler before, given back */
static void (*g_prev_hook)(uint32_t va, uint32_t len, int prot); /* chained */

static inline uint64_t host_tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* The vCPU's general registers. With KVM_CAP_SYNC_REGS they are in cpu->run:
 * KVM stores them there whenever KVM_RUN returns and takes them back from
 * there, marked dirty, at the next one, so an exit that reads and writes
 * them (every stub exit: a system instruction, a page fault) makes no
 * system call for it. Otherwise KVM_GET_REGS and KVM_SET_REGS, as before
 * the first KVM_RUN in any case. */
static bool regs_get(NcCpu *cpu, struct kvm_regs *r)
{
    if (cpu->sync_valid) {
        *r = cpu->run->s.regs.regs;
        return true;
    }
    return ioctl(cpu->vcpu, KVM_GET_REGS, r) == 0;
}

static bool regs_set(NcCpu *cpu, const struct kvm_regs *r)
{
    if (cpu->sync) {
        cpu->run->s.regs.regs = *r;
        cpu->run->kvm_dirty_regs |= KVM_SYNC_X86_REGS;
        cpu->sync_valid = true;
        return true;
    }
    return ioctl(cpu->vcpu, KVM_SET_REGS, r) == 0;
}

static void fatal(NcCpu *cpu, const char *what)
{
    struct kvm_regs r;
    memset(&r, 0, sizeof(r));
    regs_get(cpu, &r);
    nc_log("hakuX-lr-native-kvm", "%s: eip %08llx esp %08llx eflags %08llx eax %08llx (%s)", what,
           (unsigned long long)r.rip, (unsigned long long)r.rsp, (unsigned long long)r.rflags,
           (unsigned long long)r.rax, strerror(errno));
    abort();
}

/* ------------------------------------------------------------ page tables */

static inline uint32_t *pt_entry(NcCpu *cpu, uint32_t va)
{
    return (uint32_t *)(cpu->sys + SYS_PT) + (va >> 12);
}

/* What vm.c has at va, as a PTE: its frame and protection; a device's
 * window (identity, no memslot: MMIO exits); the backend's pages. */
static uint32_t pte_for(NcCpu *cpu, uint32_t va)
{
    if (va >= LIN_GDT && va < LIN_END) {
        return (SYS_GPA + SYS_LOW + (va - LIN_GDT)) | PTE_P | PTE_RW;
    }
    if (va < 0x10000u) {
        return 0;
    }
    const uint32_t page = va >> 12;
    const uint32_t e = cpu->vm->pte[page];
    if (e & NC_PTE_VALID) {
        const uint8_t prot = cpu->vm->vprot[page];
        if (!(prot & PROT_READ)) {
            return 0;
        }
        return (e & ~0xFFFu) | PTE_P | PTE_US | ((prot & PROT_WRITE) ? PTE_RW : 0);
    }
    if (cpu->cfg.mmio_window && cpu->cfg.mmio_window(va & ~0xFFFu)) {
        return (va & ~0xFFFu) | PTE_P | PTE_RW | PTE_US | PTE_PCD;
    }
    return 0;
}

/* Queue the invalidation before shootdown checks in_guest. Request a full
 * flush if guest invalidation is disabled or the queue is full. */
static void inv_push(NcCpu *cpu, uint32_t va)
{
    if (!cpu->guest_fault) {
        __atomic_store_n(&cpu->flush, 1, __ATOMIC_SEQ_CST);
        return;
    }
    while (__atomic_exchange_n(&cpu->inv_lock, 1, __ATOMIC_SEQ_CST)) {
    }
    if (cpu->ninv < INV_MAX) {
        cpu->inv[cpu->ninv++] = va;
    } else {
        __atomic_store_n(&cpu->flush, 1, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&cpu->inv_lock, 0, __ATOMIC_SEQ_CST);
}

/* Update PTEs for [va, va + len). Queue invalidation for lost permissions
 * or changed mappings. When access is granted, #PF handles any stale entry. */
static bool pte_update(NcCpu *cpu, uint32_t va, uint32_t len)
{
    bool any = false;
    for (uint64_t a = va & ~0xFFFu; a < (uint64_t)va + len; a += NC_PAGE) {
        uint32_t *p = pt_entry(cpu, (uint32_t)a);
        const uint32_t old = __atomic_load_n(p, __ATOMIC_RELAXED);
        const uint32_t now = pte_for(cpu, (uint32_t)a);
        if (old == now) {
            continue;
        }
        __atomic_store_n(p, now, __ATOMIC_RELEASE);
        const bool lost = (old & PTE_P) && (!(now & PTE_P) || ((old & PTE_RW) && !(now & PTE_RW)) ||
                                            ((old ^ now) & ~0xFFFu));
        if (lost) {
            inv_push(cpu, (uint32_t)a);
            any = true;
        }
    }
    return any;
}

/* A page lost access on another thread (the decode thread re-protecting
 * guest RAM) while the guest may be running: back only once the guest can
 * no longer use the old entry, as mprotect is. The vCPU flushes before
 * every entry (tlb_flush), so it is enough that it has been outside KVM_RUN
 * since the PTE changed: out of it now, or kicked out and counted. It never
 * waits on this thread (exits counts before any handler runs), so a vCPU in
 * a kernel call or a fault handler doesn't hold it up. */
static void shootdown(NcCpu *cpu)
{
    if (!__atomic_load_n(&cpu->in_guest, __ATOMIC_SEQ_CST)) {
        return; /* its next entry reads the flush */
    }
    const uint64_t seen = __atomic_load_n(&cpu->exits, __ATOMIC_SEQ_CST);
    __atomic_store_n(&cpu->run->immediate_exit, 1, __ATOMIC_SEQ_CST);
    pthread_kill(cpu->thread, KICK_SIGNAL);
    for (unsigned spins = 0; __atomic_load_n(&cpu->in_guest, __ATOMIC_SEQ_CST) &&
                             __atomic_load_n(&cpu->exits, __ATOMIC_SEQ_CST) == seen;
         spins++) {
        if (spins > 64) {
            sched_yield();
        }
    }
}

/* vm.c: a guest view's mapping or protection changed (under its lock), on
 * whichever thread made it. */
static void prot_hook(uint32_t va, uint32_t len, int prot)
{
    if (g_prev_hook) {
        g_prev_hook(va, len, prot);
    }
    NcCpu *cpu = g_cpu;
    if (!cpu) {
        return;
    }
    if (va < 0x10000u) {
        static unsigned warned;
        if (warned++ < 4) {
            nc_log("hakuX-lr-native-kvm", "vm: a guest mapping at %08x, over the backend's own pages", va);
        }
    }
    if (pte_update(cpu, va, len) && __atomic_load_n(&cpu->running, __ATOMIC_ACQUIRE) &&
        !pthread_equal(pthread_self(), cpu->thread)) {
        shootdown(cpu);
    }
}

static uint8_t *lin(NcCpu *cpu, uint32_t l);

/* Queue an NMI only if KVM can deliver it on entry. An interrupt shadow
 * or an NMI already pending, injected, or masked requires a full flush. */
static bool inv_send(NcCpu *cpu, const uint32_t *va, unsigned n)
{
    if (!cpu->sync_valid) {
        return false;
    }
    const struct kvm_vcpu_events *ev = &cpu->run->s.regs.events;
    uint8_t *list = lin(cpu, LIN_FLT_INV);
    if (ev->interrupt.shadow || ev->nmi.injected || ev->nmi.pending || ev->nmi.masked) {
        return false;
    }
    /* Clear any list left behind by a lost NMI. */
    nc_wr32(list, 0);
    for (unsigned i = 0; i < n; i++) {
        nc_wr32(list + 4 * (i + 1), va[i]);
    }
    nc_wr32(list, n);
    if (ioctl(cpu->vcpu, KVM_NMI, 0) < 0) {
        nc_wr32(list, 0);
        return false;
    }
    cpu->inv_sent++;
    cpu->inv_pages += n;
    return true;
}

static void tlb_flush(NcCpu *cpu)
{
    uint32_t va[INV_MAX];
    unsigned n = 0;
    if (cpu->guest_fault) {
        while (__atomic_exchange_n(&cpu->inv_lock, 1, __ATOMIC_SEQ_CST)) {
        }
        n = cpu->ninv;
        memcpy(va, cpu->inv, n * sizeof(va[0]));
        cpu->ninv = 0;
        __atomic_store_n(&cpu->inv_lock, 0, __ATOMIC_SEQ_CST);
    }
    const bool all = __atomic_exchange_n(&cpu->flush, 0, __ATOMIC_SEQ_CST);
    if (!all && (!n || inv_send(cpu, va, n))) {
        return;
    }
    cpu->flushes++;
    struct kvm_sregs s;
    if (ioctl(cpu->vcpu, KVM_GET_SREGS, &s) < 0) {
        fatal(cpu, "KVM_GET_SREGS");
    }
    cpu->pd1 = !cpu->pd1;
    s.cr3 = SYS_GPA + (cpu->pd1 ? SYS_PD1 : SYS_PD0);
    if (ioctl(cpu->vcpu, KVM_SET_SREGS, &s) < 0) {
        fatal(cpu, "KVM_SET_SREGS (TLB flush)");
    }
    cpu->sregs.cr3 = s.cr3;
}

/* ------------------------------------------------------------ setup */

static uint64_t desc(uint32_t base, uint32_t limit, uint8_t access, uint8_t flags)
{
    return (uint64_t)(limit & 0xFFFFu) | ((uint64_t)(base & 0xFFFFFFu) << 16) | ((uint64_t)access << 40) |
           ((uint64_t)((limit >> 16) & 0xFu) << 48) | ((uint64_t)(flags & 0xFu) << 52) |
           ((uint64_t)(base >> 24) << 56);
}

static struct kvm_segment seg(uint16_t sel, uint32_t base, bool code, unsigned dpl)
{
    return (struct kvm_segment){.base = base, .limit = 0xFFFFFFFFu, .selector = sel, .type = code ? 0xB : 0x3,
                                .present = 1, .dpl = dpl, .db = 1, .s = 1, .g = 1};
}

static bool errcode_vector(unsigned v)
{
    return v == 8 || (v >= 10 && v <= 14) || v == 17 || v == 21 || v == 29 || v == 30;
}

static uint8_t *lin(NcCpu *cpu, uint32_t l)
{
    return cpu->sys + SYS_LOW + (l - LIN_GDT);
}

static void build_tables(NcCpu *cpu)
{
    uint64_t *gdt = (uint64_t *)lin(cpu, LIN_GDT);
    gdt[SEL_CODE0 >> 3] = desc(0, 0xFFFFF, 0x9A, 0xC);
    gdt[SEL_DATA0 >> 3] = desc(0, 0xFFFFF, 0x92, 0xC);
    gdt[SEL_CODE3 >> 3] = desc(0, 0xFFFFF, 0xFA, 0xC);
    gdt[SEL_DATA3 >> 3] = desc(0, 0xFFFFF, 0xF2, 0xC);
    gdt[SEL_FS >> 3] = desc(cpu->fs_base, 0xFFFFF, 0xF2, 0xC);
    gdt[SEL_TSS >> 3] = desc(LIN_TSS, 0x67, 0x89, 0);

    uint8_t *tss = lin(cpu, LIN_TSS);
    nc_wr32(tss + 4, LIN_STACK);  /* ESP0 */
    nc_wr32(tss + 8, SEL_DATA0);  /* SS0 */
    nc_wr32(tss + 0x64, 0x68u << 16); /* no I/O bitmap: IOPL 3 allows every port */

    uint8_t *stubs = lin(cpu, LIN_STUBS);
    uint32_t *idt = (uint32_t *)lin(cpu, LIN_IDT);
    for (unsigned v = 0; v < 256; v++) {
        uint8_t *s = stubs + 16 * v;
        unsigned n = 0;
        if (!errcode_vector(v)) {
            s[n++] = 0x6A; /* push 0: a uniform frame */
            s[n++] = 0x00;
        }
        s[n++] = 0x68; /* push imm32 v */
        nc_wr32(s + n, v);
        n += 4;
        s[n++] = 0xF4; /* hlt: to the host */
        /* the HLT ends at STUB_HLT in every stub: NOPs before a shorter one */
        if (n < STUB_HLT) {
            memmove(s + STUB_HLT - n, s, n);
            memset(s, 0x90, STUB_HLT - n);
            n = STUB_HLT;
        }
        s[n++] = 0x83; /* add esp, 8 */
        s[n++] = 0xC4;
        s[n++] = 0x08;
        s[n++] = 0xCF; /* iret */
        const uint32_t off = LIN_STUBS + 16 * v;
        /* DPL 0 makes guest software INTs to error-code vectors or vector 2 raise #GP. */
        const unsigned dpl = errcode_vector(v) || v == 2 ? 0 : 3;
        idt[2 * v] = (SEL_CODE0 << 16) | (off & 0xFFFFu);
        idt[2 * v + 1] = (off & 0xFFFF0000u) | 0x8E00u | (dpl << 13);
    }
    if (cpu->rsqrt_inguest) {
        /* #BP to the in-guest handler; what it doesn't take reaches vector
         * 3's stub above, as every INT3 did */
        memcpy(lin(cpu, LIN_RSQ_CODE), rsqrt_guest_handler, sizeof(rsqrt_guest_handler));
        memcpy(lin(cpu, LIN_RSQ_LANE), rsqrt_guest_lane, sizeof(rsqrt_guest_lane));
        memcpy(lin(cpu, LIN_RCP_LANE), rcp_guest_lane, sizeof(rcp_guest_lane));
        memcpy(lin(cpu, LIN_RSQ_TABLE), nc_rsqrt_intel_mantissa(), 2048 * sizeof(uint16_t));
        memcpy(lin(cpu, LIN_RCP_TABLE), nc_rcp_intel_mantissa(), 2048 * sizeof(uint16_t));
        nc_wr32(lin(cpu, LIN_RSQ_FAM), LIN_RSQ_LANE);
        nc_wr32(lin(cpu, LIN_RSQ_FAM + 4), LIN_RSQ_TABLE);
        nc_wr32(lin(cpu, LIN_RSQ_FAM + 8), LIN_RCP_LANE);
        nc_wr32(lin(cpu, LIN_RSQ_FAM + 12), LIN_RCP_TABLE);
        memcpy(lin(cpu, LIN_RSQ_MEM), rsqrt_guest_mem, sizeof(rsqrt_guest_mem));
        for (unsigned form = 0; form < 128; form++) {
            rsqrt_emit(cpu, rsqrt_rtn(form >> 6, (form >> 3) & 7, form & 7), form >> 6, (form >> 3) & 7, form & 7);
        }
        for (unsigned form = 0; form < 16; form++) {
            rsqrt_emit_mem(cpu, LIN_RSQ_MRTN + form * 64, form >> 3, form & 7);
        }
        nc_wr32(lin(cpu, LIN_RSQ_SITES), 0);
        idt[2 * 3] = (SEL_CODE0 << 16) | (LIN_RSQ_CODE & 0xFFFFu);
        idt[2 * 3 + 1] = (LIN_RSQ_CODE & 0xFFFF0000u) | 0x8E00u | (3u << 13);
    }

    if (cpu->guest_fault) {
        memcpy(lin(cpu, LIN_FLT_PF), fault_guest_pf, sizeof(fault_guest_pf));
        memcpy(lin(cpu, LIN_FLT_NMI), fault_guest_nmi, sizeof(fault_guest_nmi));
        nc_wr32(lin(cpu, LIN_FLT_INV), 0);
        idt[2 * 14] = (SEL_CODE0 << 16) | (LIN_FLT_PF & 0xFFFFu);
        idt[2 * 14 + 1] = (LIN_FLT_PF & 0xFFFF0000u) | 0x8E00u;
        idt[2 * 2] = (SEL_CODE0 << 16) | (LIN_FLT_NMI & 0xFFFFu);
        idt[2 * 2 + 1] = (LIN_FLT_NMI & 0xFFFF0000u) | 0x8E00u;
    }

    uint32_t *pd0 = (uint32_t *)(cpu->sys + SYS_PD0), *pd1 = (uint32_t *)(cpu->sys + SYS_PD1);
    for (unsigned i = 0; i < 1024; i++) {
        pd0[i] = pd1[i] = (SYS_GPA + SYS_PT + i * NC_PAGE) | PTE_P | PTE_RW | PTE_US;
    }
    for (uint64_t va = 0; va < (1ull << 32); va += NC_PAGE) {
        *pt_entry(cpu, (uint32_t)va) = pte_for(cpu, (uint32_t)va);
    }
}

static bool set_cpuid(NcCpu *cpu)
{
    const unsigned max = 64;
    struct kvm_cpuid2 *c = calloc(1, sizeof(*c) + max * sizeof(struct kvm_cpuid_entry2));
    if (!c) {
        return false;
    }
    unsigned n = 0;
    for (uint32_t leaf = 0; leaf <= 0x1F; leaf++) {
        struct kvm_cpuid_entry2 *e = &c->entries[n++];
        uint32_t r[4] = {0};
        cpu->cfg.cpuid(leaf, 0, r);
        *e = (struct kvm_cpuid_entry2){.function = leaf, .eax = r[0], .ebx = r[1], .ecx = r[2], .edx = r[3]};
        if (leaf == 7) {
            /* the one difference from the Pentium III's: KVM takes CR4.UMIP only
             * from a guest that has it (leaf 0 still says 2 is the highest) */
            e->flags = KVM_CPUID_FLAG_SIGNIFCANT_INDEX;
            e->ecx |= 1u << 2;
        }
    }
    for (uint32_t leaf = 0x80000000u; leaf <= 0x80000008u; leaf++) {
        uint32_t r[4] = {0};
        cpu->cfg.cpuid(leaf, 0, r);
        c->entries[n++] = (struct kvm_cpuid_entry2){.function = leaf, .eax = r[0], .ebx = r[1], .ecx = r[2],
                                                     .edx = r[3]};
    }
    c->nent = n;
    const int ret = ioctl(cpu->vcpu, KVM_SET_CPUID2, c);
    free(c);
    return ret == 0;
}

static bool host_has_umip(int kvm)
{
    const unsigned max = 256;
    struct kvm_cpuid2 *c = calloc(1, sizeof(*c) + max * sizeof(struct kvm_cpuid_entry2));
    bool has = false;
    if (c) {
        c->nent = max;
        if (ioctl(kvm, KVM_GET_SUPPORTED_CPUID, c) == 0) {
            for (unsigned i = 0; i < c->nent; i++) {
                if (c->entries[i].function == 7 && c->entries[i].index == 0) {
                    has = (c->entries[i].ecx >> 2) & 1;
                }
            }
        }
        free(c);
    }
    return has;
}

static void set_tsc_offset(NcCpu *cpu)
{
    /* Software reads already subtract paused in host ticks. */
    if (cpu->tsc_soft) {
        return;
    }
    /* KVM adds the offset after scaling: P host ticks are P x 733333 / host
     * kHz guest ticks */
    int64_t off = -(int64_t)(((unsigned __int128)cpu->paused * GUEST_KHZ + cpu->host_khz / 2) / cpu->host_khz);
    struct kvm_device_attr at = {.group = KVM_VCPU_TSC_CTRL, .attr = KVM_VCPU_TSC_OFFSET,
                                 .addr = (uint64_t)(uintptr_t)&off};
    if (ioctl(cpu->vcpu, KVM_SET_DEVICE_ATTR, &at) < 0) {
        nc_log("hakuX-lr-native-kvm", "TSC offset: %s", strerror(errno));
    }
}

static void kick_handler(int sig) {}

static bool refuse(NcCpu *cpu, const char *why)
{
    nc_log("hakuX-lr-native-kvm", "no guest CPU: %s%s%s", why, errno ? ": " : "", errno ? strerror(errno) : "");
    nc_cpu_destroy(cpu);
    return false;
}

static int rsqrt_site_cmp(const void *a, const void *b)
{
    const uint32_t x = ((const RsqrtSite *)a)->eip, y = ((const RsqrtSite *)b)->eip;
    return x < y ? -1 : x > y;
}

/* The first site at eip or above (nrsqrt: none) */
static unsigned rsqrt_from(const NcCpu *cpu, uint32_t eip)
{
    unsigned lo = 0, hi = cpu->nrsqrt;
    while (lo < hi) {
        const unsigned mid = lo + (hi - lo) / 2;
        if (cpu->rsqrt_sites[mid].eip < eip) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* The instructions corrected are the title's own, found by a walk of its
 * code (kvm_rsqrt_scan.h; NC_KVM_RSQRT=0: none), or NC_KVM_RSQRT_SITES'
 * explicit addresses in their place for an A/B check: never bytes that
 * match in mixed code and data. Actual host CPUID, not cfg.cpuid's emulated
 * Pentium III. Intel pays neither scan, patch nor per-instruction cost. */
static bool rsqrt_config(NcCpu *cpu)
{
    const char *p = getenv("NC_KVM_RSQRT_SITES"), *on = getenv("NC_KVM_RSQRT");
    const bool listed = p && *p;
    if (!nc_rsqrt_host_amd() || (!listed && ((on && !strcmp(on, "0")) || !cpu->cfg.title_image))) {
        return true;
    }
    NcRsqrtScan scan = {0};
    size_t max = 1;
    if (listed) {
        for (const char *c = p; *c; c++) {
            max += *c == ',';
        }
    } else {
        uint32_t size = 0;
        uint8_t *image = cpu->cfg.title_image(cpu->cfg.opaque, &size);
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        const bool scanned = image && nc_rsqrt_scan_xbe(image, size, &scan);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        free(image);
        if (!scanned || !(scan.nsites + scan.nrcp)) {
            if (image && !scanned) {
                nc_log("hakuX-lr-native-kvm", "Intel RSQRT: the title's code couldn't be scanned, none corrected");
            }
            nc_rsqrt_scan_free(&scan);
            return true;
        }
        const long ms = (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
        nc_log("hakuX-lr-native-kvm", "Intel RSQRT: %u instructions in the title's code (%u more unreached, %u "
               "disputed), scanned in %ld ms", scan.nsites, scan.unreached, scan.disputed, ms);
        nc_log("hakuX-lr-native-kvm", "Intel RCP: %u instructions in the title's code (%u more unreached, %u "
               "disputed)", scan.nrcp, scan.rcp_unreached, scan.rcp_disputed);
        max = scan.nsites + scan.nrcp;
    }
    cpu->rsqrt_sites = calloc(max, sizeof(*cpu->rsqrt_sites));
    if (!cpu->rsqrt_sites) {
        nc_rsqrt_scan_free(&scan);
        return false;
    }
    while (listed) {
        while (isspace((unsigned char)*p)) {
            p++;
        }
        if (!isxdigit((unsigned char)*p)) {
            return false;
        }
        char *end;
        errno = 0;
        const unsigned long at = strtoul(p, &end, 16);
        if (errno || at < 0x10000u || at > UINT32_MAX - 14u) {
            return false;
        }
        cpu->rsqrt_sites[cpu->nrsqrt++].eip = (uint32_t)at;
        p = end;
        while (isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        if (*p++ != ',') {
            return false;
        }
    }
    for (unsigned i = 0; i < scan.nsites; i++) {
        cpu->rsqrt_sites[cpu->nrsqrt++].eip = scan.sites[i];
    }
    for (unsigned i = 0; i < scan.nrcp; i++) {
        cpu->rsqrt_sites[cpu->nrsqrt++].eip = scan.rcp_sites[i];
    }
    nc_rsqrt_scan_free(&scan);
    qsort(cpu->rsqrt_sites, cpu->nrsqrt, sizeof(*cpu->rsqrt_sites), rsqrt_site_cmp);
    for (unsigned i = 1; i < cpu->nrsqrt; i++) {
        if (cpu->rsqrt_sites[i].eip == cpu->rsqrt_sites[i - 1].eip) {
            return false;
        }
    }
    cpu->rsqrt_on = true;
    const char *ig = getenv("NC_KVM_RSQRT_INGUEST");
    cpu->rsqrt_inguest = !ig || strcmp(ig, "0");
    nc_log("hakuX-lr-native-kvm", "Intel RSQRT and RCP: %u AMD-only sites (%s), register forms %s",
           cpu->nrsqrt, listed ? "NC_KVM_RSQRT_SITES" : "the title's",
           cpu->rsqrt_inguest ? "corrected in the guest" : "through the host");
    return true;
}

NcCpu *nc_cpu_create(const NcCpuConfig *cfg, uint32_t fs_base)
{
    if (!cfg->vm || !cfg->fault || !cfg->mmio || !cfg->port_in || !cfg->port_out || !cfg->cpuid) {
        nc_log("hakuX-lr-native-kvm", "no guest CPU: the core gave the KVM backend no devices or memory");
        return NULL;
    }
    NcCpu *cpu = calloc(1, sizeof(*cpu));
    if (!cpu) {
        return NULL;
    }
    cpu->cfg = *cfg;
    cpu->vm = cfg->vm;
    cpu->fs_base = fs_base;
    cpu->kvm = cpu->vmfd = cpu->vcpu = -1;
    cpu->frame.cpu = cpu;
    if (!rsqrt_config(cpu)) {
        return refuse(cpu, "invalid RSQRT sites"), NULL;
    }
    errno = 0;
    cpu->kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (cpu->kvm < 0) {
        return refuse(cpu, "/dev/kvm"), NULL;
    }
    errno = 0;
    if (ioctl(cpu->kvm, KVM_GET_API_VERSION, 0) != KVM_API_VERSION ||
        ioctl(cpu->kvm, KVM_CHECK_EXTENSION, KVM_CAP_IMMEDIATE_EXIT) <= 0) {
        return refuse(cpu, "this KVM lacks the API version or immediate exits"), NULL;
    }
    const char *soft_tsc = getenv("NC_KVM_SOFT_TSC");
    cpu->tsc_soft = ioctl(cpu->kvm, KVM_CHECK_EXTENSION, KVM_CAP_TSC_CONTROL) <= 0 ||
                    (soft_tsc && !strcmp(soft_tsc, "1"));
    if (!host_has_umip(cpu->kvm)) {
        return refuse(cpu, "no UMIP: SIDT would report the backend's IDT, not the kernel's"), NULL;
    }
    cpu->vmfd = ioctl(cpu->kvm, KVM_CREATE_VM, 0);
    if (cpu->vmfd < 0) {
        return refuse(cpu, "KVM_CREATE_VM"), NULL;
    }
    cpu->sys = mmap(NULL, SYS_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (cpu->sys == MAP_FAILED) {
        cpu->sys = NULL;
        return refuse(cpu, "the backend's pages"), NULL;
    }
    struct kvm_userspace_memory_region ram = {.slot = 0, .guest_phys_addr = 0, .memory_size = cpu->vm->ram_size,
                                              .userspace_addr = (uint64_t)(uintptr_t)cpu->vm->phys};
    struct kvm_userspace_memory_region sys = {.slot = 1, .guest_phys_addr = SYS_GPA, .memory_size = SYS_SIZE,
                                              .userspace_addr = (uint64_t)(uintptr_t)cpu->sys};
    if (ioctl(cpu->vmfd, KVM_SET_USER_MEMORY_REGION, &ram) < 0 ||
        ioctl(cpu->vmfd, KVM_SET_USER_MEMORY_REGION, &sys) < 0) {
        return refuse(cpu, "memory slots"), NULL;
    }
    cpu->vcpu = ioctl(cpu->vmfd, KVM_CREATE_VCPU, 0);
    if (cpu->vcpu < 0) {
        return refuse(cpu, "KVM_CREATE_VCPU"), NULL;
    }
    const int rs = ioctl(cpu->kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
    cpu->run_size = rs > 0 ? (size_t)rs : 0;
    cpu->run = cpu->run_size ? mmap(NULL, cpu->run_size, PROT_READ | PROT_WRITE, MAP_SHARED, cpu->vcpu, 0) : MAP_FAILED;
    if (cpu->run == MAP_FAILED) {
        cpu->run = NULL;
        return refuse(cpu, "the vCPU's run structure"), NULL;
    }
    if (!set_cpuid(cpu)) {
        return refuse(cpu, "KVM_SET_CPUID2"), NULL;
    }
    {
        const char *off = getenv("NC_KVM_SYNC_REGS");
        const int caps = ioctl(cpu->kvm, KVM_CHECK_EXTENSION, KVM_CAP_SYNC_REGS);
        cpu->sync = caps > 0 && (caps & KVM_SYNC_X86_REGS) && !(off && !strcmp(off, "0"));
        cpu->run->kvm_valid_regs = cpu->sync ? KVM_SYNC_X86_REGS : 0;
        /* Guest invalidation needs synced vCPU events and host-injected NMIs. */
        const char *gf = getenv("NC_KVM_GUEST_FAULT");
        cpu->guest_fault = cpu->sync && (caps & KVM_SYNC_X86_EVENTS) && !(gf && !strcmp(gf, "0")) &&
                           ioctl(cpu->kvm, KVM_CHECK_EXTENSION, KVM_CAP_USER_NMI) > 0;
        if (cpu->guest_fault) {
            cpu->run->kvm_valid_regs |= KVM_SYNC_X86_EVENTS;
        }
        nc_log("hakuX-lr-native-kvm", "page faults: the address and TLB entries %s",
               cpu->guest_fault ? "handled in the guest" : "through the host");
    }
    direct_pages(cpu);
    /* the FPU through the XSAVE area (fpu_get, fpu_set), sized once the
     * guest's CPUID is set */
    if (ioctl(cpu->kvm, KVM_CHECK_EXTENSION, KVM_CAP_XSAVE) > 0) {
        cpu->xsave_size = sizeof(struct kvm_xsave);
#ifdef KVM_CAP_XSAVE2
        const int xs = ioctl(cpu->vmfd, KVM_CHECK_EXTENSION, KVM_CAP_XSAVE2);
        if (xs > (int)sizeof(struct kvm_xsave)) {
            cpu->xsave_size = (size_t)xs;
            cpu->xsave2 = true;
        }
#endif
        cpu->xsave = calloc(1, cpu->xsave_size);
        if (!cpu->xsave) {
            return refuse(cpu, "the XSAVE buffer"), NULL;
        }
    }
    const int khz = ioctl(cpu->vcpu, KVM_GET_TSC_KHZ, 0);
    if (khz <= 0) {
        return refuse(cpu, "KVM_GET_TSC_KHZ"), NULL;
    }
    cpu->host_khz = (uint32_t)khz;
    if (!cpu->tsc_soft) {
        if (ioctl(cpu->vcpu, KVM_SET_TSC_KHZ, GUEST_KHZ) < 0) {
            return refuse(cpu, "KVM_SET_TSC_KHZ 733333"), NULL;
        }
        struct kvm_device_attr at = {.group = KVM_VCPU_TSC_CTRL, .attr = KVM_VCPU_TSC_OFFSET};
        if (ioctl(cpu->vcpu, KVM_HAS_DEVICE_ATTR, &at) < 0) {
            return refuse(cpu, "no KVM_VCPU_TSC_OFFSET"), NULL;
        }
        set_tsc_offset(cpu);
    }

    build_tables(cpu);
    struct kvm_sregs *s = &cpu->sregs;
    if (ioctl(cpu->vcpu, KVM_GET_SREGS, s) < 0) {
        return refuse(cpu, "KVM_GET_SREGS"), NULL;
    }
    s->cs = seg(SEL_CODE3, 0, true, 3);
    s->ds = s->es = s->ss = s->gs = seg(SEL_DATA3, 0, false, 3);
    s->fs = seg(SEL_FS, fs_base, false, 3);
    s->tr = (struct kvm_segment){.base = LIN_TSS, .limit = 0x67, .selector = SEL_TSS, .type = 0xB, .present = 1};
    s->ldt = (struct kvm_segment){.selector = 0, .unusable = 1, .type = 0x2, .present = 0};
    s->gdt = (struct kvm_dtable){.base = LIN_GDT, .limit = 7 * 8 - 1};
    s->idt = (struct kvm_dtable){.base = LIN_IDT, .limit = 256 * 8 - 1};
    /* PE, MP, ET, NE, WP, PG; AM off: a title at CPL 3 with EFLAGS.AC set
     * would take #AC where the Xbox's ring 0 doesn't */
    s->cr0 = 0x80010033u;
    s->cr3 = SYS_GPA + SYS_PD0;
    s->cr4 = (1u << 9) | (1u << 10) | (1u << 11); /* OSFXSR, OSXMMEXCPT, UMIP */
    if (cpu->tsc_soft) {
        s->cr4 |= 1u << 2; /* TSD: ring-3 RDTSC raises #GP(0). */
    }
    s->efer = 0;
    if (ioctl(cpu->vcpu, KVM_SET_SREGS, s) < 0) {
        return refuse(cpu, "KVM_SET_SREGS (protected mode, paging, UMIP)"), NULL;
    }

    struct sigaction sa = {.sa_handler = kick_handler};
    sigemptyset(&sa.sa_mask);
    sigaction(KICK_SIGNAL, &sa, &g_prev_kick);

    g_cpu = cpu;
    g_prev_hook = nc_vm_prot_hook;
    nc_vm_prot_hook = prot_hook;
    {   /* Set NC_KVM_LAZY_VIEWS=0 to apply host permission increases eagerly. */
        const char *off = getenv("NC_KVM_LAZY_VIEWS");
        nc_vm_views_lazy = !(off && !strcmp(off, "0"));
    }
    nc_log("hakuX-lr-native-kvm", "guest CPU: KVM, CPL 3 with IOPL 3, TSC %u kHz on a %u kHz host (%s)",
           GUEST_KHZ, cpu->host_khz, cpu->tsc_soft ? "software RDTSC traps" : "hardware scaling");
    return cpu;
}

void nc_cpu_destroy(NcCpu *cpu)
{
    if (!cpu) {
        return;
    }
    if (cpu->tsc_soft) {
        nc_log("hakuX-lr-native-kvm", "software TSC: %llu RDTSC traps",
               (unsigned long long)cpu->tsc_traps);
    }
    rsqrt_restore(cpu);
    if (cpu->rsqrt_on) {
        uint64_t guest[2] = {0, 0};
        if (cpu->sys && cpu->sys != MAP_FAILED) {
            memcpy(guest, lin(cpu, LIN_RSQ_HITS), sizeof(guest));
        }
        nc_log("hakuX-lr-native-kvm", "RSQRT: %llu instructions corrected in the guest, %llu through the host",
               (unsigned long long)guest[0], (unsigned long long)cpu->rsqrt_hits);
        nc_log("hakuX-lr-native-kvm", "RCP: %llu instructions corrected in the guest, %llu through the host; "
               "%u register forms past the guest's table left to the host CPU",
               (unsigned long long)guest[1], (unsigned long long)cpu->rcp_hits, cpu->rcp_left_full);
    }
    if (cpu->guest_fault) {
        nc_log("hakuX-lr-native-kvm", "TLB: %llu pages dropped in the guest (%llu lists), the whole TLB %llu times",
               (unsigned long long)cpu->inv_pages, (unsigned long long)cpu->inv_sent,
               (unsigned long long)cpu->flushes);
    }
    free(cpu->rsqrt_sites);
    cpu->rsqrt_sites = NULL;
    cpu->nrsqrt = 0;
    if (g_cpu == cpu) {
        nc_vm_prot_hook = g_prev_hook;
        g_prev_hook = NULL;
        g_cpu = NULL;
        sigaction(KICK_SIGNAL, &g_prev_kick, NULL);
    }
    if (cpu->run) {
        munmap(cpu->run, cpu->run_size);
    }
    if (cpu->vcpu >= 0) {
        close(cpu->vcpu);
    }
    if (cpu->vmfd >= 0) {
        close(cpu->vmfd);
    }
    if (cpu->kvm >= 0) {
        close(cpu->kvm);
    }
    if (cpu->sys) {
        munmap(cpu->sys, SYS_SIZE);
    }
    free(cpu->xsave);
    free(cpu);
}

void nc_cpu_thread_done(void) {}

/* ------------------------------------------------------------ contexts */

static const KvmContext *kctx(const NcCpuContext *c)
{
    return (const KvmContext *)c->blob;
}

static KvmContext *kctx_w(NcCpuContext *c)
{
    return (KvmContext *)c->blob;
}

void nc_context_init(NcCpu *cpu, NcCpuContext *c, uint32_t eip, uint32_t esp)
{
    memset(c, 0, sizeof(*c));
    KvmContext *k = kctx_w(c);
    k->rip = eip;
    k->regs[NC_ESP] = esp;
    k->eflags = 0x202u;
    k->fpu.fcw = 0x027F;            /* a new thread's x87 control word: 53-bit precision, as the
                                     * console's kernel sets its save area (KeInitializeThread) */
    k->fpu.mxcsr = 0x1F80;
}

void nc_context_set_gpr(NcCpuContext *c, int reg, uint32_t v) { kctx_w(c)->regs[reg] = v; }
uint32_t nc_context_gpr(const NcCpuContext *c, int reg) { return (uint32_t)kctx(c)->regs[reg]; }
uint32_t nc_context_eip(const NcCpuContext *c) { return (uint32_t)kctx(c)->rip; }
void nc_context_set_eip(NcCpuContext *c, uint32_t eip) { kctx_w(c)->rip = eip; }

void nc_context_export(const NcCpuContext *c, NcCpuState *s)
{
    const KvmContext *k = kctx(c);
    memset(s, 0, sizeof(*s));
    s->rip = k->rip;
    for (int i = 0; i < 8; i++) {
        s->gregs[i] = (uint32_t)k->regs[i];
    }
    for (int i = 0; i < 32; i++) {
        s->flags[i] = (k->eflags >> i) & 1;
    }
    /* the x87 status word (TOP, C0-C3) after EFLAGS' bits: KVM's states
     * only, as FEX keeps its own there */
    s->flags[40] = (uint8_t)k->fpu.fsw;
    s->flags[41] = (uint8_t)(k->fpu.fsw >> 8);
    for (int i = 0; i < 8; i++) {
        memcpy(s->mm[i], k->fpu.fpr[i], 16);
        memcpy(s->xmm[i], k->fpu.xmm[i], 16);
    }
    s->mxcsr = k->fpu.mxcsr;
    s->fcw = k->fpu.fcw;
    s->ftw = k->fpu.ftwx;
    s->cs_idx = SEL_CODE3;
    s->ds_idx = s->es_idx = s->ss_idx = s->gs_idx = SEL_DATA3;
    s->fs_idx = SEL_FS;
}

void nc_context_import(NcCpuContext *c, const NcCpuState *s)
{
    memset(c, 0, sizeof(*c));
    KvmContext *k = kctx_w(c);
    k->rip = (uint32_t)s->rip;
    for (int i = 0; i < 8; i++) {
        k->regs[i] = (uint32_t)s->gregs[i];
    }
    for (int i = 0; i < 32; i++) {
        k->eflags |= (uint32_t)(s->flags[i] & 1) << i;
    }
    k->fpu.fsw = (uint16_t)(s->flags[40] | s->flags[41] << 8);
    k->eflags |= 2;
    for (int i = 0; i < 8; i++) {
        memcpy(k->fpu.fpr[i], s->mm[i], 16);
        memcpy(k->fpu.xmm[i], s->xmm[i], 16);
    }
    k->fpu.mxcsr = s->mxcsr;
    k->fpu.fcw = s->fcw;
    k->fpu.ftwx = s->ftw;
}

/* ------------------------------------------------------------ the FPU */

/* Use XSAVE for x87, MMX and SSE state. KVM_GET_FPU and KVM_SET_FPU only copy the legacy
 * area. An old XSTATE_BV header can tell KVM to initialize registers instead of loading the
 * next thread's values. This dropped the MMX alpha mask in Burnout 3's XMV decoder. Mark both
 * x87 and SSE state present so the new values load on entry. */
enum { XS_FCW = 0, XS_FSW = 2, XS_FTW = 4, XS_FOP = 6, XS_FIP = 8, XS_FDP = 16, XS_MXCSR = 24,
       XS_ST = 32, XS_XMM = 160, XS_BV = 512 };
#define XFEATURE_X87_SSE 3u

static bool xsave_read(NcCpu *cpu)
{
#ifdef KVM_GET_XSAVE2
    if (cpu->xsave2) {
        return ioctl(cpu->vcpu, KVM_GET_XSAVE2, cpu->xsave) == 0;
    }
#endif
    return ioctl(cpu->vcpu, KVM_GET_XSAVE, cpu->xsave) == 0;
}

static bool fpu_get(NcCpu *cpu, struct kvm_fpu *f)
{
    if (!cpu->xsave) {
        return ioctl(cpu->vcpu, KVM_GET_FPU, f) == 0;
    }
    if (!xsave_read(cpu)) {
        return false;
    }
    /* the legacy part as KVM_GET_XSAVE gives it: a component in its
     * initial state reads as that state */
    const uint8_t *b = (const uint8_t *)cpu->xsave->region;
    memset(f, 0, sizeof(*f));
    memcpy(&f->fcw, b + XS_FCW, 2);
    memcpy(&f->fsw, b + XS_FSW, 2);
    f->ftwx = b[XS_FTW];
    memcpy(&f->last_opcode, b + XS_FOP, 2);
    memcpy(&f->last_ip, b + XS_FIP, 8);
    memcpy(&f->last_dp, b + XS_FDP, 8);
    memcpy(&f->mxcsr, b + XS_MXCSR, 4);
    memcpy(f->fpr, b + XS_ST, sizeof(f->fpr));
    memcpy(f->xmm, b + XS_XMM, sizeof(f->xmm));
    return true;
}

static bool fpu_set(NcCpu *cpu, const struct kvm_fpu *f)
{
    if (!cpu->xsave) {
        return ioctl(cpu->vcpu, KVM_SET_FPU, f) == 0;
    }
    /* the other components (and their header bits) as they are */
    if (!xsave_read(cpu)) {
        return false;
    }
    uint8_t *b = (uint8_t *)cpu->xsave->region;
    memcpy(b + XS_FCW, &f->fcw, 2);
    memcpy(b + XS_FSW, &f->fsw, 2);
    b[XS_FTW] = f->ftwx;
    memcpy(b + XS_FOP, &f->last_opcode, 2);
    memcpy(b + XS_FIP, &f->last_ip, 8);
    memcpy(b + XS_FDP, &f->last_dp, 8);
    memcpy(b + XS_MXCSR, &f->mxcsr, 4);
    memcpy(b + XS_ST, f->fpr, sizeof(f->fpr));
    memcpy(b + XS_XMM, f->xmm, sizeof(f->xmm));
    uint64_t bv;
    memcpy(&bv, b + XS_BV, 8);
    bv |= XFEATURE_X87_SSE;
    memcpy(b + XS_BV, &bv, 8);
    return ioctl(cpu->vcpu, KVM_SET_XSAVE, cpu->xsave) == 0;
}

/* ------------------------------------------------------------ frames */

static void frame_fpu(NcFrame *f)
{
    if (!f->fpu_valid) {
        if (!fpu_get(f->cpu, &f->fpu)) {
            fatal(f->cpu, "reading the FPU");
        }
        f->fpu_valid = true;
    }
}

void nc_frame_save(const NcFrame *cf, NcCpuContext *c)
{
    NcFrame *f = (NcFrame *)cf;
    frame_fpu(f);
    KvmContext *k = kctx_w(c);
    memcpy(k->regs, f->regs, sizeof(k->regs));
    k->rip = f->rip;
    k->eflags = f->eflags;
    k->fpu = f->fpu;
}

void nc_frame_load(NcFrame *f, const NcCpuContext *c)
{
    const KvmContext *k = kctx(c);
    memcpy(f->regs, k->regs, sizeof(f->regs));
    f->rip = k->rip;
    f->eflags = k->eflags;
    f->fpu = k->fpu;
    f->fpu_valid = f->fpu_dirty = true;
}

uint32_t nc_frame_gpr(const NcFrame *f, int reg) { return (uint32_t)f->regs[reg]; }
void nc_frame_set_gpr(NcFrame *f, int reg, uint32_t v) { f->regs[reg] = v; }
uint32_t nc_frame_eip(const NcFrame *f) { return (uint32_t)f->rip; }
void nc_frame_set_eip(NcFrame *f, uint32_t eip) { f->rip = eip; }
bool nc_frame_if(const NcFrame *f) { return f->eflags & EFL_IF; }
void nc_frame_set_if(NcFrame *f, bool on) { f->eflags = on ? f->eflags | EFL_IF : f->eflags & ~EFL_IF; }
void nc_frame_clear_interrupt(NcFrame *f) { __atomic_store_n(&f->cpu->irq, 0, __ATOMIC_RELEASE); }
uint16_t nc_frame_cs(const NcFrame *f) { return SEL_CODE3; }
uint32_t nc_frame_eflags(NcFrame *f) { return f->eflags; }
void nc_frame_set_eflags(NcFrame *f, uint32_t eflags) { f->eflags = eflags | 2; }
uint64_t *nc_frame_regs(NcFrame *f) { return f->regs; }
uint64_t *nc_frame_rip(NcFrame *f) { return &f->rip; }

void nc_frame_bypass_hook(NcFrame *f)
{
    f->cpu->stepping = (uint32_t)f->rip;
}

/* kvm_regs in their order, from and to the frame's x86 order */
static void regs_to_frame(const struct kvm_regs *r, NcFrame *f)
{
    f->regs[NC_EAX] = (uint32_t)r->rax;
    f->regs[NC_ECX] = (uint32_t)r->rcx;
    f->regs[NC_EDX] = (uint32_t)r->rdx;
    f->regs[NC_EBX] = (uint32_t)r->rbx;
    f->regs[NC_ESP] = (uint32_t)r->rsp;
    f->regs[NC_EBP] = (uint32_t)r->rbp;
    f->regs[NC_ESI] = (uint32_t)r->rsi;
    f->regs[NC_EDI] = (uint32_t)r->rdi;
    f->rip = (uint32_t)r->rip;
    f->eflags = (uint32_t)r->rflags;
}

static void frame_to_regs(const NcFrame *f, struct kvm_regs *r)
{
    r->rax = (uint32_t)f->regs[NC_EAX];
    r->rcx = (uint32_t)f->regs[NC_ECX];
    r->rdx = (uint32_t)f->regs[NC_EDX];
    r->rbx = (uint32_t)f->regs[NC_EBX];
    r->rbp = (uint32_t)f->regs[NC_EBP];
    r->rsi = (uint32_t)f->regs[NC_ESI];
    r->rdi = (uint32_t)f->regs[NC_EDI];
}

/* The title's frame at an exit: from its registers, or for a stub exit
 * from the exception frame on the ring-0 stack (vector, error code, EIP,
 * CS, EFLAGS, ESP, SS). */
static void frame_read(NcCpu *cpu, bool stub, uint32_t *vector, uint32_t *err)
{
    struct kvm_regs r;
    if (!regs_get(cpu, &r)) {
        fatal(cpu, "KVM_GET_REGS");
    }
    NcFrame *f = &cpu->frame;
    regs_to_frame(&r, f);
    f->fpu_valid = f->fpu_dirty = false;
    cpu->in_stub = stub;
    if (stub) {
        const uint32_t esp0 = (uint32_t)r.rsp;
        const uint8_t *k = lin(cpu, esp0);
        *vector = nc_rd32(k);
        *err = nc_rd32(k + 4);
        f->rip = nc_rd32(k + 8);
        f->eflags = nc_rd32(k + 16);
        f->regs[NC_ESP] = nc_rd32(k + 20);
        cpu->stub_esp = esp0;
    }
    cpu->last_eip = (uint32_t)f->rip;
}

/* The frame back as the title's state: a stub's IRET takes EIP, EFLAGS
 * and ESP from the ring-0 stack. IOPL stays 3. */
static void frame_write(NcCpu *cpu)
{
    NcFrame *f = &cpu->frame;
    struct kvm_regs r;
    if (!regs_get(cpu, &r)) {
        fatal(cpu, "KVM_GET_REGS");
    }
    frame_to_regs(f, &r);
    /* TF only for a hooked instruction run once: its #DB puts the hook back */
    const uint32_t eflags = ((f->eflags | EFL_IOPL | 2) & ~EFL_TF) | (cpu->stepping ? EFL_TF : 0);
    if (cpu->in_stub) {
        uint8_t *k = lin(cpu, cpu->stub_esp);
        nc_wr32(k + 8, (uint32_t)f->rip);
        nc_wr32(k + 12, SEL_CODE3);
        nc_wr32(k + 16, eflags);
        nc_wr32(k + 20, (uint32_t)f->regs[NC_ESP]);
        nc_wr32(k + 24, SEL_DATA3);
        r.rsp = cpu->stub_esp;
    } else {
        r.rip = (uint32_t)f->rip;
        r.rsp = (uint32_t)f->regs[NC_ESP];
        r.rflags = eflags;
    }
    if (!regs_set(cpu, &r)) {
        fatal(cpu, "KVM_SET_REGS");
    }
    if (f->fpu_dirty && !fpu_set(cpu, &f->fpu)) {
        fatal(cpu, "setting the FPU");
    }
    f->fpu_dirty = false;
}

/* ------------------------------------------------------------ guest code */

/* Guest bytes at a linear address, through the host's view (0 past RAM). */
static bool guest_read(NcCpu *cpu, uint32_t va, void *out, unsigned n)
{
    uint8_t *o = out;
    for (unsigned i = 0; i < n; i++) {
        const uint32_t pa = nc_vm_phys(cpu->vm, va + i);
        if (pa == UINT32_MAX || pa >= cpu->vm->ram_size) {
            return false;
        }
        o[i] = cpu->vm->phys[pa];
    }
    return true;
}

/* A store the backend makes for the guest: through the host's view, after
 * the write barrier (nc_vm_will_write: it may wait for the GPU, or bring a
 * newer image in first). */
static bool guest_write(NcCpu *cpu, uint32_t va, const void *in, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        const uint32_t pa = nc_vm_phys(cpu->vm, va + i);
        if (pa == UINT32_MAX || pa >= cpu->vm->ram_size) {
            return false;
        }
    }
    nc_vm_will_write(va, n);
    const uint8_t *s = in;
    for (unsigned i = 0; i < n; i++) {
        cpu->vm->phys[nc_vm_phys(cpu->vm, va + i)] = s[i];
    }
    return true;
}

/* A 32-bit ModRM operand: its length past the ModRM byte and, for memory,
 * its address (segment override applied: FS's base, others flat). */
typedef struct Insn {
    unsigned len;     /* the whole instruction */
    uint8_t op[3];    /* opcode bytes after the prefixes */
    unsigned prefixes;
    bool op16, addr16, fs;
    uint8_t modrm;
    bool mem;
    uint32_t ea;
} Insn;

static bool decode_modrm(NcCpu *cpu, uint32_t at, Insn *in)
{
    uint8_t b[6];
    if (!guest_read(cpu, at, b, 1)) {
        return false;
    }
    in->modrm = b[0];
    const unsigned mod = b[0] >> 6, rm = b[0] & 7;
    unsigned n = 1;
    in->mem = mod != 3;
    if (!in->mem) {
        in->len += n;
        return true;
    }
    if (in->addr16) {
        return false; /* 16-bit addressing: no title's system op uses it */
    }
    const NcFrame *f = &cpu->frame;
    uint32_t ea = 0;
    if (rm == 4) {
        if (!guest_read(cpu, at + n, b + 1, 1)) {
            return false;
        }
        const uint8_t sib = b[1];
        n++;
        const unsigned scale = sib >> 6, index = (sib >> 3) & 7, base = sib & 7;
        if (index != 4) {
            ea += nc_frame_gpr(f, (int)index) << scale;
        }
        if (base == 5 && mod == 0) {
            uint32_t d;
            if (!guest_read(cpu, at + n, &d, 4)) {
                return false;
            }
            ea += d;
            n += 4;
        } else {
            ea += nc_frame_gpr(f, (int)base);
        }
    } else if (rm == 5 && mod == 0) {
        uint32_t d;
        if (!guest_read(cpu, at + n, &d, 4)) {
            return false;
        }
        ea = d;
        n += 4;
    } else {
        ea = nc_frame_gpr(f, (int)rm);
    }
    if (mod == 1) {
        int8_t d;
        if (!guest_read(cpu, at + n, &d, 1)) {
            return false;
        }
        ea += (uint32_t)(int32_t)d;
        n += 1;
    } else if (mod == 2) {
        uint32_t d;
        if (!guest_read(cpu, at + n, &d, 4)) {
            return false;
        }
        ea += d;
        n += 4;
    }
    in->ea = ea + (in->fs ? cpu->fs_base : 0);
    in->len += n;
    return true;
}

/* The system instruction at eip that faulted (#GP, or UMIP's), classified
 * as FEX's backend reports it. SGDT, SIDT and SMSW are answered here, as
 * FEX answers them (NC_SYSOP_NONE: done, EIP past it). */
static enum NcSysOp classify(NcCpu *cpu, uint32_t eip, Insn *in)
{
    memset(in, 0, sizeof(*in));
    uint8_t b;
    for (;;) {
        if (!guest_read(cpu, eip + in->len, &b, 1) || in->len > 14) {
            return NC_SYSOP_OTHER;
        }
        if (b == 0x66) {
            in->op16 = true;
        } else if (b == 0x67) {
            in->addr16 = true;
        } else if (b == 0x64) {
            in->fs = true;
        } else if (b != 0xF0 && b != 0xF2 && b != 0xF3 && b != 0x2E && b != 0x36 && b != 0x3E && b != 0x26 &&
                   b != 0x65) {
            break;
        }
        in->len++;
    }
    in->prefixes = in->len;
    in->op[0] = b;
    in->len++;
    if (b == 0xF4) {
        return NC_SYSOP_HLT;
    }
    if (b == 0xCD) {
        in->len++;
        return NC_SYSOP_INT;
    }
    if (b != 0x0F || !guest_read(cpu, eip + in->len, &in->op[1], 1)) {
        return NC_SYSOP_OTHER;
    }
    in->len++;
    const uint8_t o = in->op[1];
    switch (o) {
    case 0x06: return NC_SYSOP_CLTS;
    case 0x08: return NC_SYSOP_INVD;
    case 0x09: return NC_SYSOP_WBINVD;
    case 0x30: return NC_SYSOP_WRMSR;
    case 0x31: { /* RDTSC trapped by CR4.TSD on hosts without TSC scaling. */
        if (!cpu->tsc_soft || in->len > 15) {
            return NC_SYSOP_OTHER;
        }
        const uint64_t ticks = nc_cpu_guest_cycles(cpu); /* still in host ticks */
        const uint64_t tsc = (uint64_t)(((unsigned __int128)ticks * GUEST_KHZ) / cpu->host_khz);
        nc_frame_set_gpr(&cpu->frame, NC_EAX, (uint32_t)tsc);
        nc_frame_set_gpr(&cpu->frame, NC_EDX, (uint32_t)(tsc >> 32));
        cpu->tsc_traps++;
        return NC_SYSOP_NONE; /* stub_exit advances EIP, preserves flags. */
    }
    case 0x32: return NC_SYSOP_RDMSR;
    case 0x33: return NC_SYSOP_RDPMC;
    case 0x20: case 0x22:
        return decode_modrm(cpu, eip + in->len, in) ? NC_SYSOP_MOVCR : NC_SYSOP_OTHER;
    case 0x21: case 0x23:
        return decode_modrm(cpu, eip + in->len, in) ? NC_SYSOP_MOVDR : NC_SYSOP_OTHER;
    case 0x00:
    case 0x01: {
        if (!decode_modrm(cpu, eip + in->len, in)) {
            return NC_SYSOP_OTHER;
        }
        const unsigned reg = (in->modrm >> 3) & 7;
        if (o == 0x00) {
            return reg == 2 ? NC_SYSOP_LLDT : reg == 3 ? NC_SYSOP_LTR : NC_SYSOP_OTHER;
        }
        switch (reg) {
        case 0: /* SGDT: limit 0, base 0xFFFE0000 (FEX's, as Linux reports) */
        case 1: { /* SIDT: the kernel's table */
            if (!in->mem) {
                return NC_SYSOP_OTHER;
            }
            uint8_t v[6];
            const uint16_t limit = reg ? cpu->cfg.idt_limit : 0;
            const uint32_t base = reg ? cpu->cfg.idt_base : 0xFFFE0000u;
            memcpy(v, &limit, 2);
            memcpy(v + 2, &base, 4);
            return guest_write(cpu, in->ea, v, 6) ? NC_SYSOP_NONE : NC_SYSOP_OTHER;
        }
        case 4: { /* SMSW: FEX's CR0 */
            const uint32_t cr0 = 0x80050033u;
            if (in->mem) {
                const uint16_t w = (uint16_t)cr0;
                return guest_write(cpu, in->ea, &w, 2) ? NC_SYSOP_NONE : NC_SYSOP_OTHER;
            }
            const int r = in->modrm & 7;
            const uint32_t old = nc_frame_gpr(&cpu->frame, r);
            nc_frame_set_gpr(&cpu->frame, r, in->op16 ? (old & 0xFFFF0000u) | (cr0 & 0xFFFFu) : cr0);
            return NC_SYSOP_NONE;
        }
        case 2: return NC_SYSOP_LGDT;
        case 3: return NC_SYSOP_LIDT;
        case 6: return NC_SYSOP_LMSW;
        case 7: return NC_SYSOP_INVLPG;
        default: return NC_SYSOP_OTHER;
        }
    }
    default:
        return NC_SYSOP_OTHER;
    }
}

static int hook_at(NcCpu *cpu, uint32_t eip)
{
    for (unsigned i = 0; i < cpu->nhooks; i++) {
        if (cpu->hooks[i].eip == eip) {
            return (int)i;
        }
    }
    return -1;
}

static void hooks_patch(NcCpu *cpu, uint32_t va, uint32_t len);

/* The hooked addresses again (cfg.hook_list): the old ones' bytes back,
 * the new ones patched. Hooks come from the HLE layer, which starts after
 * the CPU is made. */
static void hooks_refresh(NcCpu *cpu)
{
    for (unsigned i = 0; i < cpu->nhooks; i++) {
        uint8_t b;
        if (guest_read(cpu, cpu->hooks[i].eip, &b, 1) && b == 0xCC) {
            guest_write(cpu, cpu->hooks[i].eip, &cpu->hooks[i].orig, 1);
        }
    }
    cpu->nhooks = 0;
    if (cpu->cfg.hook_list) {
        uint32_t eips[MAX_HOOKS];
        const unsigned n = cpu->cfg.hook_list(cpu->cfg.opaque, eips, MAX_HOOKS);
        for (unsigned i = 0; i < n && i < MAX_HOOKS; i++) {
            cpu->hooks[cpu->nhooks++] = (Hook){.eip = eips[i]};
        }
    }
    hooks_patch(cpu, 0, 0xFFFFFFFFu);
}

static void hooks_patch(NcCpu *cpu, uint32_t va, uint32_t len)
{
    for (unsigned i = 0; i < cpu->nhooks; i++) {
        Hook *h = &cpu->hooks[i];
        if (h->eip - va >= len || h->eip == cpu->stepping) {
            continue;
        }
        uint8_t b;
        if (guest_read(cpu, h->eip, &b, 1) && b != 0xCC) {
            const uint8_t cc = 0xCC;
            h->orig = b;
            guest_write(cpu, h->eip, &cc, 1);
        }
    }
}

/* ------------------------------------------------------------ RSQRT prototype */

/* A register form's routine at linear address at (kvm_rsqrt_guest.h's
 * handler calls it with EAX, ECX free, EBX the family's lane routine and
 * EDX its table): the source through the ring-0 stack, each lane through
 * the lane routine, the destination written back; the scalar form keeps
 * the destination's upper lanes. */
static void rsqrt_emit(NcCpu *cpu, uint32_t at, bool scalar, unsigned dst, unsigned src)
{
    uint8_t *b = lin(cpu, at);
    unsigned n = 0;
    const uint8_t d = (uint8_t)(dst << 3), r = (uint8_t)(src << 3);
#define EMIT(...) do { const uint8_t e_[] = {__VA_ARGS__}; memcpy(b + n, e_, sizeof(e_)); n += sizeof(e_); } while (0)
    if (scalar) {
        EMIT(0x83, 0xEC, 0x20);                         /* sub esp, 32 */
        EMIT(0x0F, 0x11, 0x04 | r, 0x24);               /* movups [esp], src */
        EMIT(0x0F, 0x11, 0x44 | d, 0x24, 0x10);         /* movups [esp+16], dst */
        EMIT(0x8B, 0x44, 0x24, 0x00);                   /* mov eax, [esp] */
        EMIT(0xFF, 0xD3);                               /* call ebx */
        EMIT(0x89, 0x44, 0x24, 0x10);                   /* mov [esp+16], eax */
        EMIT(0x0F, 0x10, 0x44 | d, 0x24, 0x10);         /* movups dst, [esp+16] */
        EMIT(0x83, 0xC4, 0x20);                         /* add esp, 32 */
    } else {
        EMIT(0x83, 0xEC, 0x10);                         /* sub esp, 16 */
        EMIT(0x0F, 0x11, 0x04 | r, 0x24);               /* movups [esp], src */
        for (uint8_t k = 0; k < 16; k += 4) {
            EMIT(0x8B, 0x44, 0x24, k);                  /* mov eax, [esp+k] */
            EMIT(0xFF, 0xD3);                           /* call ebx */
            EMIT(0x89, 0x44, 0x24, k);                  /* mov [esp+k], eax */
        }
        EMIT(0x0F, 0x10, 0x44 | d, 0x24, 0x00);         /* movups dst, [esp] */
        EMIT(0x83, 0xC4, 0x10);                         /* add esp, 16 */
    }
    EMIT(0xC3);                                         /* ret */
#undef EMIT
}

/* A memory form's routine (EDI the source, EBX the lane routine, EDX its
 * table): each lane read where the title's instruction reads it, with 16
 * bytes on the stack at every load, which rsqrt_mem_fault relies on. */
static void rsqrt_emit_mem(NcCpu *cpu, uint32_t at, bool scalar, unsigned dst)
{
    uint8_t *b = lin(cpu, at);
    unsigned n = 0;
    const uint8_t d = (uint8_t)(dst << 3);
#define EMIT(...) do { const uint8_t e_[] = {__VA_ARGS__}; memcpy(b + n, e_, sizeof(e_)); n += sizeof(e_); } while (0)
    EMIT(0x83, 0xEC, 0x10);                             /* sub esp, 16 */
    if (scalar) {
        EMIT(0x0F, 0x11, 0x04 | d, 0x24);               /* movups [esp], dst */
    }
    for (uint8_t k = 0; k < (scalar ? 4 : 16); k += 4) {
        EMIT(0x8B, 0x47, k);                            /* mov eax, [edi+k] */
        EMIT(0xFF, 0xD3);                               /* call ebx */
        EMIT(0x89, 0x44, 0x24, k);                      /* mov [esp+k], eax */
    }
    EMIT(0x0F, 0x10, 0x04 | d, 0x24);                   /* movups dst, [esp] */
    EMIT(0x83, 0xC4, 0x10);                             /* add esp, 16 */
    EMIT(0xC3);                                         /* ret */
#undef EMIT
}

/* A memory form the guest's handler takes: no prefix but F3, so a 32-bit
 * address in the title's flat segments. Its displacement, and the modes
 * rsqrt_guest_mem reads. */
static bool rsqrt_mem_operand(const RsqrtSite *s, uint32_t *disp, uint32_t *modes)
{
    const uint8_t *p = s->bytes + (s->bytes[0] == 0xF3);
    unsigned n = 3;
    if (!s->mem || p[0] != 0x0F || (p[1] != 0x52 && p[1] != 0x53)) {
        return false;
    }
    const unsigned mod = p[2] >> 6;
    unsigned base = p[2] & 7, index = 8, scale = 0;
    if (base == 4) {
        scale = p[n] >> 6;
        index = (p[n] >> 3) & 7;
        index = index == 4 ? 8 : index;
        base = p[n++] & 7;
    }
    *disp = 0;
    if (mod == 1) {
        *disp = (uint32_t)(int8_t)p[n++];
    } else if (mod == 2 || base == 5) {
        base = mod ? base : 8;
        *disp = nc_rd32(p + n);
        n += 4;
    }
    *modes = base | index << 4 | scale << 8 | (uint32_t)s->dst << 10 | (uint32_t)s->scalar << 13 |
             (uint32_t)s->len << 14 | (uint32_t)s->rcp << 18;
    return p + n == s->bytes + s->len;
}

/* An armed register form: one for the guest's table. */
static bool reg_form(const RsqrtSite *s)
{
    return s->armed && !s->mem;
}

/* The guest's table of armed sites, ascending as the handler's search
 * needs, rewritten once a site was armed or disarmed and before the guest
 * runs again. Register forms come first: RSQRT's the table has no room for
 * keep the exit, RCP's are armed into the room those leave, so every armed
 * one is in the table. Memory forms take what is left, an entry and a stub
 * each, and keep the exit without. */
static void rsqrt_guest_sync(NcCpu *cpu)
{
    if (!cpu->rsqrt_inguest || !cpu->rsqrt_guest_stale) {
        return;
    }
    cpu->rsqrt_guest_stale = false;
    uint32_t n = 0, stubs = 0, room = RSQ_GUEST_MAX - cpu->reg_armed[1];
    const uint32_t reg = cpu->reg_armed[1] + (cpu->reg_armed[0] < room ? cpu->reg_armed[0] : room);
    /* an entry is 8 bytes, a stub 16 */
    uint32_t mem_room = (RSQ_GUEST_MAX - reg) / 3;
    for (unsigned i = 0; i < cpu->nrsqrt; i++) {
        const RsqrtSite *s = &cpu->rsqrt_sites[i];
        uint32_t routine, disp, modes;
        if (!s->armed) {
            continue;
        }
        if (s->mem) {
            if (!mem_room || !rsqrt_mem_operand(s, &disp, &modes)) {
                continue;
            }
            mem_room--;
            routine = LIN_END - RSQ_STUB * ++stubs;
            uint8_t *b = lin(cpu, routine);
            b[0] = 0xB8; /* mov eax, disp */
            nc_wr32(b + 1, disp);
            b[5] = 0xB9; /* mov ecx, modes */
            nc_wr32(b + 6, modes);
            b[10] = 0xE9; /* jmp rsqrt_guest_mem */
            nc_wr32(b + 11, LIN_RSQ_MEM - (routine + 15));
        } else {
            if (!s->rcp) {
                if (!room) {
                    continue;
                }
                room--;
            }
            routine = rsqrt_rtn(s->scalar, s->dst, s->src);
        }
        uint8_t *e = lin(cpu, LIN_RSQ_SITES + 4 + 8 * n);
        nc_wr32(e, s->eip);
        nc_wr32(e + 4, routine | (uint32_t)s->len << 16 | (uint32_t)s->rcp << 24);
        n++;
    }
    nc_wr32(lin(cpu, LIN_RSQ_SITES), n);
}

/* The site's patch at its physical address, whatever maps it now: the
 * INT3 back to the original byte while that page still holds the INT3 and
 * the rest of the instruction (within the page). An unmap removes the
 * mapping before the invalidation reaches us, so the virtual address no
 * longer leads there; a page reused for anything else is left alone. */
static void rsqrt_unpatch_phys(NcCpu *cpu, const RsqrtSite *s)
{
    if (s->pa >= cpu->vm->ram_size || !s->len) {
        return;
    }
    uint32_t n = s->len;
    if (n > NC_PAGE - s->pa % NC_PAGE) {
        n = NC_PAGE - s->pa % NC_PAGE;      /* the next page isn't this one's neighbour */
    }
    if (n > cpu->vm->ram_size - s->pa) {
        n = cpu->vm->ram_size - s->pa;
    }
    uint8_t *p = cpu->vm->phys + s->pa;
    if (p[0] == 0xCC && !memcmp(p + 1, s->bytes + 1, n - 1u)) {
        p[0] = s->bytes[0];
    }
}

/* An armed site whose page has moved: the contiguous allocator relocates
 * mapped pages, copying them (mm: "pages relocated"), and our INT3 moves
 * with the code. The site follows its page when the new page still holds
 * the INT3 and the rest of the instruction, and the old page's copy loses
 * its INT3; anything else at that address is a replacement mapping's, left
 * alone. */
static void rsqrt_follow(NcCpu *cpu, RsqrtSite *s)
{
    const uint32_t pa = nc_vm_phys(cpu->vm, s->eip);
    if (!s->armed || pa == s->pa || pa == UINT32_MAX) {
        return;
    }
    uint8_t cur[15];
    if (guest_read(cpu, s->eip, cur, s->len) && cur[0] == 0xCC && !memcmp(cur + 1, s->bytes + 1, s->len - 1u)) {
        rsqrt_unpatch_phys(cpu, s);
        s->pa = pa;
    }
}

/* Disarm a site, its INT3 removed: through the mapping when it still leads
 * to the site's page, else at the page itself (unmapped, or another page
 * mapped there now). A 0xCC on the site's own page is taken for ours, also
 * once the bytes after it have changed: code rewritten in place with an
 * INT3 of its own at a site's address can't be told from ours, and the
 * guest's handler, which knows a site by its address alone, takes it too. */
static void rsqrt_disarm(NcCpu *cpu, RsqrtSite *s)
{
    uint8_t b;
    if (s->armed) {
        if (nc_vm_phys(cpu->vm, s->eip) == s->pa && guest_read(cpu, s->eip, &b, 1) && b == 0xCC) {
            guest_write(cpu, s->eip, s->bytes, 1);
        } else if (nc_vm_phys(cpu->vm, s->eip) != s->pa) {
            rsqrt_unpatch_phys(cpu, s);
        }
        cpu->reg_armed[s->rcp] -= reg_form(s);
        s->armed = false;
        cpu->rsqrt_guest_stale = true;
    }
}

/* An RCP register form left to the host CPU for want of room in the
 * guest's table, counted once. */
static void rcp_left(NcCpu *cpu, RsqrtSite *s)
{
    if (s->left) {
        return;
    }
    s->left = true;
    if (!cpu->rcp_left_full++) {
        nc_log("hakuX-lr-native-kvm", "RCP: the guest's table is full (%u sites), further register forms are "
               "left to the host CPU", RSQ_GUEST_MAX);
    }
}

/* RSQRT register forms come first in the guest's table: the last armed
 * RCP site gives its place up. */
static void rcp_evict(NcCpu *cpu)
{
    for (unsigned i = cpu->nrsqrt; i-- > 0;) {
        RsqrtSite *s = &cpu->rsqrt_sites[i];
        if (s->rcp && reg_form(s)) {
            rsqrt_disarm(cpu, s);
            rcp_left(cpu, s);
            return;
        }
    }
}

static bool rsqrt_decode_site(NcCpu *cpu, RsqrtSite *s, uint8_t bytes[15], NcRsqrtInsn *in)
{
    rsqrt_follow(cpu, s);
    unsigned n = 0;
    while (n < 15 && guest_read(cpu, s->eip + n, bytes + n, 1)) {
        n++;
    }
    if (s->armed && n && bytes[0] == 0xCC && nc_vm_phys(cpu->vm, s->eip) == s->pa) {
        bytes[0] = s->bytes[0];
    }
    uint32_t regs[8];
    for (unsigned i = 0; i < 8; i++) {
        regs[i] = nc_frame_gpr(&cpu->frame, (int)i);
    }
    return nc_rsqrt_decode(bytes, n, regs, cpu->fs_base, in);
}

static void rsqrt_restore(NcCpu *cpu)
{
    for (unsigned i = 0; i < cpu->nrsqrt; i++) {
        RsqrtSite *s = &cpu->rsqrt_sites[i];
        rsqrt_follow(cpu, s);
        rsqrt_disarm(cpu, s);
    }
    rsqrt_guest_sync(cpu);
}

static void rsqrt_patch(NcCpu *cpu, uint32_t va, uint32_t len)
{
    if (!cpu->rsqrt_on) {
        return;
    }
    /* the sites whose 15 bytes at most reach into [va, va+len) */
    for (unsigned i = rsqrt_from(cpu, va > 14 ? va - 14 : 0);
         i < cpu->nrsqrt && cpu->rsqrt_sites[i].eip < (uint64_t)va + len; i++) {
        RsqrtSite *s = &cpu->rsqrt_sites[i];
        if (hook_at(cpu, s->eip) >= 0) {
            continue;
        }
        uint8_t bytes[15];
        NcRsqrtInsn in;
        if (!rsqrt_decode_site(cpu, s, bytes, &in)) {
            /* A replaced instruction may still hold our first byte, and an
             * unmapped page does at its physical address. */
            rsqrt_disarm(cpu, s);
            continue; /* not loaded yet, or not a supported RSQRT instruction */
        }
        /* RCP register forms: only into the guest's table's free room */
        const bool full = cpu->rsqrt_inguest &&
                          cpu->reg_armed[0] + cpu->reg_armed[1] - reg_form(s) >= RSQ_GUEST_MAX;
        if (in.rcp && !in.mem && full) {
            rsqrt_disarm(cpu, s);
            rcp_left(cpu, s);
            continue;
        }
        bool overlap = false;
        for (unsigned j = rsqrt_from(cpu, s->eip > 14 ? s->eip - 14 : 0);
             j < cpu->nrsqrt && cpu->rsqrt_sites[j].eip < s->eip + in.len; j++) {
            const RsqrtSite *other = &cpu->rsqrt_sites[j];
            overlap |= j != i && other->armed && s->eip < other->eip + other->len &&
                       other->eip < s->eip + in.len;
        }
        if (overlap) {
            continue;
        }
        cpu->reg_armed[s->rcp] -= reg_form(s);
        s->len = in.len;
        memcpy(s->bytes, bytes, in.len);
        s->dst = (uint8_t)in.dst;
        s->src = (uint8_t)in.src;
        s->scalar = in.scalar;
        s->mem = in.mem;
        s->rcp = in.rcp;
        s->pa = nc_vm_phys(cpu->vm, s->eip);
        const uint8_t cc = 0xCC;
        s->armed = guest_write(cpu, s->eip, &cc, 1);
        cpu->reg_armed[s->rcp] += reg_form(s);
        cpu->rsqrt_guest_stale = true;
        if (cpu->rsqrt_inguest && cpu->reg_armed[1] && cpu->reg_armed[0] + cpu->reg_armed[1] > RSQ_GUEST_MAX) {
            rcp_evict(cpu);
        }
    }
    rsqrt_guest_sync(cpu);
}

static bool rsqrt_trap_site(NcCpu *cpu, uint32_t at)
{
    for (unsigned i = rsqrt_from(cpu, at); i < cpu->nrsqrt && cpu->rsqrt_sites[i].eip == at; i++) {
        RsqrtSite *s = &cpu->rsqrt_sites[i];
        if (!s->armed) {
            continue;
        }
        rsqrt_follow(cpu, s);
        if (nc_vm_phys(cpu->vm, at) != s->pa) {
            rsqrt_disarm(cpu, s);
            return false; /* a replacement mapping's own INT3 */
        }
        NcFrame *f = &cpu->frame;
        f->rip = at;
        uint8_t bytes[15];
        NcRsqrtInsn in;
        if (!rsqrt_decode_site(cpu, s, bytes, &in) || in.len != s->len ||
            memcmp(bytes, s->bytes, s->len)) {
            /* Changed code: let it execute from its original first byte. */
            guest_write(cpu, at, s->bytes, 1);
            cpu->reg_armed[s->rcp] -= reg_form(s);
            s->armed = false;
            cpu->rsqrt_guest_stale = true;
            return true;
        }
        uint32_t input[4];
        const unsigned count = in.scalar ? 1 : 4;
        if (in.mem) {
            if ((!in.scalar && (in.address & 15)) || (uint64_t)in.address + count * 4 > (1ull << 32)) {
                /* #GP, as the instruction's own */
                if (!sysop(cpu, NC_SYSOP_OTHER, 0)) {
                    nc_log("hakuX-lr-native-kvm", "RSQRT source at %08x, eip %08x: nobody took its #GP",
                           in.address, at);
                    abort();
                }
                return true;
            }
            /* a device's registers: a read each lane */
            unsigned device = 0;
            for (unsigned j = 0; j < count; j++) {
                const uint32_t va = in.address + 4 * j;
                if (!(cpu->vm->pte[va / NC_PAGE] & NC_PTE_VALID) && cpu->cfg.mmio_window && cpu->cfg.mmio &&
                    cpu->cfg.mmio_window(va & ~(NC_PAGE - 1)) && cpu->cfg.mmio_window((va + 3) & ~(NC_PAGE - 1))) {
                    device++;
                }
            }
            for (unsigned j = 0; device == count && j < count; j++) {
                uint64_t v = 0;
                if (!cpu->cfg.mmio(in.address + 4 * j, 4, false, &v)) {
                    v = UINT64_MAX;
                }
                input[j] = (uint32_t)v;
            }
            if (device != count) {
                nc_vm_will_read(in.address, count * 4);
            }
            for (unsigned j = 0; device != count && j < count * 4; j++) {
                const uint32_t va = in.address + j;
                if (!(cpu->vm->vprot[va / NC_PAGE] & PROT_READ) ||
                    nc_vm_phys(cpu->vm, va) >= cpu->vm->ram_size) {
                    if (cpu->cfg.mmio_window && cpu->cfg.mmio_window(va & ~(NC_PAGE - 1))) {
                        fatal(cpu, "an RSQRT source partly in a device's registers");
                    }
                    const char *why = NULL;
                    const int fault = cpu->cfg.fault(cpu->cfg.opaque, f, va, false, &why);
                    if (fault != 1 && fault != 2) {
                        nc_log("hakuX-lr-native-kvm", "RSQRT source at %08x, eip %08x: %s", va, at,
                               why ? why : "not readable guest RAM");
                        abort();
                    }
                    return true; /* retry the instruction, or the fault handler's new frame */
                }
            }
            if (device != count && !guest_read(cpu, in.address, input, count * 4)) {
                fatal(cpu, "reading an RSQRT source");
            }
        }
        frame_fpu(f);
        if (!in.mem) {
            memcpy(input, f->fpu.xmm[in.src], count * 4);
        }
        for (unsigned j = 0; j < count; j++) {
            const uint32_t result = in.rcp ? nc_rcp_intel(input[j]) : nc_rsqrt_intel(input[j]);
            memcpy(f->fpu.xmm[in.dst] + 4 * j, &result, 4);
        }
        /* RSQRT and RCP raise no numeric exceptions. Scalar upper lanes,
         * MXCSR, x87/MMX state, GPRs and EFLAGS remain the guest's. */
        f->fpu_dirty = true;
        f->rip = at + in.len;
        if (in.rcp) {
            cpu->rcp_hits++;
        } else {
            cpu->rsqrt_hits++;
        }
        return true;
    }
    return false;
}

/* A page fault in ring 0: a memory form's source, read by its routine
 * in the guest. The title's state at the site is put back from the
 * routine's stack, and the stub's frame is the trap's again, so the fault
 * is handled as the title's instruction's and that runs again. */
static void rsqrt_mem_fault(NcCpu *cpu)
{
    NcFrame *f = &cpu->frame;
    /* vector, error, EIP, CS, EFLAGS; 16 bytes of lanes, the return to
     * rsqrt_guest_mem; its zero, EDI, ESI, EBP, ESP, EBX, EDX, ECX, EAX;
     * the trap's EIP, CS, EFLAGS, ESP, SS */
    const uint8_t *k = lin(cpu, cpu->stub_esp);
    if (!cpu->rsqrt_inguest || f->rip < LIN_RSQ_MRTN || f->rip >= LIN_RSQ_MEM || cpu->stub_esp + 96 != LIN_STACK) {
        fatal(cpu, "a page fault in ring 0");
    }
    static const uint8_t reg[] = {NC_EDI, NC_ESI, NC_EBP, NC_ESP, NC_EBX, NC_EDX, NC_ECX, NC_EAX};
    for (unsigned i = 0; i < 8; i++) {
        f->regs[reg[i]] = nc_rd32(k + 44 + 4 * i);
    }
    /* the handler has moved the trap's EIP past the instruction, and counted it */
    const uint32_t next = nc_rd32(k + 76);
    const RsqrtSite *s = NULL;
    for (unsigned i = rsqrt_from(cpu, next > 15 ? next - 15 : 0); i < cpu->nrsqrt && cpu->rsqrt_sites[i].eip < next; i++) {
        const RsqrtSite *t = &cpu->rsqrt_sites[i];
        if (t->armed && t->mem && t->eip + t->len == next) {
            s = t;
        }
    }
    if (!s) {
        fatal(cpu, "a page fault in ring 0, at no memory form");
    }
    f->rip = s->eip;
    f->eflags = nc_rd32(k + 84);
    f->regs[NC_ESP] = nc_rd32(k + 88);
    cpu->stub_esp = LIN_STACK - 28;
    cpu->last_eip = s->eip;
    uint8_t *hits = lin(cpu, LIN_RSQ_HITS + 8 * s->rcp);
    uint64_t n;
    memcpy(&n, hits, 8);
    n--;
    memcpy(hits, &n, 8);
}

/* An INT3 at a site: the instruction corrected here. false: not ours. */
static bool rsqrt_trap(NcCpu *cpu, uint32_t at)
{
    const bool ours = rsqrt_trap_site(cpu, at);
    rsqrt_guest_sync(cpu);
    return ours;
}

/* ------------------------------------------------------------ running */

static bool sysop(NcCpu *cpu, enum NcSysOp op, unsigned size)
{
    return cpu->cfg.sysop(cpu->cfg.opaque, &cpu->frame, op, size);
}

/* Device register pages whose reads are plain memory (nc_mmio_direct): each a
 * read-only memslot over the device's own page, so a read runs in the guest
 * and only a write exits (KVM_EXIT_MMIO, as before). A page's quiet register
 * is a coalesced zone: KVM notes its writes in a ring and goes back to the
 * guest without returning here, and the ring is emptied unread
 * (quiet_drain). Without the capabilities, where a slot is refused, or with
 * NC_KVM_DIRECT=0 (for an A/B check), the page stays a window whose every
 * access exits. */
#define DIRECT_SLOT 2
#define DIRECT_MAX  NC_MMIO_DIRECT_MAX

static void direct_pages(NcCpu *cpu)
{
    if (!cpu->cfg.mmio_direct || ioctl(cpu->kvm, KVM_CHECK_EXTENSION, KVM_CAP_READONLY_MEM) <= 0) {
        return;
    }
    const char *off = getenv("NC_KVM_DIRECT");
    if (off && !strcmp(off, "0")) {
        return;
    }
    NcMmioDirect d[DIRECT_MAX];
    const unsigned n = cpu->cfg.mmio_direct(d, DIRECT_MAX);
    const int ring = ioctl(cpu->kvm, KVM_CHECK_EXTENSION, KVM_CAP_COALESCED_MMIO);
    for (unsigned i = 0; i < n; i++) {
        if ((d[i].addr & (NC_PAGE - 1)) || ((uintptr_t)d[i].host & (NC_PAGE - 1))) {
            continue;
        }
        struct kvm_userspace_memory_region slot = {.slot = DIRECT_SLOT + i, .flags = KVM_MEM_READONLY,
                                                   .guest_phys_addr = d[i].addr, .memory_size = NC_PAGE,
                                                   .userspace_addr = (uint64_t)(uintptr_t)d[i].host};
        if (ioctl(cpu->vmfd, KVM_SET_USER_MEMORY_REGION, &slot) < 0) {
            nc_log("hakuX-lr-native-kvm", "device page %08x stays a window: %s", d[i].addr, strerror(errno));
            continue;
        }
        bool quiet = false;
        if (d[i].quiet && ring > 0 && (size_t)(ring + 1) * NC_PAGE <= cpu->run_size) {
            struct kvm_coalesced_mmio_zone zone = {.addr = d[i].quiet, .size = 4};
            quiet = ioctl(cpu->vmfd, KVM_REGISTER_COALESCED_MMIO, &zone) == 0;
            if (quiet) {
                cpu->quiet = (struct kvm_coalesced_mmio_ring *)((uint8_t *)cpu->run + (size_t)ring * NC_PAGE);
            }
        }
        nc_log("hakuX-lr-native-kvm", "device page %08x: read in the guest%s", d[i].addr,
               quiet ? ", its quiet register's writes kept in KVM" : "");
    }
}

/* The quiet registers' writes KVM noted: nothing to do for any of them. */
static inline void quiet_drain(NcCpu *cpu)
{
    if (cpu->quiet) {
        const uint32_t last = __atomic_load_n(&cpu->quiet->last, __ATOMIC_ACQUIRE);
        __atomic_store_n(&cpu->quiet->first, last, __ATOMIC_RELEASE);
    }
}

static void port_io(NcCpu *cpu);
static void mmio(NcCpu *cpu);

/* The access an IN, OUT or MMIO exit stopped at, completed by KVM without
 * running guest code. An access KVM splits (16 bytes of SSE, one across
 * pages) comes back as another exit for its next part: served, until KVM
 * returns EINTR. */
static void complete(NcCpu *cpu)
{
    __atomic_store_n(&cpu->run->immediate_exit, 1, __ATOMIC_RELEASE);
    for (;;) {
        const int ran = ioctl(cpu->vcpu, KVM_RUN, 0);
        cpu->sync_valid = cpu->sync;
        if (ran < 0) {
            if (errno != EINTR) {
                fatal(cpu, "completing an I/O exit");
            }
            break;
        }
        if (cpu->run->exit_reason == KVM_EXIT_MMIO) {
            mmio(cpu);
        } else if (cpu->run->exit_reason == KVM_EXIT_IO) {
            port_io(cpu);
        } else {
            fatal(cpu, "an exit while completing an I/O exit");
        }
    }
    __atomic_store_n(&cpu->run->immediate_exit, 0, __ATOMIC_RELEASE);
}

static void port_io(NcCpu *cpu)
{
    struct kvm_run *run = cpu->run;
    uint8_t *data = (uint8_t *)run + run->io.data_offset;
    for (uint32_t i = 0; i < run->io.count; i++, data += run->io.size) {
        if (run->io.direction == KVM_EXIT_IO_OUT) {
            uint32_t v = 0;
            memcpy(&v, data, run->io.size);
            cpu->cfg.port_out(run->io.port, run->io.size, v);
        } else {
            const uint32_t v = cpu->cfg.port_in(run->io.port, run->io.size);
            memcpy(data, &v, run->io.size);
        }
    }
}

static void mmio(NcCpu *cpu)
{
    struct kvm_run *run = cpu->run;
    uint64_t v = 0;
    const uint32_t addr = (uint32_t)run->mmio.phys_addr;
    if (run->mmio.is_write) {
        memcpy(&v, run->mmio.data, run->mmio.len);
    }
    if (!cpu->cfg.mmio(addr, run->mmio.len, run->mmio.is_write, &v)) {
        static unsigned logged;
        if (logged++ < 8) {
            nc_log("hakuX-lr-native-kvm", "%s of %u bytes at %08x: no device there", run->mmio.is_write ? "write" : "read",
                   run->mmio.len, addr);
        }
        v = UINT64_MAX;
    }
    if (!run->mmio.is_write) {
        memcpy(run->mmio.data, &v, run->mmio.len);
    }
}

typedef enum { RUN_ON, RUN_STOP } RunState;

/* A guest page fault (#PF): the PTE allows it now (a stale TLB entry,
 * already dropped by the fault), a device window mapped on first use, or
 * the core's fault path. */
static RunState page_fault(NcCpu *cpu, uint32_t err)
{
    uint32_t va;
    if (cpu->guest_fault) {
        va = nc_rd32(lin(cpu, LIN_FLT_CR2)); /* CR2 saved by the guest #PF handler */
    } else {
        struct kvm_sregs s;
        if (ioctl(cpu->vcpu, KVM_GET_SREGS, &s) < 0) {
            fatal(cpu, "KVM_GET_SREGS");
        }
        va = (uint32_t)s.cr2;
    }
    const bool write = err & 2;
    const uint32_t pte = __atomic_load_n(pt_entry(cpu, va), __ATOMIC_ACQUIRE);
    if ((pte & PTE_P) && (pte & PTE_US) && (!write || (pte & PTE_RW))) {
        return RUN_ON;
    }
    if (!(pte & PTE_P) && va >= 0x10000u) {
        pte_update(cpu, va, 1);
        const uint32_t now = __atomic_load_n(pt_entry(cpu, va), __ATOMIC_ACQUIRE);
        if ((now & PTE_P) && (!write || (now & PTE_RW))) {
            return RUN_ON;
        }
    }
    const char *why = NULL;
    switch (cpu->cfg.fault(cpu->cfg.opaque, &cpu->frame, va, write, &why)) {
    case 1: /* NC_GF_RETRY */
    case 2: /* NC_GF_FRAME */
        return RUN_ON;
    default:
        nc_log("hakuX-lr-native-kvm", "guest fault at %08x (%s), eip %08x: %s", va, write ? "write" : "read",
               nc_frame_eip(&cpu->frame), why ? why : "not the guest's");
        abort();
    }
}

/* An exception or INT through a stub: the system op it is, as FEX's
 * backend reports them (EIP the instruction, size its length). */
static RunState stub_exit(NcCpu *cpu)
{
    uint32_t vector = 0, err = 0;
    frame_read(cpu, true, &vector, &err);
    NcFrame *f = &cpu->frame;
    const uint32_t eip = (uint32_t)f->rip;
    uint8_t b = 0;
    switch (vector) {
    case 14:
        if (!(nc_rd32(lin(cpu, cpu->stub_esp) + 12) & 3)) {
            rsqrt_mem_fault(cpu);
        }
        return page_fault(cpu, err);
    case 13: {
        Insn in;
        if ((err & 3) == 2) { /* an INT to a DPL-0 gate (an error-code vector) */
            sysop(cpu, NC_SYSOP_INT, 2);
            return RUN_ON;
        }
        const enum NcSysOp op = classify(cpu, eip, &in);
        if (op == NC_SYSOP_HLT) {
            return RUN_STOP;
        }
        if (op == NC_SYSOP_NONE) {
            f->rip = eip + in.len;
            return RUN_ON;
        }
        if (!sysop(cpu, op, op == NC_SYSOP_OTHER ? 0 : in.len)) {
            nc_log("hakuX-lr-native-kvm", "system op %d at %08x: nobody took it", (int)op, eip);
            abort();
        }
        return RUN_ON;
    }
    case 6:
        if (guest_read(cpu, eip, &b, 1) && b == 0x0F && guest_read(cpu, eip + 1, &b, 1) && b == 0x0B) {
            sysop(cpu, NC_SYSOP_UD2, 2);
            return RUN_ON;
        }
        nc_log("hakuX-lr-native-kvm", "#UD at %08x", eip);
        abort();
    case 3: {
        /* EIP is past the INT3 (CC) or INT 3 (CD 03) */
        if (rsqrt_trap(cpu, eip - 1)) {
            return RUN_ON;
        }
        const int h = hook_at(cpu, eip - 1);
        if (h >= 0) {
            f->rip = eip - 1;
            sysop(cpu, NC_SYSOP_HOOK, 0);
            return RUN_ON;
        }
        if (guest_read(cpu, eip - 1, &b, 1) && b == 0xCC) {
            f->rip = eip - 1;
            sysop(cpu, NC_SYSOP_INT3, 1);
        } else {
            f->rip = eip - 2;
            sysop(cpu, NC_SYSOP_INT, 2);
        }
        return RUN_ON;
    }
    case 4:
        f->rip = eip - 1;
        sysop(cpu, NC_SYSOP_INTO, 1);
        return RUN_ON;
    case 1:
        if (cpu->stepping) {
            /* the hooked instruction ran (TF): its hook back, TF off */
            const uint32_t at = cpu->stepping;
            cpu->stepping = 0;
            f->eflags &= ~EFL_TF;
            hooks_patch(cpu, at, 1);
            return RUN_ON;
        }
        if (guest_read(cpu, eip - 1, &b, 1) && b == 0xF1) {
            f->rip = eip - 1;
            sysop(cpu, NC_SYSOP_INT1, 1);
            return RUN_ON;
        }
        break;
    default:
        if (vector >= 32) {
            f->rip = eip - 2;
            sysop(cpu, NC_SYSOP_INT, 2);
            return RUN_ON;
        }
        break;
    }
    nc_log("hakuX-lr-native-kvm", "exception %u (error %x) at %08x: not one the core takes", vector, err, eip);
    abort();
}

static void deliver_interrupt(NcCpu *cpu)
{
    uint32_t v, e;
    frame_read(cpu, false, &v, &e);
    sysop(cpu, NC_SYSOP_INTERRUPT, 0);
    __atomic_store_n(&cpu->irq, 0, __ATOMIC_RELEASE);
    frame_write(cpu);
}

static bool in_stub_code(uint64_t rip)
{
    return rip >= LIN_STUBS && rip < LIN_STUBS + 256 * 16;
}

static void load_context(NcCpu *cpu, const NcCpuContext *c)
{
    NcFrame *f = &cpu->frame;
    nc_frame_load(f, c);
    cpu->in_stub = false;
    if (ioctl(cpu->vcpu, KVM_SET_SREGS, &cpu->sregs) < 0) {
        fatal(cpu, "KVM_SET_SREGS");
    }
    struct kvm_regs r;
    memset(&r, 0, sizeof(r));
    frame_to_regs(f, &r);
    r.rip = (uint32_t)f->rip;
    r.rsp = (uint32_t)f->regs[NC_ESP];
    r.rflags = (f->eflags | EFL_IOPL | 2) & ~EFL_TF;
    if (!regs_set(cpu, &r) || !fpu_set(cpu, &f->fpu)) {
        fatal(cpu, "loading the context");
    }
    f->fpu_dirty = false;
}

void nc_cpu_run(NcCpu *cpu, const NcCpuContext *c)
{
    cpu->thread = pthread_self();
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, KICK_SIGNAL);
    pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
    rsqrt_restore(cpu);
    hooks_refresh(cpu);
    rsqrt_patch(cpu, 0, UINT32_MAX);
    load_context(cpu, c);
    __atomic_store_n(&cpu->running, true, __ATOMIC_RELEASE);
    for (;;) {
        /* immediate_exit cleared before in_guest is set: a shootdown that
         * sees in_guest sets it after, and it stays set for KVM_RUN */
        __atomic_store_n(&cpu->run->immediate_exit, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&cpu->in_guest, 1, __ATOMIC_SEQ_CST);
        tlb_flush(cpu);
        /* an interrupt waits for KVM's window: IF set and no STI or MOV SS
         * shadow; none while a hooked instruction runs once (TF) */
        cpu->run->request_interrupt_window = __atomic_load_n(&cpu->irq, __ATOMIC_ACQUIRE) && !cpu->stepping;
        const int ran = ioctl(cpu->vcpu, KVM_RUN, 0);
        cpu->sync_valid = cpu->sync;
        quiet_drain(cpu);
        __atomic_add_fetch(&cpu->exits, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&cpu->in_guest, 0, __ATOMIC_SEQ_CST);
        if (ran < 0) {
            if (errno != EINTR && errno != EAGAIN) {
                fatal(cpu, "KVM_RUN");
            }
            /* a kick: the next entry asks for the window */
            continue;
        }
        RunState st = RUN_ON;
        switch (cpu->run->exit_reason) {
        case KVM_EXIT_HLT: {
            struct kvm_regs r;
            if (!regs_get(cpu, &r) || (r.rip - LIN_STUBS) % 16 != STUB_HLT ||
                !in_stub_code(r.rip)) {
                fatal(cpu, "a HLT outside the stubs");
            }
            st = stub_exit(cpu);
            if (st == RUN_STOP) {
                __atomic_store_n(&cpu->running, false, __ATOMIC_RELEASE);
                return;
            }
            if (cpu->stepping && (uint32_t)cpu->frame.rip == cpu->stepping) {
                /* nc_frame_bypass_hook: the title's byte back for one
                 * instruction, which TF stops after (#DB, vector 1) */
                const int h = hook_at(cpu, cpu->stepping);
                if (h >= 0) {
                    guest_write(cpu, cpu->stepping, &cpu->hooks[h].orig, 1);
                }
            }
            frame_write(cpu);
            break;
        }
        case KVM_EXIT_IO:
            port_io(cpu);
            complete(cpu);
            break;
        case KVM_EXIT_MMIO:
            /* Not completed here with a KVM_RUN of its own (complete): the
             * loop's next KVM_RUN finishes the access before it runs guest
             * code or opens the interrupt window, and nothing between here
             * and there loads another frame (that happens in a stub's HLT
             * exit or after a window exit). An access KVM splits comes back
             * to this case for its next part. A device register costs one
             * entry, not two. */
            mmio(cpu);
            break;
        case KVM_EXIT_IRQ_WINDOW_OPEN:
            if (__atomic_load_n(&cpu->irq, __ATOMIC_ACQUIRE) && !cpu->stepping && cpu->run->ready_for_interrupt_injection) {
                deliver_interrupt(cpu);
            }
            break;
        case KVM_EXIT_SHUTDOWN:
            fatal(cpu, "triple fault (KVM_EXIT_SHUTDOWN)");
            break;
        case KVM_EXIT_FAIL_ENTRY:
            nc_log("hakuX-lr-native-kvm", "entry failed: hardware reason %llx",
                   (unsigned long long)cpu->run->fail_entry.hardware_entry_failure_reason);
            fatal(cpu, "KVM_EXIT_FAIL_ENTRY");
            break;
        case KVM_EXIT_INTERNAL_ERROR:
            nc_log("hakuX-lr-native-kvm", "internal error, suberror %u", cpu->run->internal.suberror);
            fatal(cpu, "KVM_EXIT_INTERNAL_ERROR");
            break;
        default:
            nc_log("hakuX-lr-native-kvm", "exit reason %u", cpu->run->exit_reason);
            fatal(cpu, "an exit the backend doesn't take");
        }
    }
}

void nc_cpu_invalidate(NcCpu *cpu, uint32_t va, uint32_t len)
{
    if (!cpu) {
        return;
    }
    if (va == 0 && len >= 0xFFFFF000u) {
        rsqrt_restore(cpu);
        hooks_refresh(cpu); /* everything: the hook set may have changed */
    } else if (cpu->nhooks) {
        hooks_patch(cpu, va, len);
    }
    rsqrt_patch(cpu, va, len);
}

/* What this backend writes into guest memory, and nothing else of it is
 * there (its tables and routines are in its own pages, SYS_GPA): the INT3s
 * over the title's RSQRT instructions, and those of the HLE layer's debug
 * probes (HAKUX_HLE_PROBE; none in a normal run). */
void nc_cpu_state_capture(NcCpu *cpu, bool begin)
{
    if (!cpu) {
        return;
    }
    if (begin) {
        for (unsigned i = 0; i < cpu->nhooks; i++) {
            uint8_t b;
            if (guest_read(cpu, cpu->hooks[i].eip, &b, 1) && b == 0xCC) {
                guest_write(cpu, cpu->hooks[i].eip, &cpu->hooks[i].orig, 1);
            }
        }
        if (cpu->rsqrt_on) {
            rsqrt_restore(cpu);
        }
    } else {
        hooks_patch(cpu, 0, 0xFFFFFFFFu);
        rsqrt_patch(cpu, 0, UINT32_MAX);
    }
}

bool nc_cpu_x87_single_check(NcCpu *cpu) { return false; }
bool nc_cpu_x87_single(NcCpu *cpu) { return false; }
void nc_cpu_x87_single_restore(NcCpu *cpu) {}

void nc_cpu_request_interrupt(NcCpu *cpu)
{
    if (!cpu) {
        return;
    }
    __atomic_store_n(&cpu->irq, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&cpu->running, __ATOMIC_ACQUIRE) && !pthread_equal(pthread_self(), cpu->thread)) {
        __atomic_store_n(&cpu->run->immediate_exit, 1, __ATOMIC_RELEASE);
        pthread_kill(cpu->thread, KICK_SIGNAL);
    }
}

void nc_cpu_cycle_offset_add(NcCpu *cpu, uint64_t ticks)
{
    cpu->paused += ticks;
    set_tsc_offset(cpu);
}

uint64_t nc_cpu_host_cycles(void) { return host_tsc(); }
uint64_t nc_cpu_guest_cycles(NcCpu *cpu) { return host_tsc() - cpu->paused; }

void nc_cpu_guest_cycles_set(NcCpu *cpu, uint64_t ticks)
{
    cpu->paused = host_tsc() - ticks;
    set_tsc_offset(cpu);
}

uint32_t nc_cpu_guest_eip_at(NcCpu *cpu, uintptr_t host_pc) { return 0; }

bool nc_cpu_sample_pc(NcCpu *cpu, uintptr_t host_pc, uint32_t *eip)
{
    *eip = cpu ? cpu->last_eip : 0;
    return false;
}

/* Guest code never raises a host signal here: a host fault is host code's. */
NcFrame *nc_cpu_fault_frame(NcCpu *cpu, void *ucontext) { return NULL; }
void nc_cpu_fault_resume(NcCpu *cpu, void *ucontext) {}
/* Host code's fault (a kernel call touching a page the title commits on its
 * fault): #PF's error code, bit 1 set for a write. Reported as a read, a
 * store went to the title's handler as one: Rainbow Six: Lockdown's pager
 * paged such a page in read-only and clean, and dropped the store with it
 * when it paged the page out again. */
bool nc_cpu_fault_is_write(const void *ucontext)
{
#if defined(__x86_64__)
    return ucontext && (((const ucontext_t *)ucontext)->uc_mcontext.gregs[REG_ERR] & 2) != 0;
#else
    return false;
#endif
}
bool nc_cpu_unaligned_fault(NcCpu *cpu, int code, void *ucontext) { return false; }
bool nc_cpu_callret_fault(NcCpu *cpu, uintptr_t fault_addr, void *ucontext) { return false; }
