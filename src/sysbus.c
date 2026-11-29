/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * system bus - Bridges RTL DPI memory accesses to OS RAM or standalone bank
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>
#include "sysbus.h"
#include "os-mm.h"

// Maximum number of memory banks supported
#define MAX_MEMORY_BANKS 8

// Memory bank structure
typedef struct {
    uint8_t* data;
    size_t size;
    int initialized;
} memory_bank_t_struct;

// Array of memory banks (used in standalone dma_testbench mode)
static memory_bank_t_struct g_banks[MAX_MEMORY_BANKS] = {0};
static int g_bank_count = 0;

// Attached OS physical RAM (used when running inside OS simulator)
static struct memphy_struct *g_os_ram = NULL;

// Synchronization for DMA completion signaling
static pthread_mutex_t dma_irq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dma_irq_cond = PTHREAD_COND_INITIALIZER;
static volatile int g_dma_done_flag = 0;

// Attach OS physical RAM to system bus
void sysbus_attach_os_ram(struct memphy_struct *ram) {
    g_os_ram = ram;
}

// Initialize a memory bank with given size in bytes
memory_bank_t memory_bank_init(size_t size_bytes) {
    int free_slot = -1;
    for (int i = 0; i < MAX_MEMORY_BANKS; i++) {
        if (!g_banks[i].initialized) {
            free_slot = i;
            break;
        }
    }

    if (free_slot == -1) {
        printf("Maximum number of memory banks (%d) reached\n", MAX_MEMORY_BANKS);
        return MEMORY_BANK_INVALID;
    }

    if (size_bytes == 0) {
        printf("Invalid bank size: 0\n");
        return MEMORY_BANK_INVALID;
    }

    uint8_t* data = (uint8_t*)malloc(size_bytes);
    if (!data) {
        printf("Failed to allocate memory bank of %zu bytes\n", size_bytes);
        return MEMORY_BANK_INVALID;
    }

    memset(data, 0, size_bytes);
    g_banks[free_slot].data = data;
    g_banks[free_slot].size = size_bytes;
    g_banks[free_slot].initialized = 1;
    g_bank_count++;

    printf("Memory bank [%d] initialized: %zu bytes at address %p\n", free_slot, size_bytes, (void*)data);
    return free_slot;
}

// Cleanup memory bank
void memory_bank_cleanup(void) {
    for (int i = 0; i < MAX_MEMORY_BANKS; i++) {
        if (g_banks[i].initialized) {
            if (g_banks[i].data) {
                free(g_banks[i].data);
                g_banks[i].data = NULL;
            }
            g_banks[i].size = 0;
            g_banks[i].initialized = 0;
            g_bank_count--;
            printf("Memory bank [%d] cleaned up\n", i);
        }
    }
    g_os_ram = NULL;
}

int memory_bank_is_available(void) {
    for (int i = 0; i < MAX_MEMORY_BANKS; i++) {
        if (g_banks[i].initialized) {
            return 1;
        }
    }
    return 0;
}

// Get pointer to locate data at bus physical offset
void* memory_bank_get_ptr(uint64_t offset) {
    // 1. Standalone memory bank mode
    if (g_banks[0].initialized) {
        if (offset >= g_banks[0].size) {
            return NULL;
        }
        return g_banks[0].data + offset;
    }

    // 2. OS physical RAM mode
    if (g_os_ram != NULL && g_os_ram->storage != NULL) {
        if (offset >= (uint64_t)g_os_ram->maxsz) {
            return NULL;
        }
        return (void*)(g_os_ram->storage + offset);
    }

    return NULL;
}

// Get bank size in bytes
size_t memory_bank_get_size(void) {
    if (g_banks[0].initialized) {
        return g_banks[0].size;
    }
    if (g_os_ram != NULL) {
        return (size_t)g_os_ram->maxsz;
    }
    return 0;
}

#ifdef __cplusplus
extern "C" {
#endif

/**
 * DPI Callback: Called from RTL when DMA read access (32-bit word)
 */
int dpi_bank_read32_legacy(long long offset) {
    uint32_t data = 0;
    size_t max_sz = memory_bank_get_size();
    uint8_t* base_ptr = (uint8_t*)memory_bank_get_ptr(0);

    if (base_ptr == NULL || offset < 0 || (size_t)offset >= max_sz) {
        return 0;
    }

    size_t avail = max_sz - (size_t)offset;
    size_t to_read = (avail >= 4) ? 4 : avail;
    memcpy(&data, base_ptr + (size_t)offset, to_read);

    return (int)data;
}

/**
 * DPI Callback: Called from RTL when DMA write access (32-bit word)
 */
int dpi_bank_write32_legacy(long long offset, int value) {
    size_t max_sz = memory_bank_get_size();
    uint8_t* base_ptr = (uint8_t*)memory_bank_get_ptr(0);

    if (base_ptr == NULL || offset < 0 || (size_t)offset >= max_sz) {
        return -1;
    }

    size_t avail = max_sz - (size_t)offset;
    size_t to_write = (avail >= 4) ? 4 : avail;
    memcpy(base_ptr + (size_t)offset, &value, to_write);

    return 0;
}

/**
 * DPI Callback: Called from RTL when DMA transfer completes (ch_done posedge)
 */
void dma_done_callback(void) {
    pthread_mutex_lock(&dma_irq_lock);
    g_dma_done_flag = 1;
    pthread_cond_broadcast(&dma_irq_cond);
    pthread_mutex_unlock(&dma_irq_lock);

    printf("\t[DMA IRQ] Transfer completed (dma_done_callback triggered)\n");
    fflush(stdout);
}

#ifdef __cplusplus
}
#endif
