/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * CPU and co-processor module
 */
#include "cpu.h"
#include "mem.h"
#include "mm.h"
#include "syscall.h"
#include "libmem.h"
#include "dma.h"

int calc(struct pcb_t *proc)
{
	return ((unsigned long)proc & 0UL);
}

int alloc(struct pcb_t *proc, uint32_t size, uint32_t reg_index)
{
	addr_t addr = alloc_mem(size, proc);
	if (addr == 0)
	{
		return 1;
	}
	else
	{
		proc->regs[reg_index] = addr;
		return 0;
	}
}

int free_data(struct pcb_t *proc, uint32_t reg_index)
{
	return free_mem(proc->regs[reg_index], proc);
}

int read(
	struct pcb_t *proc, // Process executing the instruction
	uint32_t source,	// Index of source register
	uint32_t offset,	// Source address = [source] + [offset]
	uint32_t destination)
{ // Index of destination register

	BYTE data;
	if (read_mem(proc->regs[source] + offset, proc, &data))
	{
		proc->regs[destination] = data;
		return 0;
	}
	else
	{
		return 1;
	}
}

int write(
	struct pcb_t *proc,	// Process executing the instruction
	BYTE data,		// Data to be wrttien into memory
	uint32_t destination, // Index of destination register
	uint32_t offset)
{ // Destination address =
	// [destination] + [offset]
	return write_mem(proc->regs[destination] + offset, proc, data);
}

