#ifndef CPU_H
#define CPU_H

#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Execute an instruction of a process. Return 0
 * if the instruction is executed successfully.
 * Otherwise, return 1. */
int run(struct pcb_t * proc);

/* run() result: the instruction was NOT executed (pc unchanged) because
 * it touches memory while a DMA transfer of the process is in flight */
#define RUN_BLOCKED_DMA 2

#ifdef __cplusplus
}
#endif

#endif
