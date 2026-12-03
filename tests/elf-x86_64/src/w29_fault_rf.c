// Witness: RF (resume flag, eflags bit 16) in signal frames. x86-64 Linux puts the CPU's fault image in the frame, so a
// fault (#PF, #UD) shows RF set and a trap (#BP from int3) shows it clear; after the handler returns PUSHF shows it clear.
// Wine copies the frame's eflags into CONTEXT.EFlags, where exception handlers (anti-cheat among them) read it.
#include "rt.h"

#define SIGILL_ 4
#define SIGTRAP_ 5
#define SIGSEGV_ 11
#define SA_SIGINFO_ 4
#define SA_RESTORER_ 0x04000000
#define RF (1UL << 16)

struct ksigaction { u64 handler, flags, restorer, mask; };
struct stack_t_ { u64 sp; i32 flags; i32 pad; u64 size; };
struct sigcontext_ { u64 r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags; u16 cs, gs, fs, ss; u64 err, trapno, oldmask, cr2, fpstate, reserved[8]; };
struct ucontext_ { u64 flags, link; struct stack_t_ stack; struct sigcontext_ mc; u64 sigmask; };

__asm__(".text\n.globl restorer\nrestorer:\n\tmovl $15, %eax\n\tsyscall\n");
void restorer(void);

static volatile u64 g_eflags, g_resume;
static volatile int g_count;

static void handler(int sig, void* si, struct ucontext_* uc) {
  (void)sig; (void)si;
  g_count++; g_eflags = uc->mc.eflags;
  if (g_resume) uc->mc.rip = g_resume;
}

static int set_handler(int sig) {
  struct ksigaction a = {(u64)handler, SA_SIGINFO_ | SA_RESTORER_, (u64)restorer, 0};
  return (int)sys4(SYS_rt_sigaction, sig, (i64)&a, 0, 8);
}

static u64 after; // PUSHF right after the handler returned

static int run(void) {
  puts_("w29_fault_rf: RF in fault and trap signal frames\n");
  checkb("rt_sigaction SIGSEGV", set_handler(SIGSEGV_) == 0);
  checkb("rt_sigaction SIGILL", set_handler(SIGILL_) == 0);
  checkb("rt_sigaction SIGTRAP", set_handler(SIGTRAP_) == 0);

  g_count = 0;
  __asm__ volatile("leaq 2f(%%rip), %%rcx\n\tmovq %%rcx, %[r]\n\tmovq $0x10, %%rax\n\t1: movq (%%rax), %%rdx\n\t2: pushfq\n\tpopq %[a]"
                   : [r] "=m"(g_resume), [a] "=r"(after) : : "rax", "rcx", "rdx", "cc", "memory");
  check64("page fault: handler ran", g_count, 1);
  check64("page fault: RF set in the frame", g_eflags & RF, RF);
  check64("page fault: RF clear after return", after & RF, 0);

  g_count = 0;
  __asm__ volatile("leaq 2f(%%rip), %%rcx\n\tmovq %%rcx, %[r]\n\t1: ud2\n\t2: pushfq\n\tpopq %[a]"
                   : [r] "=m"(g_resume), [a] "=r"(after) : : "rcx", "cc", "memory");
  check64("ud2: handler ran", g_count, 1);
  check64("ud2: RF set in the frame", g_eflags & RF, RF);
  check64("ud2: RF clear after return", after & RF, 0);

  g_count = 0; g_resume = 0; // int3 is a trap: the frame's rip is already past it
  __asm__ volatile("int3\n\tpushfq\n\tpopq %[a]" : [a] "=r"(after) : : "cc", "memory");
  check64("int3: handler ran", g_count, 1);
  check64("int3: RF clear in the frame", g_eflags & RF, 0);
  check64("int3: RF clear after return", after & RF, 0);

  return finish("w29_fault_rf");
}

WITNESS_MAIN(run)
