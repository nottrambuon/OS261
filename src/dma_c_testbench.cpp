/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * DMA C++ Testbench & Asynchronous Co-Processor Engine
 */

/**
 * Build modes:
 *   DMA_MAIN=1 - Build as standalone executable with main()
 *   DMA_MAIN=0 - Build as library module integrated into OS kernel
 */

#ifndef DMA_MAIN
#define DMA_MAIN 0
#endif

#include "sysbus.h"
#include "dpi_rtl.h"
#include "dma.h"
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cstdbool>
#include <pthread.h>
#include <queue>

// Generated DPI functions from RTL
#include <verilated.h>
#include <verilated_vcd_c.h>
#include "Vdma_top.h"
#include "Vdma_top__Dpi.h"

extern "C" {
#include "common.h"
#include "os-mm.h"
#include "mm64.h"
}

// Mutex protecting the DMA request queue shared by CPUs and the DMA worker.
// It is held only for short queue operations, never while the RTL runs,
// so a CPU submitting a request is not blocked by a transfer in progress.
static pthread_mutex_t dma_channel_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dma_queue_cond = PTHREAD_COND_INITIALIZER;
// Serializes use of the single RTL DMA model (worker thread / do_dma)
static pthread_mutex_t dma_rtl_lock = PTHREAD_MUTEX_INITIALIZER;

struct dma_req_t {
    uint32_t pid;
    uint64_t src_pa;
    uint64_t dst_pa;
    uint64_t length;
    int *pending;      // &pcb->dma_pending, decremented by the completion IRQ
};

extern "C" int dma_pending_count(struct pcb_t *proc) {
    if (proc == NULL)
        return 0;
    return __atomic_load_n(&proc->dma_pending, __ATOMIC_ACQUIRE);
}

static std::queue<dma_req_t> g_dma_queue;
static bool g_dma_running = false;
static bool g_dma_worker_started = false;
static pthread_t g_dma_worker_tid;

/*
 * Helper: Resolve a region ID (either user symrgtbl or kernel_regions)
 * and offset to a virtual address and root page table.
 */
static int resolve_dma_region(struct pcb_t *caller, uint32_t reg_id,
                              uint32_t offset, uint32_t length,
                              addr_t **out_root, addr_t *out_va) {
#ifdef MM64
    if (caller == NULL || caller->krnl == NULL)
        return -1;

    // dma_memcpy is issued by a user program: only user regions (symrgtbl)
    // may be named. Kernel regions are reached through copy_from_user /
    // copy_to_user, never directly, so DMA cannot bypass the user/kernel split.
    // Otherwise check user symbol region table (symrgtbl)
    if (caller->mm != NULL && reg_id < PAGING_MAX_SYMTBL_SZ) {
        const struct vm_rg_struct *ureg = &caller->mm->symrgtbl[reg_id];
        if (ureg->rg_start >= ureg->rg_end ||
            ureg->rg_end > (addr_t)KERNEL_BASE_ADDR)
            return -1;
        addr_t total_len = ureg->rg_end - ureg->rg_start;
        if ((addr_t)offset > total_len || (addr_t)length > total_len - (addr_t)offset)
            return -1;
        *out_root = caller->mm->pgd;
        *out_va = ureg->rg_start + (addr_t)offset;
        return (*out_root != NULL) ? 0 : -1;
    }
#else
    (void)caller; (void)reg_id; (void)offset; (void)length; (void)out_root; (void)out_va;
#endif
    return -1;
}

/*
 * Helper: Translate virtual address to physical bus address using TV4's mm64_translate
 */
static int translate_va_to_bus_pa(struct pcb_t *caller, addr_t *pgd_root, addr_t va,
                                  uint64_t *out_pa, int allow_fault) {
#if defined(MM64) && DMA_MAIN == 0   /* the standalone testbench has no MMU */
    struct mm_struct tmp_mm;
    memset(&tmp_mm, 0, sizeof(tmp_mm));
    tmp_mm.pgd = pgd_root;
    addr_t pa = 0;
    int rc;
    if (allow_fault && caller != NULL && caller->mm != NULL && pgd_root == caller->mm->pgd)
        rc = mm64_translate_user(caller, va, &pa);   // swap the page in if needed
    else
        rc = mm64_translate(&tmp_mm, va, &pa);
    if (rc != 0)
        return rc;
    *out_pa = (uint64_t)pa;
    return 0;
#else
    (void)caller; (void)pgd_root; (void)va; (void)out_pa; (void)allow_fault;
    return -1;
#endif
}

