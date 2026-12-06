/* The AP's AE2 hold and start reach the AE2 core as work on its own thread, in order; only the system reset
 * holds it in place.
 *
 * A reset from the AP's thread races a TB the AE2 thread is still running, which stores the registers it holds to
 * env and so over the reset values.
 *
 * Mutation: call the work function in place in a6_ae2_hold (async branch) or in the start branch of
 * a6_ae2_control_write; the "nothing in place" assertions below must fail.
 *
 * SLICE hw/arm/s5l8950.c fn a6_cpu_reset_keep_lines a6_ae2_hold_cpu a6_ae2_hold_work a6_ae2_start_work a6_ae2_hold a6_unmap_ae2_firmware a6_map_ae2_firmware
 * SLICE hw/arm/s5l8950.c fn a6_ae2_control_write
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define A6_RAM_BASE 0x80000000ULL
#define A6_RAM_SIZE 0x40000000ULL
#define LOG_UNIMP 0
#define PSCI_OFF 0
#define PSCI_ON 1
#define NOT_HALTED 0
#define CPU(x) (x)
#define OBJECT(x) (x)
#define ARM_CPU(x) (x)
#define ARMCPU CPUState
#define RUN_ON_CPU_NULL ((run_on_cpu_data){0})
#define RUN_ON_CPU_HOST_INT(i) ((run_on_cpu_data){.host_int = (i)})
#define RUN_ON_CPU_HOST_PTR(p) ((run_on_cpu_data){.host_ptr = (p)})
#define qemu_log_mask(...) ((void)0)
typedef uint64_t hwaddr;
typedef struct {
    int unused;
} MemoryRegion;
typedef struct {
    unsigned halted, power_state;
    uint64_t pc;
    unsigned interrupt_request;
    struct {
        unsigned halt_reason, irq_line_state;
    } env;
} CPUState;
#define CPU_INTERRUPT_HARD 0x2
#define CPU_INTERRUPT_FIQ 0x10
static void cpu_interrupt(CPUState *c, unsigned mask)
{
    c->interrupt_request |= mask;
}
typedef struct {
    uint32_t ae2_regs[2048];
    CPUState *ae2_cpu;
    MemoryRegion ae2_mem, ae2_low_ram, ram;
    bool ae2_fw_mapped, ae2_wfi_seen;
    uint32_t ae2_pending, ae2_irq_enable, ae2_fiq_enable, ae2_host_pending;
    unsigned ae2_work_queued;
} S5L8950State;
typedef union {
    uint64_t host_int;
    void *host_ptr;
} run_on_cpu_data;
typedef void (*run_on_cpu_func)(CPUState *cpu, run_on_cpu_data data);
static unsigned resets;
static struct {
    run_on_cpu_func fn;
    CPUState *cpu;
    run_on_cpu_data data;
} queue[16];
static unsigned queued, ran;
static void async_run_on_cpu(CPUState *c, run_on_cpu_func fn, run_on_cpu_data d)
{
    queue[queued].fn = fn;
    queue[queued].cpu = c;
    queue[queued++].data = d;
}
static void drain(void)
{
    while (ran < queued) {
        queue[ran].fn(queue[ran].cpu, queue[ran].data);
        ran++;
    }
}
static void cpu_reset(CPUState *c)
{
    resets++;
    c->halted = 1;
    c->pc = 0xdead;
    c->interrupt_request = c->env.irq_line_state = 0;  /* as cpu_common_reset and the env reset do */
}
static void cpu_set_pc(CPUState *c, uint64_t pc)
{
    c->pc = pc;
}
static void error_report(const char *s)
{
}
static void object_unparent(void *p)
{
}
static void memory_region_del_subregion(MemoryRegion *a, MemoryRegion *b)
{
}
static void memory_region_init_alias(MemoryRegion *a, void *b, const char *name,
                                     MemoryRegion *ram, uint64_t off,
                                     uint64_t size)
{
}
static void memory_region_add_subregion(MemoryRegion *a, uint64_t off,
                                        MemoryRegion *b)
{
}
static void a6_ae2_irq_update(S5L8950State *s)
{
}
static void a6_irq(S5L8950State *s, int n, int level)
{
}
/* the WFI tick restarts at a start */
static unsigned unparks;
static void a6_ae2_wfi_unpark(S5L8950State *s)
{
    unparks++;
}
#include "slice.h"
int main(void)
{
    CPUState ae2 = {.power_state = PSCI_ON, .pc = 0x1234};
    S5L8950State s = {.ae2_cpu = &ae2};
    /* Start: remap now, reset on the core's thread, PC passed in */
    s.ae2_regs[2] = 0x80b88000;
    a6_ae2_control_write(&s, 4, 3, 4);
    assert(s.ae2_fw_mapped && !resets && ae2.pc == 0x1234 && queued == 1 && s.ae2_work_queued == 1);
    drain();
    assert(!s.ae2_work_queued);
    assert(resets == 1 && ae2.pc == 0 && ae2.power_state == PSCI_ON && !ae2.halted && unparks == 1);
    /* Hold: the core is untouched until its thread runs the work; the device state is the caller's */
    s.ae2_pending = 5;
    a6_ae2_control_write(&s, 4, 0, 4);
    assert(resets == 1 && ae2.power_state == PSCI_ON && !ae2.halted && !s.ae2_pending && s.ae2_work_queued == 1);
    drain();
    assert(!s.ae2_work_queued);
    assert(resets == 2 && ae2.power_state == PSCI_OFF && ae2.halted);
    /* Hold then start with nothing run between: FIFO, the start wins */
    a6_ae2_control_write(&s, 4, 0, 4);
    a6_ae2_control_write(&s, 4, 3, 4);
    drain();
    assert(resets == 4 && ae2.power_state == PSCI_ON && !ae2.halted && ae2.pc == 0);
    /* The AP rings AE2's doorbell between the start write and the queued reset: the reset keeps the IRQ line. */
    a6_ae2_control_write(&s, 4, 0, 4);
    a6_ae2_control_write(&s, 4, 3, 4);
    ae2.env.irq_line_state |= CPU_INTERRUPT_HARD;
    cpu_interrupt(&ae2, CPU_INTERRUPT_HARD);
    drain();
    assert(resets == 6 && ae2.power_state == PSCI_ON && (ae2.env.irq_line_state & CPU_INTERRUPT_HARD) &&
           (ae2.interrupt_request & CPU_INTERRUPT_HARD));
    ae2.env.irq_line_state = ae2.interrupt_request = 0;
    /* The system reset holds in place */
    a6_ae2_hold(&s, false);
    assert(resets == 7 && ae2.power_state == PSCI_OFF && ae2.halted && queued == ran && !s.ae2_work_queued);
    puts("PASS: AE2 hold and start from the AP are queued work in order; the system reset holds in place");
}
