// Witness: POPF and IRET never leave RF (resume flag, eflags bit 16) for the guest to see. On x86-64 POPF clears RF, and
// the RF that IRET loads lasts one instruction; PUSHF stores it clear either way. So after a guest pops a flags image
// with RF set, PUSHF shows RF clear and the frame of a trap (int3) shows it clear, while the other flags of the image
// arrive.
#include "rt.h"

#define SIGTRAP_ 5
#define SA_SIGINFO_ 4
#define SA_RESTORER_ 0x04000000
#define CF (1UL << 0)
#define ZF (1UL << 6)
#define RF (1UL << 16)

struct ksigaction { u64 handler, flags, restorer, mask; };
struct stack_t_ { u64 sp; i32 flags; i32 pad; u64 size; };
struct sigcontext_ { u64 r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags; u16 cs, gs, fs, ss; u64 err, trapno, oldmask, cr2, fpstate, reserved[8]; };
struct ucontext_ { u64 flags, link; struct stack_t_ stack; struct sigcontext_ mc; u64 sigmask; };

__asm__(".text\n.globl restorer\nrestorer:\n\tmovl $15, %eax\n\tsyscall\n");
void restorer(void);

static volatile u64 g_eflags;
static volatile int g_count;

static void handler(int sig, void* si, struct ucontext_* uc) {
  (void)sig; (void)si;
  g_count++; g_eflags = uc->mc.eflags;
}

static u64 after; // PUSHF after the flags image was loaded

static int run(void) {
  puts_("w30_popf_rf: RF after POPF and IRET\n");
  struct ksigaction a = {(u64)handler, SA_SIGINFO_ | SA_RESTORER_, (u64)restorer, 0};
  checkb("rt_sigaction SIGTRAP", sys4(SYS_rt_sigaction, SIGTRAP_, (i64)&a, 0, 8) == 0);

  // POPF of an image with RF, CF and ZF set, then PUSHF.
  __asm__ volatile("pushfq\n\torq $0x10041, (%%rsp)\n\tpopfq\n\tpushfq\n\tpopq %[a]" : [a] "=r"(after) : : "cc", "memory");
  check64("popf: RF clear in pushf", after & RF, 0);
  check64("popf: CF and ZF arrive", after & (CF | ZF), CF | ZF);

  // POPF of an image with RF, then a trap: its frame holds the flags as they are.
  g_count = 0;
  __asm__ volatile("pushfq\n\torq $0x10000, (%%rsp)\n\tpopfq\n\tint3" : : : "cc", "memory");
  check64("popf, int3: handler ran", g_count, 1);
  check64("popf, int3: RF clear in the frame", g_eflags & RF, 0);

  // IRET to the next instruction with RF, CF and ZF in its flags image, then PUSHF.
  __asm__ volatile("movq %%rsp, %%rcx\n\tmovq %%ss, %%rax\n\tpushq %%rax\n\tpushq %%rcx\n\tpushfq\n\torq $0x10041, (%%rsp)\n\t"
                   "movq %%cs, %%rax\n\tpushq %%rax\n\tleaq 1f(%%rip), %%rax\n\tpushq %%rax\n\tiretq\n\t1: pushfq\n\tpopq %[a]"
                   : [a] "=r"(after) : : "rax", "rcx", "cc", "memory");
  check64("iret: RF clear in pushf", after & RF, 0);
  check64("iret: CF and ZF arrive", after & (CF | ZF), CF | ZF);

  // IRET with RF, then a trap one instruction later.
  g_count = 0;
  __asm__ volatile("movq %%rsp, %%rcx\n\tmovq %%ss, %%rax\n\tpushq %%rax\n\tpushq %%rcx\n\tpushfq\n\torq $0x10000, (%%rsp)\n\t"
                   "movq %%cs, %%rax\n\tpushq %%rax\n\tleaq 1f(%%rip), %%rax\n\tpushq %%rax\n\tiretq\n\t1: nop\n\tint3"
                   : : : "rax", "rcx", "cc", "memory");
  check64("iret, int3: handler ran", g_count, 1);
  check64("iret, int3: RF clear in the frame", g_eflags & RF, 0);

  return finish("w30_popf_rf");
}

WITNESS_MAIN(run)
