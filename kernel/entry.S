// SPDX-License-Identifier: GPL-3.0-or-later

// Entering guest code and coming back on a signal or fast userspace svc trampoline.
//
// A guest thread is a host thread that has jumped into guest code. Rewritten `svc #0x80`
// sites in libsystem_kernel and dyld jump directly to idroid_fast_svc_entry in userspace
// (no seccomp/SIGSYS round-trip); any remaining `svc` or fault comes back through
// idroid_signal_entry on the alternate stack. Two registers differ between the worlds:
//   x18        guest: its thread pointer (Apple leaves x18 to the platform)
//              host: Android's shadow call stack
//   TPIDR_EL0  guest: ThreadHost* (guest `mrs xN, tpidr_el0` reads are rewritten to 0)
//              host: bionic's TLS
// The host values live in the ThreadHost block at the base of the alternate stack.

    .text
    .p2align 2

#define TH_MAGIC    0
#define TH_X18      8
#define TH_TPIDR    48
#define TH_TMP15        64
#define TH_TMP16        72
#define TH_PENDING_SIGS 80
#define TH_SIGMASK      84
#define TH_SUSPEND      88
#define TH_FAST_Q       96
#define TH_FAST_UC      608
#define TH_FAST_MC      (TH_FAST_UC + 176)
#define MC_REGS     8
#define MC_SP       256
#define MC_PC       264
#define MC_PSTATE   272
#define TH_FAST_FPSR 5264  // fast_fpsr, beside fast_q in ThreadHost (signals.h)

// void idroid_enter_guest_regs(const uint64_t regs[11])  x0..x7, sp, pc, x18
    .globl idroid_enter_guest_regs
    .type idroid_enter_guest_regs, %function
