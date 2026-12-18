/* fault.h: the program counter and return address of a fault context (aliplayerd's SIGSEGV report).  The MIPS
   names are the target's; the host build reports 0. */
#ifndef ALIPLAY_DAEMON_FAULT_H
#define ALIPLAY_DAEMON_FAULT_H

#include <ucontext.h>

#if defined(__mips__)
#define FAULT_PC(uc) ((unsigned long)(uc)->uc_mcontext.pc)
#define FAULT_RA(uc) ((unsigned long)(uc)->uc_mcontext.gregs[31])
#else
#define FAULT_PC(uc) 0UL
#define FAULT_RA(uc) 0UL
#endif

#endif
