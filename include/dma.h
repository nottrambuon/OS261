/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * DMA Interface Header
 */

#ifndef __DMA_H__
#define __DMA_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declaration */
struct pcb_t;

/*
 * Initialize asynchronous DMA engine and worker queue
 */
int dma_async_init(void);

/*
 * Shutdown asynchronous DMA engine gracefully
 */
void dma_async_shutdown(void);

/*
 * Enqueue an asynchronous DMA transfer request (non-blocking for CPU)
 * caller: process control block
 * src_reg: source region index (symrgtbl or kernel_regions)
 * dst_reg: destination region index (symrgtbl or kernel_regions)
 * offset: starting byte offset within source and destination regions
 * length: number of bytes to copy
 */
int dma_enqueue_request(struct pcb_t *caller, uint32_t src_reg,
                      uint32_t dst_reg, uint32_t offset, uint32_t length);

/*
 * do_dma - perform DMA function directly via RTL DPI
 * caller: process control block
 * source: source physical bus address
 * destination: destination physical bus address
 * length: number of bytes to copy
 */
int do_dma(struct pcb_t *caller, uint64_t source, uint64_t destination, uint64_t length);

/*
 * dma_pending_count - number of DMA chunks of [proc] that are queued or
 * running. The DMA completion IRQ decrements it; the CPU must not let the
 * process touch memory (or exit) until it drops back to 0.
 */
int dma_pending_count(struct pcb_t *proc);

#ifdef __cplusplus
}
#endif

#endif /* __DMA_H__ */