/*
 * dpi_dma_copy - perform DMA copy via Verilator RTL DPI
 * source: physical bus address of source
 * destination: physical bus address of destination
 * length: number of bytes to copy
 */
int dpi_dma_copy(struct pcb_t *caller, uint64_t src_offset, uint64_t dst_offset, uint64_t length) {
    if (length == 0)
        return 0;

    if (memory_bank_is_available()) {
        // Standalone testbench mode: populate test pattern in bank[0]
        uint8_t *psrc = (uint8_t *)memory_bank_get_ptr(src_offset);
        uint8_t *pdst = (uint8_t *)memory_bank_get_ptr(dst_offset);
        if (psrc == NULL || pdst == NULL) {
            printf("dpi_dma_copy: out of bounds in standalone bank\n");
            return -1;
        }
        uint64_t pattern_length = (length <= 255) ? length : 255;
        for (uint64_t i = 0; i < length; i++) {
            psrc[i] = (uint8_t)((i % pattern_length) + 1);
        }
        printf("dpi_dma_copy [standalone]: src=0x%llx, dst=0x%llx, len=%llu\n",
               (unsigned long long)src_offset,
               (unsigned long long)dst_offset,
               (unsigned long long)length);
        return dpi_rtl_dma_copy(src_offset, dst_offset, length);
    }

    // OS Integrated Mode: attach OS RAM to system bus and drive RTL DMA
    if (caller != NULL && caller->krnl != NULL && caller->krnl->mram != NULL) {
        sysbus_attach_os_ram(caller->krnl->mram);
    }

    uint8_t *psrc = (uint8_t *)memory_bank_get_ptr(src_offset);
    uint8_t *pdst = (uint8_t *)memory_bank_get_ptr(dst_offset);
    if (psrc == NULL || pdst == NULL) {
        printf("\t[DMA ERROR] Invalid physical bus address: src_pa=0x%llx, dst_pa=0x%llx\n",
               (unsigned long long)src_offset, (unsigned long long)dst_offset);
        return -1;
    }

    // RTL DMA transfers 32-bit (4-byte) words per bus cycle; preserve trailing unaligned bytes
    // if length is not a multiple of 4 to avoid overwriting adjacent RAM bytes.
    uint64_t aligned_len = length & ~3ULL;
    uint64_t tail_bytes = length & 3ULL;
    uint8_t tail_buf[4] = {0};

    if (tail_bytes > 0) {
        memcpy(tail_buf, psrc + aligned_len, (size_t)tail_bytes);
    }

    int result = 0;
    if (aligned_len > 0) {
        result = dpi_rtl_dma_copy(src_offset, dst_offset, aligned_len);
    }

    if (result == 0 && tail_bytes > 0) {
        // For sub-word remainder (< 4 bytes), handle via RTL or byte-masked update
        if (aligned_len == 0) {
            // Ensure at least one RTL transaction runs so dma_done_callback & VCD trace fire
            uint8_t saved_dst[4] = {0};
            memcpy(saved_dst, pdst, 4);
            result = dpi_rtl_dma_copy(src_offset, dst_offset, tail_bytes);
            if (result == 0) {
                memcpy(pdst, tail_buf, (size_t)tail_bytes);
                memcpy(pdst + tail_bytes, saved_dst + tail_bytes, (size_t)(4 - tail_bytes));
            }
        } else {
            memcpy(pdst + aligned_len, tail_buf, (size_t)tail_bytes);
        }
    }

    return result;
}

/*
 * do_dma - synchronous entry point for executing a single physical DMA transfer
 */
extern "C" int do_dma(struct pcb_t *caller, uint64_t source, uint64_t destination, uint64_t length) {
    pthread_mutex_lock(&dma_rtl_lock);
    int rc = dpi_dma_copy(caller, source, destination, length);
    pthread_mutex_unlock(&dma_rtl_lock);
    return rc;
}

/*
 * Background Co-Processor DMA Worker Thread
 * Continuously dequeues DMA descriptors submitted by CPUs and drives the Verilator RTL chip
 * asynchronously in parallel with CPU execution.
 */