idroid_enter_guest_regs:
    mov x19, x0                         // preserve regs pointer across helper (noreturn)
    bl  idroid_thread_host_for_enter    // x0 = ThreadHost* for this thread
    msr tpidr_el0, x0                   // guest TPIDR_EL0 = ThreadHost*
    mov x17, x19
    ldr x16, [x17, #72]                 // pc
    ldr x9, [x17, #64]                  // sp
    mov sp, x9
    ldr x18, [x17, #80]
    ldp x0, x1, [x17, #0]
    ldp x2, x3, [x17, #16]
    ldp x4, x5, [x17, #32]
    ldp x6, x7, [x17, #48]
    mov x8, #0
    mov x9, #0
    mov x10, #0
    mov x11, #0
    mov x12, #0
    mov x13, #0
    mov x14, #0
    mov x15, #0
    mov x17, #0
    mov x19, #0
    mov x20, #0
    mov x21, #0
    mov x22, #0
    mov x23, #0
    mov x24, #0
    mov x25, #0
    mov x26, #0
    mov x27, #0
    mov x28, #0
    mov x29, #0
    mov x30, #0
    br x16
    .size idroid_enter_guest_regs, .-idroid_enter_guest_regs

// void idroid_enter_guest_state(const uint64_t state[34])
// arm_thread_state64: x0..x28 at 0, fp 232, lr 240, sp 248, pc 256, cpsr 264. Every general
// register comes from the state but x16, the intra-procedure scratch register, which carries
// the branch to pc.
    .globl idroid_enter_guest_state
    .type idroid_enter_guest_state, %function
idroid_enter_guest_state:
    mov x19, x0                         // preserve state pointer across helper (noreturn)
    bl  idroid_thread_host_for_enter    // x0 = ThreadHost* for this thread
    msr tpidr_el0, x0                   // guest TPIDR_EL0 = ThreadHost*
    mov x17, x19
    ldr w9, [x17, #264]                 // cpsr: its condition flags
    and w9, w9, #0xf0000000
    msr nzcv, x9
    ldr x9, [x17, #248]                 // sp
    mov sp, x9
    ldr x16, [x17, #256]                // pc
    ldp x0, x1, [x17, #0]
    ldp x2, x3, [x17, #16]
    ldp x4, x5, [x17, #32]
    ldp x6, x7, [x17, #48]
    ldp x8, x9, [x17, #64]
    ldp x10, x11, [x17, #80]
    ldp x12, x13, [x17, #96]
    ldp x14, x15, [x17, #112]
    ldp x18, x19, [x17, #144]
    ldp x20, x21, [x17, #160]
    ldp x22, x23, [x17, #176]
    ldp x24, x25, [x17, #192]
    ldp x26, x27, [x17, #208]
    ldp x28, x29, [x17, #224]
    ldr x30, [x17, #240]
    ldr x17, [x17, #136]
    br x16
    .size idroid_enter_guest_state, .-idroid_enter_guest_state

// Userspace fast-svc entry reached from rewritten `svc #0x80` trampolines.
// On entry:
//   x17 = ThreadHost* th
//   [x17, #TH_TMP15] = guest x15
//   [x17, #TH_TMP16] = guest x16 (Darwin syscall number)
//   [x17, #TH_FAST_MC + MC_PC] = return PC (site + 4)
//   all other GPRs, sp, nzcv, q0..q31 = guest values.
    .globl idroid_fast_svc_entry
    .type idroid_fast_svc_entry, %function
idroid_fast_svc_entry:
    // Zero-context-save fast path for mach_absolute_time (-3) and mach_continuous_time (-4).
    // Preserves NZCV, TPIDR_EL0, SP, Q0..Q31, and all GPRs except x0 (result) and x17
    // (trampoline scratch).
    ldr  w16, [x17, #TH_TMP16]
    add  w15, w16, #3
    cbz  w15, .Lfast_time
    add  w15, w16, #4
    cbz  w15, .Lfast_time
    b    .Lfast_svc_slow

.Lfast_time:
    // Bail to the slow path (preserving guest x0 and NZCV) if thread suspend, child
    // auto-reap, or any unmasked guest signal is pending, so tight clock loops cannot
    // defer signal delivery or suspend. Auto-reap is checked as call_leave() does: with
    // SIGCHLD ignored, a later child exit only sets the process's child_exited flag, so
    // the slow path must run whenever auto-reaping is on.
    ldr  w15, [x17, #TH_SUSPEND]
    cbnz w15, .Lfast_svc_slow
    adrp x15, g_need_reap_children
    ldrb w15, [x15, :lo12:g_need_reap_children]
    cbnz w15, .Lfast_svc_slow
    adrp x15, g_sigchld_autoreap
    ldrb w15, [x15, :lo12:g_sigchld_autoreap]
    cbnz w15, .Lfast_svc_slow
    ldr  w15, [x17, #TH_PENDING_SIGS]
    adrp x16, g_pending_guest_sigs
    ldr  w16, [x16, :lo12:g_pending_guest_sigs]
    orr  w15, w15, w16
    cbz  w15, .Lfast_time_no_sig
    ldr  w16, [x17, #TH_SIGMASK]
    bic  w15, w15, w16
    cbnz w15, .Lfast_svc_slow
.Lfast_time_no_sig:
    adrp x15, g_fast_time_mode
    ldr  w15, [x15, :lo12:g_fast_time_mode]
    cbz  w15, .Lfast_svc_slow
    isb
    mrs  x0, cntvct_el0
    adrp x16, g_fast_time_boot_cnt
    ldr  x16, [x16, :lo12:g_fast_time_boot_cnt]
    sub  x0, x0, x16
    adrp x15, g_fast_time_mul_frac
    ldr  x15, [x15, :lo12:g_fast_time_mul_frac]
    umulh x16, x0, x15
    adrp x15, g_fast_time_mul_int
    ldr  x15, [x15, :lo12:g_fast_time_mul_int]
    madd x0, x0, x15, x16
    movz x15, #0x3600
    movk x15, #0x016e, lsl #16
    add  x0, x0, x15
    ldr  x15, [x17, #TH_TMP15]
    ldr  x16, [x17, #TH_TMP16]
    ldr  x17, [x17, #TH_FAST_MC + MC_PC]
    br   x17

.Lfast_svc_slow:
    add x16, x17, #TH_FAST_MC           // x16 = &th->fast_uc.uc_mcontext
    stp x0,  x1,  [x16, #MC_REGS + 0*8]
    stp x2,  x3,  [x16, #MC_REGS + 2*8]
    stp x4,  x5,  [x16, #MC_REGS + 4*8]
    stp x6,  x7,  [x16, #MC_REGS + 6*8]
    stp x8,  x9,  [x16, #MC_REGS + 8*8]
    stp x10, x11, [x16, #MC_REGS + 10*8]
    stp x12, x13, [x16, #MC_REGS + 12*8]
    ldr x0,  [x17, #TH_TMP15]
    stp x14, x0,  [x16, #MC_REGS + 14*8]
    ldr x0,  [x17, #TH_TMP16]
    stp x0,  xzr, [x16, #MC_REGS + 16*8]
    stp x18, x19, [x16, #MC_REGS + 18*8]
    stp x20, x21, [x16, #MC_REGS + 20*8]
    stp x22, x23, [x16, #MC_REGS + 22*8]
    stp x24, x25, [x16, #MC_REGS + 24*8]
    stp x26, x27, [x16, #MC_REGS + 26*8]
    stp x28, x29, [x16, #MC_REGS + 28*8]
    mov x0,  sp
    stp x30, x0,  [x16, #MC_REGS + 30*8] // regs[30] = lr, mcontext.sp = guest sp
    mrs x0,  nzcv
    str x0,  [x16, #MC_PSTATE]

    // Preserve guest SIMD/FP q0..q31 (outside sigaltstack).
    add x1,  x17, #TH_FAST_Q
    stp q0,  q1,  [x1, #0*32]
    stp q2,  q3,  [x1, #1*32]
    stp q4,  q5,  [x1, #2*32]
    stp q6,  q7,  [x1, #3*32]
    stp q8,  q9,  [x1, #4*32]
    stp q10, q11, [x1, #5*32]
    stp q12, q13, [x1, #6*32]
    stp q14, q15, [x1, #7*32]
    stp q16, q17, [x1, #8*32]
    stp q18, q19, [x1, #9*32]
    stp q20, q21, [x1, #10*32]
    stp q22, q23, [x1, #11*32]
    stp q24, q25, [x1, #12*32]
    stp q26, q27, [x1, #13*32]
    stp q28, q29, [x1, #14*32]
    stp q30, q31, [x1, #15*32]
    mrs x0,  fpsr
    str w0,  [x17, #TH_FAST_FPSR]
    mrs x0,  fpcr
    str w0,  [x17, #(TH_FAST_FPSR + 4)]

    // Switch to host stack (strictly inside [th + 8KiB, th + 256KiB) so current_thread()
    // and sigaltstack both recognize it), host shadow call stack (x18), and bionic TLS.
    add x0,  x17, #0x40, lsl #12        // th + 0x40000
    sub sp,  x0,  #32                   // th + 0x3ffe0 (16-byte aligned)
    mov x29, #0
    ldr x18, [x17, #TH_X18]
    ldr x0,  [x17, #TH_TPIDR]
    msr tpidr_el0, x0

    mov x0,  x17                        // arg0: ThreadHost* th
    add x1,  x17, #TH_FAST_UC           // arg1: ucontext_t* uc
    bl  idroid_fast_svc_dispatch

    // Back from dispatch (works across fork and workqueue restart()).
    mov x17, sp
    and x17, x17, #~(0x40000 - 1)       // x17 = ThreadHost* th
    msr tpidr_el0, x17                  // restore guest TPIDR_EL0 = th

    add x1,  x17, #TH_FAST_Q
    ldp q0,  q1,  [x1, #0*32]
    ldp q2,  q3,  [x1, #1*32]
    ldp q4,  q5,  [x1, #2*32]
    ldp q6,  q7,  [x1, #3*32]
    ldp q8,  q9,  [x1, #4*32]
    ldp q10, q11, [x1, #5*32]
    ldp q12, q13, [x1, #6*32]
    ldp q14, q15, [x1, #7*32]
    ldp q16, q17, [x1, #8*32]
    ldp q18, q19, [x1, #9*32]
    ldp q20, q21, [x1, #10*32]
    ldp q22, q23, [x1, #11*32]
    ldp q24, q25, [x1, #12*32]
    ldp q26, q27, [x1, #13*32]
    ldp q28, q29, [x1, #14*32]
    ldp q30, q31, [x1, #15*32]

    add x16, x17, #TH_FAST_MC           // x16 = &th->fast_uc.uc_mcontext (below sigaltstack)
    ldr x0,  [x16, #MC_PSTATE]
    msr nzcv, x0
    ldp x0,  x1,  [x16, #MC_REGS + 0*8]
    ldp x2,  x3,  [x16, #MC_REGS + 2*8]
    ldp x4,  x5,  [x16, #MC_REGS + 4*8]
    ldp x6,  x7,  [x16, #MC_REGS + 6*8]
    ldp x8,  x9,  [x16, #MC_REGS + 8*8]
    ldp x10, x11, [x16, #MC_REGS + 10*8]
    ldp x12, x13, [x16, #MC_REGS + 12*8]
    ldp x14, x15, [x16, #MC_REGS + 14*8]
    ldp x18, x19, [x16, #MC_REGS + 18*8]
    ldp x20, x21, [x16, #MC_REGS + 20*8]
    ldp x22, x23, [x16, #MC_REGS + 22*8]
    ldp x24, x25, [x16, #MC_REGS + 24*8]
    ldp x26, x27, [x16, #MC_REGS + 26*8]
    ldp x28, x29, [x16, #MC_REGS + 28*8]
    ldp x30, x17, [x16, #MC_REGS + 30*8] // x30 = guest lr, x17 = guest sp
    mov sp,  x17
    ldr x17, [x16, #MC_PC]              // x17 = return PC (or workqueue restart PC)
    ldr x16, [x16, #MC_REGS + 16*8]     // restore guest x16
    br  x17
    .size idroid_fast_svc_entry, .-idroid_fast_svc_entry

// void idroid_signal_entry(int sig, siginfo_t*, void* ucontext)  (SA_SIGINFO|SA_ONSTACK)
// lr is the kernel's restorer (rt_sigreturn); it runs with whatever TPIDR_EL0 we
// restore here, which it does not use.
    .globl idroid_signal_entry
    .type idroid_signal_entry, %function
idroid_signal_entry:
    mrs x10, tpidr_el0                  // the interrupted world's value
    stp x29, x30, [sp, #-32]!
    str x10, [sp, #16]
    mov x29, sp
    mov x9, sp
    and x9, x9, #~(0x40000 - 1)         // ThreadHost at the 256 KiB-aligned stack base
    ldr x10, [x9, #TH_MAGIC]
    movz x11, #0x4944
    movk x11, #0x524f, lsl #16
    cmp x10, x11
    b.ne 1f
    ldr x18, [x9, #TH_X18]
    ldr x10, [x9, #TH_TPIDR]
    msr tpidr_el0, x10
1:  bl idroid_signal_dispatch
    ldr x10, [sp, #16]
    msr tpidr_el0, x10                  // back to the interrupted world's value
    ldp x29, x30, [sp], #32
    ret
    .size idroid_signal_entry, .-idroid_signal_entry

// A port name is a single guest word. Give a plain store the same fault
// recovery as compare-exchange, avoiding a process_vm_writev per name.
    .globl idroid_guest_word_fault_lo
    .globl idroid_guest_word_fault_hi
    .globl idroid_guest_word_recover
    .globl idroid_guest_store32
    .type idroid_guest_store32, %function
idroid_guest_word_fault_lo:
idroid_guest_store32:
    str w1, [x0]
    mov w0, #0
    ret
    .size idroid_guest_store32, .-idroid_guest_store32

// int idroid_guest_cas32(uint32_t* addr, uint32_t* expected, uint32_t desired)
// Fault-contained 32-bit sequentially-consistent compare-exchange on guest memory.
// Returns 1 on swap, 0 on mismatch (*expected updated), -1 on SIGSEGV/SIGBUS.
// signals.cpp handles vm::write_held and memobj::on_write_fault before redirecting
// any remaining fault in [fault_lo, fault_hi) to recover.
    .globl idroid_guest_cas32
    .type idroid_guest_cas32, %function
idroid_guest_cas32:
    ldr w3, [x1]
1:  ldaxr w4, [x0]
    cmp w4, w3
    b.ne 2f
    stlxr w5, w2, [x0]
idroid_guest_word_fault_hi:
    cbnz w5, 1b
    mov w0, #1
    ret
2:  clrex
    str w4, [x1]
    mov w0, #0
    ret
idroid_guest_word_recover:
    clrex
    mov w0, #-1
    ret
    .size idroid_guest_cas32, .-idroid_guest_cas32

    .section .note.GNU-stack,"",%progbits