int run(struct pcb_t *proc)
{
	/* Check if Program Counter point to the proper instruction */
	if (proc->pc >= proc->code->size)
	{
		return 1;
	}

	struct inst_t ins = proc->code->text[proc->pc];

	/* Asynchronous DMA: the CPU keeps running pure computation (CALC)
	 * while the co-processor copies, but any instruction that may touch
	 * memory must wait for the completion IRQ. The pc is not advanced,
	 * so the instruction is retried when the process runs again. */
	if (ins.opcode != CALC && dma_pending_count(proc) > 0)
		return RUN_BLOCKED_DMA;
	if (ins.opcode != CALC)
		proc->dma_wait_noted = 0;	/* the DMA wait (if any) is over */

	proc->pc++;
	int stat = 1;
switch (ins.opcode)
	{
	case CALC:
		stat = calc(proc);
		break;
	case ALLOC:
#ifdef MM_PAGING
		stat = liballoc(proc, ins.arg_0, ins.arg_1);
#if defined(IODUMP) && defined(MM64)
		printf("\tPID %d: alloc %lu bytes -> region %lu %s\n", proc->pid,
		       (unsigned long)ins.arg_0, (unsigned long)ins.arg_1,
		       stat == 0 ? "ok" : "failed");
		libmem_dump_dataseg(proc);
#endif
#else
		stat = alloc(proc, ins.arg_0, ins.arg_1);
#endif
		break;
#ifdef MM_PAGING		
	case KMALLOC:
		stat = libkmem_malloc(proc, ins.arg_0, ins.arg_1);
#ifdef IODUMP
		if (stat == 0)
			printf("\tPID %d: kmalloc %lu bytes -> kernel region %lu at 0x%lx\n",
			       proc->pid, (unsigned long)ins.arg_0,
			       (unsigned long)ins.arg_1,
			       (unsigned long)proc->regs[ins.arg_1]);
		else
			printf("\tPID %d: kmalloc %lu bytes failed\n",
			       proc->pid, (unsigned long)ins.arg_0);
#endif
		break;
	case COPY_FROM_USER:
		stat = libkmem_copy_from_user(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
#ifdef IODUMP
		printf("\tPID %d: copy_from_user user %lu -> kernel %lu (off %lu, %lu bytes) %s\n",
		       proc->pid, (unsigned long)ins.arg_0, (unsigned long)ins.arg_1,
		       (unsigned long)ins.arg_2, (unsigned long)ins.arg_3,
		       stat == 0 ? "ok" : "failed");
#endif
		break;
	case COPY_TO_USER:
		stat = libkmem_copy_to_user(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
#ifdef IODUMP
		printf("\tPID %d: copy_to_user kernel %lu -> user %lu (off %lu, %lu bytes) %s\n",
		       proc->pid, (unsigned long)ins.arg_0, (unsigned long)ins.arg_1,
		       (unsigned long)ins.arg_2, (unsigned long)ins.arg_3,
		       stat == 0 ? "ok" : "failed");
#endif
		break;
	case DMA_MEMCPY:
		stat = libmem_dma_memcpy(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
		break;
#endif
	case FREE:
#ifdef MM_PAGING
		stat = libfree(proc, ins.arg_0);
#if defined(IODUMP) && defined(MM64)
		printf("\tPID %d: free region %lu %s\n", proc->pid,
		       (unsigned long)ins.arg_0, stat == 0 ? "ok" : "failed");
		libmem_dump_dataseg(proc);
#endif
#else
		stat = free_data(proc, ins.arg_0);
#endif
		break;
	case READ:
#if defined(MM_PAGING) && defined(MM64)
	{
		uint32_t value;
		if (ins.arg_0 >= PAGING_MAX_SYMTBL_SZ ||
		    ins.arg_2 >= sizeof(proc->regs) / sizeof(proc->regs[0]))
			break;
		if (ins.arg_0 < sizeof(proc->regs) / sizeof(proc->regs[0]) &&
		    proc->kernel_regions[ins.arg_0].rg_start != 0) {
#ifdef IODUMP
			printf("\tPID %d: read region %lu denied (kernel region)\n",
			       proc->pid, (unsigned long)ins.arg_0);
#endif
			stat = -1;
			break;
		}
		stat = libread(proc, ins.arg_0, ins.arg_1, &value);
		if (stat == 0)
			proc->regs[ins.arg_2] = value;
#ifdef IODUMP
		if (stat == 0)
			printf("\tPID %d: read region %lu offset %lu -> %u\n",
			       proc->pid, (unsigned long)ins.arg_0,
			       (unsigned long)ins.arg_1, value);
		else
			printf("\tPID %d: read region %lu offset %lu failed\n",
			       proc->pid, (unsigned long)ins.arg_0,
			       (unsigned long)ins.arg_1);
#endif
		break;
	}
#elif defined(MM_PAGING)
		stat = libread(proc, ins.arg_0, ins.arg_1, (uint32_t*) &ins.arg_2);
#else
		stat = read(proc, ins.arg_0, ins.arg_1, ins.arg_2);
#endif
		break;
	case WRITE:
#if defined(MM_PAGING) && defined(MM64)
		if (ins.arg_1 >= PAGING_MAX_SYMTBL_SZ ||
		    (ins.arg_1 < sizeof(proc->regs) / sizeof(proc->regs[0]) &&
		     proc->kernel_regions[ins.arg_1].rg_start != 0)) {
#ifdef IODUMP
			printf("\tPID %d: write to region %lu denied\n",
			       proc->pid, (unsigned long)ins.arg_1);
#endif
			stat = -1;
			break;
		}
		stat = libwrite(proc, ins.arg_0, ins.arg_1, ins.arg_2);
#ifdef IODUMP
		printf("\tPID %d: write %u to region %lu offset %lu %s\n",
		       proc->pid, (unsigned)(uint8_t)ins.arg_0,
		       (unsigned long)ins.arg_1, (unsigned long)ins.arg_2,
		       stat == 0 ? "ok" : "failed");
#endif
#elif defined(MM_PAGING)
		stat = libwrite(proc, ins.arg_0, ins.arg_1, ins.arg_2);
#else
		stat = write(proc, ins.arg_0, ins.arg_1, ins.arg_2);
#endif
		break;
	case SYSCALL:
#ifdef MM_PAGING
		/* Raw frame operations are reserved for internal memory calls. */
		if (ins.arg_0 == 17 &&
		    (ins.arg_1 == SYSMEM_IO_READ ||
		     ins.arg_1 == SYSMEM_IO_WRITE || ins.arg_1 == SYSMEM_SWP_OP)) {
			stat = -1;
			break;
		}
#endif
		stat = libsyscall(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
		break;
	default:
		stat = 1;
	}
	return stat;
}