static void *dma_worker_loop(void *arg) {
    (void)arg;
    while (true) {
        pthread_mutex_lock(&dma_channel_lock);
        while (g_dma_queue.empty() && g_dma_running) {
            pthread_cond_wait(&dma_queue_cond, &dma_channel_lock);
        }
        if (!g_dma_running && g_dma_queue.empty()) {
            pthread_mutex_unlock(&dma_channel_lock);
            break;
        }
        dma_req_t req = g_dma_queue.front();
        g_dma_queue.pop();
        // Release the queue before driving the hardware: CPUs can keep
        // submitting requests while this transfer runs
        pthread_mutex_unlock(&dma_channel_lock);

        printf("\t[DMA Co-Processor] Processing async transfer for PID %u: src_pa=0x%llx -> dst_pa=0x%llx (%llu bytes)\n",
               req.pid,
               (unsigned long long)req.src_pa,
               (unsigned long long)req.dst_pa,
               (unsigned long long)req.length);
        fflush(stdout);

        pthread_mutex_lock(&dma_rtl_lock);
        int rc = dpi_dma_copy(NULL, req.src_pa, req.dst_pa, req.length);
        pthread_mutex_unlock(&dma_rtl_lock);
        if (rc != 0) {
            printf("\t[DMA Co-Processor] Transfer failed for PID %u (rc=%d)\n", req.pid, rc);
        }

        // Completion IRQ handling: the transfer is over (done or failed),
        // release the process waiting on it
        if (req.pending != NULL) {
            int left = __atomic_sub_fetch(req.pending, 1, __ATOMIC_ACQ_REL);
            printf("\t[DMA IRQ] PID %u chunk done, %d chunk(s) still pending\n", req.pid, left);
            fflush(stdout);
        }
    }
    return NULL;
}

extern "C" int dma_async_init(void) {
    pthread_mutex_lock(&dma_channel_lock);
    if (!g_dma_worker_started) {
        g_dma_running = true;
        if (pthread_create(&g_dma_worker_tid, NULL, dma_worker_loop, NULL) == 0) {
            g_dma_worker_started = true;
        } else {
            g_dma_running = false;
            pthread_mutex_unlock(&dma_channel_lock);
            return -1;
        }
    }
    pthread_mutex_unlock(&dma_channel_lock);
    return 0;
}

extern "C" void dma_async_shutdown(void) {
    pthread_mutex_lock(&dma_channel_lock);
    if (g_dma_worker_started) {
        g_dma_running = false;
        pthread_cond_broadcast(&dma_queue_cond);
        pthread_mutex_unlock(&dma_channel_lock);
        pthread_join(g_dma_worker_tid, NULL);
        pthread_mutex_lock(&dma_channel_lock);
        g_dma_worker_started = false;
    }
    pthread_mutex_unlock(&dma_channel_lock);
}

/*
 * dma_enqueue_request - Called by CPU when executing `dma_memcpy` instruction.
 * Translates virtual source/destination addresses via MMU (mm64_translate) into
 * contiguous physical chunks, enqueues descriptors to the DMA co-processor,
 * and returns immediately so the CPU continues executing without blocking.
 */
