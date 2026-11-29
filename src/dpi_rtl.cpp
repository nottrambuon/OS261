/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * DPI RTL C++ interface to DMA RTL
 */

#include <verilated.h>
#include <verilated_vcd_c.h>
#include "Vdma_top.h"
#include "sysbus.h"
#include "dpi_rtl.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <pthread.h>

// Custom VCD writer using stdio (fwrite) to avoid POSIX write() symbol collision with cpu.c
class SafeVcdFile : public VerilatedVcdFile {
private:
    FILE* m_fp = nullptr;
public:
    bool open(const std::string& name) override {
        m_fp = std::fopen(name.c_str(), "wb");
        return m_fp != nullptr;
    }
    void close() override {
        if (m_fp) {
            std::fclose(m_fp);
            m_fp = nullptr;
        }
    }
    ssize_t write(const char* bufp, ssize_t len) override {
        if (!m_fp || len <= 0) return 0;
        return static_cast<ssize_t>(std::fwrite(bufp, 1, static_cast<size_t>(len), m_fp));
    }
};

// DMA RTL simulation structures
static Vdma_top* top = nullptr;
static VerilatedContext* context = nullptr;
static VerilatedVcdC* tracer = nullptr;
static SafeVcdFile* vcd_file = nullptr;

static bool is_tracing = false;
static uint64_t sim_time = 0;

/**
 * rtl_dma_init_simulation - Initialize the RTL simulation for DMA
 */
// The co-processor thread and a CPU issuing the first dma_memcpy may both
// try to initialize the model: serialize it so it is created exactly once.
static pthread_mutex_t rtl_init_lock = PTHREAD_MUTEX_INITIALIZER;

static int rtl_dma_init_locked(void);

extern "C" int rtl_dma_init_simulation(void) {
    pthread_mutex_lock(&rtl_init_lock);
    int rc = rtl_dma_init_locked();
    pthread_mutex_unlock(&rtl_init_lock);
    return rc;
}

static int rtl_dma_init_locked(void) {
    if (top) return 0;
    if (context) return 0;

    context = new VerilatedContext;
    const char* args[] = {};
    context->commandArgs(0, args);
    Vdma_top *model = new Vdma_top(context, "dma_top");

    vcd_file = new SafeVcdFile;
    tracer = new VerilatedVcdC(vcd_file);
    context->traceEverOn(true);
    model->trace(tracer, 99);
    tracer->open("rtl_trace.vcd");
    is_tracing = true;
    sim_time = 0;
    // Publish the model only once it is fully set up
    __atomic_store_n(&top, model, __ATOMIC_RELEASE);

    printf("Initialized dma_rtl simulation\n");
    return 0;
}

/**
 * rtl_dma_cleanup_simulation - Cleanup the RTL simulation for DMA
 */
extern "C" void rtl_dma_cleanup_simulation(void) {
    if (tracer) {
        tracer->close();
        delete tracer;
        tracer = nullptr;
    }
    if (vcd_file) {
        delete vcd_file;
        vcd_file = nullptr;
    }
    if (top) {
        delete top;
        top = nullptr;
    }
    if (context) {
        delete context;
        context = nullptr;
    }
    is_tracing = false;
    sim_time = 0;
    printf("Clean up dma_rtl simulation\n");
}

/**
 * dpi_rtl_dma_copy - Execute DMA copy using Verilator RTL
 * source: source memory offset
 * destination: destination memory offset
 * length: number of bytes to copy
 */
extern "C" int dpi_rtl_dma_copy(uint64_t source, uint64_t destination, uint64_t length) {
    if (!top) {
        printf("Cannot perform DMA copy: RTL simulation not initialized\n");
        return -1;
    }

    // Reset
    top->clk = 0;
    top->rst_n = 0;
    top->eval();
    top->clk ^= 1;
    top->eval();

    top->rst_n = 1;
    top->clk ^= 1;
    top->eval();
    top->clk ^= 1;
    top->eval();

    // Set descriptor
    top->desc_valid = 1;
    top->desc_data_0 = source;
    top->desc_data_1 = destination;
    top->desc_data_2 = length;
    top->desc_data_3 = 0;

    top->ch_enable = 1;
    top->ch_pause = 0;

    // Run simulation
    int cycle = 0;
    int max_cycles = 100000;

    while (cycle < max_cycles && !top->ch_done) {
        top->clk ^= 1;
        top->eval();

        if (is_tracing) {
            tracer->dump(sim_time);
            sim_time += 10;
        }

        cycle++;
    }

    // Keep clocking 2 full cycles with ch_enable still asserted so RTL triggers dma_done_callback()
    top->clk ^= 1;
    top->eval();
    top->clk ^= 1;
    top->eval();

    top->desc_valid = 0;
    top->ch_enable = 0;
    top->ch_pause = 0;

    return top->ch_done ? 0 : -1;
}

/**
 * dpi_rtl_dma_is_available - Check if RTL DMA is available
 */
extern "C" int dpi_rtl_dma_is_available(void) {
    return __atomic_load_n(&top, __ATOMIC_ACQUIRE) != nullptr;
}