extern "C" int dma_enqueue_request(struct pcb_t *caller, uint32_t src_reg,
                                   uint32_t dst_reg, uint32_t offset, uint32_t length) {
    if (caller == NULL || caller->krnl == NULL || caller->krnl->mram == NULL)
        return -1;
    if (length == 0)
        return 0;

    // Lazy init if co_processor thread hasn't started worker yet
    if (!dpi_rtl_dma_is_available()) {
        if (rtl_dma_init_simulation() != 0)
            return -1;
    }
    dma_async_init();

    addr_t *src_root = NULL;
    addr_t *dst_root = NULL;
    addr_t src_va = 0;
    addr_t dst_va = 0;

    if (resolve_dma_region(caller, src_reg, offset, length, &src_root, &src_va) != 0 ||
        resolve_dma_region(caller, dst_reg, offset, length, &dst_root, &dst_va) != 0) {
        printf("\t[DMA ERROR] PID %u: invalid DMA region/offset (src=%u, dst=%u, off=%u, len=%u)\n",
               caller->pid, src_reg, dst_reg, offset, length);
        return -1;
    }

    // Bind OS physical RAM to system bus
    sysbus_attach_os_ram(caller->krnl->mram);

    // Split transfer at 4KB page boundaries because virtual pages may map to
    // non-contiguous physical frames in RAM.
    uint32_t done = 0;
    std::queue<dma_req_t> local_chunks;

    while (done < length) {
        addr_t cur_src_va = src_va + done;
        addr_t cur_dst_va = dst_va + done;

        addr_t src_page_rem = PAGING64_PAGESZ - (cur_src_va & (PAGING64_PAGESZ - 1));
        addr_t dst_page_rem = PAGING64_PAGESZ - (cur_dst_va & (PAGING64_PAGESZ - 1));
        addr_t chunk = length - done;
        if (chunk > src_page_rem) chunk = src_page_rem;
        if (chunk > dst_page_rem) chunk = dst_page_rem;

        uint64_t src_pa = 0;
        uint64_t dst_pa = 0;
        if (translate_va_to_bus_pa(caller, src_root, cur_src_va, &src_pa, 1) != 0 ||
            translate_va_to_bus_pa(caller, dst_root, cur_dst_va, &dst_pa, 1) != 0) {
            printf("\t[DMA ERROR] PID %u: page translation failed at offset %u\n",
                   caller->pid, offset + done);
            return -1;
        }

        if (src_pa + chunk > (uint64_t)caller->krnl->mram->maxsz ||
            dst_pa + chunk > (uint64_t)caller->krnl->mram->maxsz) {
            return -1;
        }

        dma_req_t item;
        item.pid = caller->pid;
        item.src_pa = src_pa;
        item.dst_pa = dst_pa;
        item.length = (uint64_t)chunk;
        item.pending = &caller->dma_pending;
        local_chunks.push(item);

        done += (uint32_t)chunk;
    }

    // Swapping a later page in may have evicted an earlier one: every chunk
    // must still map to the frame recorded above (no fault allowed now).
    // While the transfer is pending the process cannot run memory
    // instructions, so these frames stay pinned until the IRQ.
    {
        std::queue<dma_req_t> check = local_chunks;
        uint32_t off = 0;
        while (!check.empty()) {
            dma_req_t c = check.front();
            check.pop();
            uint64_t spa = 0, dpa = 0;
            if (translate_va_to_bus_pa(caller, src_root, src_va + off, &spa, 0) != 0 ||
                translate_va_to_bus_pa(caller, dst_root, dst_va + off, &dpa, 0) != 0 ||
                spa != c.src_pa || dpa != c.dst_pa) {
                printf("\t[DMA ERROR] PID %u: not enough RAM to keep all DMA pages resident\n",
                       caller->pid);
                return -1;
            }
            off += (uint32_t)c.length;
        }
    }

    // Enqueue all translated physical descriptors into the shared DMA channel
    pthread_mutex_lock(&dma_channel_lock);
    __atomic_add_fetch(&caller->dma_pending, (int)local_chunks.size(), __ATOMIC_ACQ_REL);
    while (!local_chunks.empty()) {
        g_dma_queue.push(local_chunks.front());
        local_chunks.pop();
    }
    printf("\t[CPU -> DMA] PID %u queued async dma_memcpy (src_reg=%u, dst_reg=%u, off=%u, len=%u) -> CPU continues\n",
           caller->pid, src_reg, dst_reg, offset, length);
    fflush(stdout);
    pthread_cond_signal(&dma_queue_cond);
    pthread_mutex_unlock(&dma_channel_lock);

    return 0;
}

#if DMA_MAIN == 1
/* main function for independent standalone dma_testbench build
 * [Usage]: ./dma_testbench [source_offset] [destination_offset] [length]
 */
int main(int argc, char** argv) {
    uint64_t source = 0x1000;
    uint64_t destination = 0x2000;
    uint64_t length = 512;

    if (argc >= 4) {
        source = strtoull(argv[1], NULL, 0);
        destination = strtoull(argv[2], NULL, 0);
        length = strtoull(argv[3], NULL, 0);
    }

    printf("Running dma_testbench source=0x%llx, destination=0x%llx, length=%llu\n",
           (unsigned long long)source, (unsigned long long)destination, (unsigned long long)length);

    memory_bank_init(1024 * 1024);

    if (rtl_dma_init_simulation() != 0) {
        printf("Cannot initialize RTL simulation\n");
        return 1;
    }

    struct pcb_t *caller = (struct pcb_t *)calloc(1, sizeof(struct pcb_t));
    caller->krnl = (struct krnl_t *)calloc(1, sizeof(struct krnl_t));
    caller->krnl->mm = (struct mm_struct *)calloc(1, sizeof(struct mm_struct));
    caller->krnl->mram = (struct memphy_struct *)calloc(1, sizeof(struct memphy_struct));
    caller->krnl->active_mswp = (struct memphy_struct *)calloc(1, sizeof(struct memphy_struct));
    caller->mm = caller->krnl->mm;
    caller->pid = 0;

    int result = do_dma(caller, source, destination, length);

    rtl_dma_cleanup_simulation();
    memory_bank_cleanup();
    free(caller->krnl->active_mswp);
    free(caller->krnl->mram);
    free(caller->krnl->mm);
    free(caller->krnl);
    free(caller);

    return result;
}
#endif
