#include <stdint.h>
#include <stdio.h>
#include "xil_cache.h"
#include "xil_exception.h"
#include "xil_io.h"
#include "xparameters.h"
#include "xil_misc_psreset_api.h"
#include "core2.h"
#include "core1_console.h"
#include "sleep.h"
#include "scheduler.h"
#include "memorymap.h"
#include "sdk_smp_lock.h"
#include "l2_maint.h"
#include "card_pool.h"
#include "surface_allocator.h"
#include "sdk_mailbox.h"
#include "sdk_image_stream.h"
#include "sdk_core1_reclaim.h"
#include "zzm_minigl_host.h"
#include "zzm_loader.h"
#include "zzm_runtime.h"
#include "zzapp_runtime.h"
#include "zzapp_debug.h"
#include "cpu_tls.h"
#include "zzapp_state.h"
#include "interrupt.h"
#include "zzapp_services.h"

#ifndef ZZAPP_SVC_PROBES
#define ZZAPP_SVC_PROBES 0
#endif
#define A9_CPU_RST_CTRL		(XSLCR_BASEADDR + 0x244)
#define A9_RST1_MASK 		0x00000002
#define A9_CLKSTOP1_MASK	0x00000020

#define XSLCR_LOCK_ADDR		(XSLCR_BASEADDR + 0x4)
#define XSLCR_LOCK_CODE		0x0000767B

uint16_t arm_app_output_event_serial = 0;
uint16_t arm_app_output_event_code = 0;
char arm_app_output_event_ack = 0;
uint16_t arm_app_output_events_blocking = 0;
uint16_t arm_app_output_putchar_to_events = 0;
uint16_t arm_app_input_event_serial = 0;
uint16_t arm_app_input_event_code = 0;
char arm_app_input_event_ack = 0;

uint32_t arm_app_output_events_timeout = 100000;

volatile struct ZZ9K_ENV arm_run_env;

volatile struct ZZ9K_ENV* arm_app_get_run_env() {
	return &arm_run_env;
}

void arm_app_put_event_code(uint16_t code) {
	arm_app_output_event_code = code;
	arm_app_output_event_ack = 0;
	arm_app_output_event_serial++;
}

char arm_app_output_event_acked() {
	return arm_app_output_event_ack;
}

void arm_app_set_output_events_blocking(char blocking) {
	arm_app_output_events_blocking = blocking;
}

void arm_app_set_output_putchar_to_events(char putchar_enabled) {
	arm_app_output_putchar_to_events = putchar_enabled;
}

uint16_t arm_app_get_event_serial() {
	return arm_app_input_event_serial;
}

uint16_t arm_app_get_event_code() {
	arm_app_input_event_ack = 1;
	return arm_app_input_event_code;
}

int __attribute__ ((visibility ("default"))) _putchar(char c) {
	if (arm_app_output_putchar_to_events) {
		if (arm_app_output_events_blocking) {
			for (uint32_t i = 0; i < arm_app_output_events_timeout; i++) {
				usleep(1);
				if (arm_app_output_event_ack)
					break;
			}
		}
		arm_app_put_event_code(c);
	}
	return putchar(c);
}

//void DataAbort_InterruptHandler(void *InstancePtr);

volatile void (*core1_trampoline)(volatile struct ZZ9K_ENV* env);
volatile int core2_execute = 0;

void core1_loop();  /* forward decl: core1_entry branches into this C body */
void core1_entry(void);  /* naked reset stub: 0xFFFFFFF0 points here; sets SP then branches to core1_loop */

struct core_fault_slot core1_fault __attribute__((aligned(32))) = { CORE_FAULT_NONE, {0} };

/* Saved by the BSP vectors (asm_vectors.S) before the handler runs. */
extern u32 DataAbortAddr;
extern u32 PrefetchAbortAddr;

extern void zzapp_core1_vectors(void);

/* Core 1 owns its GIC CPU interface. Read the acknowledged interrupt ID here
 * so the exception return path advances scheduler time only for its timer. */
uint32_t zzapp_kernel_irq_dispatch(void)
{
	XScuGic *intc = interrupt_get_intc();
	uint32_t full_id = XScuGic_CPUReadReg(intc, XSCUGIC_INT_ACK_OFFSET);
	uint32_t interrupt_id = full_id & XSCUGIC_ACK_INTID_MASK;

	if (interrupt_id < XSCUGIC_MAX_NUM_INTR_INPUTS) {
		XScuGic_VectorTableEntry *entry =
			&intc->Config->HandlerTable[interrupt_id];

		entry->Handler(entry->CallBackRef);
	}
	XScuGic_CPUWriteReg(intc, XSCUGIC_EOI_OFFSET, full_id);
	return interrupt_id == XPAR_PS7_SCUTIMER_0_INTR ?
		ZZAPP_KERNEL_DISPATCH_TICK : ZZAPP_KERNEL_DISPATCH_INTERRUPT;
}
extern u32 UndefinedExceptionAddr;

/* The interrupted code's lr and sp: switch to its mode (SPSR) to read the
 * banked registers, then come back. User and System share a bank. */
static int read_interrupted_lr_sp(uint32_t *lr, uint32_t *sp)
{
	uint32_t spsr;
	uint32_t mode;

	__asm__ __volatile__("mrs %0, spsr" : "=r"(spsr));
	mode = spsr & 0x1fU;
	if (mode == 0x10U || mode == 0x1fU) {
		__asm__ __volatile__(
			"mrs r12, cpsr\n\t"
			"cps #0x1f\n\t"
			"mov %0, lr\n\t"
			"mov %1, sp\n\t"
			"msr cpsr_c, r12\n\t"
			: "=&r"(*lr), "=&r"(*sp) : : "r12", "lr", "memory");
		return 1;
	}
	if (mode == 0x13U) {
		__asm__ __volatile__(
			"mrs r12, cpsr\n\t"
			"cps #0x13\n\t"
			"mov %0, lr\n\t"
			"mov %1, sp\n\t"
			"msr cpsr_c, r12\n\t"
			: "=&r"(*lr), "=&r"(*sp) : : "r12", "lr", "memory");
		return 1;
	}
	return 0;
}

/* Where the fault happened: the faulting instruction (map it with the
 * build's symbols.txt), the abort address and status registers, and the
 * interrupted code's lr, sp and top stack words, whose code addresses
 * give the callers. The vector table is shared, so this runs for a fault
 * on either core. */
static void print_fault_detail(uint32_t code)
{
	uint32_t cpu;
	uint32_t status;
	uint32_t addr;
	uint32_t lr;
	uint32_t sp;

	__asm__ __volatile__("mrc p15, 0, %0, c0, c0, 5" : "=r"(cpu));
	cpu &= 3U;
	if (cpu == 0U)
		core1_console_flush_sync();
	if (code == CORE_FAULT_DATA_ABORT) {
		__asm__ __volatile__("mrc p15, 0, %0, c5, c0, 0" : "=r"(status));
		__asm__ __volatile__("mrc p15, 0, %0, c6, c0, 0" : "=r"(addr));
		printf("[fault] cpu%lu pc=%08lx dfar=%08lx dfsr=%08lx\n",
		       (unsigned long)cpu, (unsigned long)DataAbortAddr,
		       (unsigned long)addr, (unsigned long)status);
	} else if (code == CORE_FAULT_PREFETCH_ABORT) {
		__asm__ __volatile__("mrc p15, 0, %0, c5, c0, 1" : "=r"(status));
		__asm__ __volatile__("mrc p15, 0, %0, c6, c0, 2" : "=r"(addr));
		printf("[fault] cpu%lu pc=%08lx ifar=%08lx ifsr=%08lx\n",
		       (unsigned long)cpu, (unsigned long)PrefetchAbortAddr,
		       (unsigned long)addr, (unsigned long)status);
	} else if (code == CORE_FAULT_UNDEF) {
		printf("[fault] cpu%lu pc=%08lx\n", (unsigned long)cpu,
		       (unsigned long)UndefinedExceptionAddr);
	} else {
		return;
	}
	if (!read_interrupted_lr_sp(&lr, &sp))
		return;
	printf("[fault] lr=%08lx sp=%08lx\n", (unsigned long)lr,
	       (unsigned long)sp);
	/* 512 bytes: past a NEON-heavy frame (callee-saved d8-d15 plus
	 * spills) to the caller's return address. Only an aligned sp with
	 * that much DDR above it is read: a corrupt sp would abort again
	 * inside this handler. */
	if ((sp & 3U) == 0U && sp >= 0x00100000U &&
	    sp <= 0x40000000U - 512U) {
		const volatile uint32_t *stack =
			(const volatile uint32_t *)(uintptr_t)sp;
		unsigned i;

		for (i = 0U; i < 128U; i += 8U)
			printf("[fault] %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n",
			       (unsigned long)stack[i], (unsigned long)stack[i + 1U],
			       (unsigned long)stack[i + 2U], (unsigned long)stack[i + 3U],
			       (unsigned long)stack[i + 4U], (unsigned long)stack[i + 5U],
			       (unsigned long)stack[i + 6U], (unsigned long)stack[i + 7U]);
	}
}

static void recover_app_fault_locks(void)
{
	/*
	 * An app fault can only orphan locks held by its own core-1 API call.
	 * The kernel lock excludes every other core-1 thread from firmware while
	 * that call runs, and the owner-checked resets leave a core-0 owner alone.
	 */
	sdk_smp_lock_reset_malloc_if_owned();
	sdk_smp_lock_reset_if_owned(&card_pool.lock);
}

static void record_fault(uint32_t code, const char *name)
{
	/*
	 * Free the cross-core malloc lock immediately if core 1 (this core) is
	 * its owner. Decompress (zlib/LZMA) runs on core 1 and calls malloc, so
	 * a fault here can strike mid-critical-section, i.e. while this core
	 * holds g_malloc_lock. Doing this as early as possible narrows the
	 * window where core 0 could still observe (and spin forever on) an
	 * orphaned lock before core1_cold_restart's unconditional reset runs.
	 * Owner-checked: if core 1 faulted merely spinning to acquire, core 0
	 * may legitimately hold the lock, and this must not free it out from
	 * under core 0.
	 */
	sdk_smp_lock_reset_malloc_if_owned();
	/* Same for the card pool lock: WebM and WebP decodes on this core
	 * allocate arena regions from the pool. */
	sdk_smp_lock_reset_if_owned(&card_pool.lock);
	zzm_loader_reset_session_lock_if_owned();
	sdk_image_stream_reset_locks_if_owned();

	taskq_shared_t *sh = scheduler_shared();
	int slot = sh->core1_current_slot;

	core1_fault.code = code;
	Xil_DCacheFlushRange((INTPTR)&core1_fault, sizeof(core1_fault));
	printf("%s: arm_exception_handler()!\n", name);
	print_fault_detail(code);

	if (sh->minigl_in_flight) {
		/* Never call module code on the faulting stack. */
		zzm_minigl_on_core1_fault();
		sh->minigl_in_flight = 0;
	}

	if (slot >= 0) {
		/*
		 * Core 1 faulted while running a dual-core scheduler task. Don't hang
		 * the card: mark the in-flight slot FAILED so core 0 posts an error
		 * completion (the Amiga falls back to software crypto), record the
		 * fault code, and request a cold restart. core 0's harvest maps every
		 * FAILED task to SDK_STATUS_INTERNAL_ERROR, so the status passed here
		 * is unused. Then park on WFE until core 0 resets us back into
		 * core1_loop (core1_cold_restart).
		 */
		taskq_fail(&sh->queue, slot, 0);
		sh->core1_current_slot = -1;
		sh->core1_fault_code = code;
		sh->core1_restart_request = 1;
		Xil_DCacheFlushRange((INTPTR)sh, sizeof(*sh));
		__asm__ __volatile__("dsb" ::: "memory");
		for (;;) {
			__asm__ __volatile__("wfe" ::: "memory");
			/* Lets core 0's cold restart collect this core's dirty L1
			 * lines (the fault may have left heap state in them). */
			scheduler_core1_park_if_requested();
		}
	}

	/*
	 * Legacy surface-coprocessor path (no scheduler task in flight): hang until
	 * core 0 notices core1_fault.code and resets the core.
	 */
	while (1) {
	}
}

/*
 * Ask an idle (or fault-parked) core 1 to write back its L1 D-cache and park
 * before it is held in reset. A core in reset with its clock stopped cannot
 * be snooped, so its dirty lines would be lost: the reclaim below would then
 * free() decoder blocks against stale heap metadata (a FLAC/Vorbis stream at
 * an Amiga warm reset took core 0 down with a data abort exactly so). A core
 * stuck mid-task never answers; the bounded wait then resets it anyway.
 * Its last dirty L1 updates can be lost in that best-effort path, including
 * detach pointers. Staged retirement and reconciliation do not guarantee
 * recovery from arbitrarily lost stores. Do not run teardown before the
 * reset: a worker that missed the park may still be writing shared state.
 */
#define CORE1_PARK_SPINS 1000U   /* x 10 us */
/* CPU1 CoreSight debug block (Zynq TRM memory map), program counter sampling
 * register (Cortex-A9 TRM DBGPCSR, c33).  Reads need no debug unlock. */
#define CORE1_DBGPCSR 0xF8892084U

static void core1_park_for_reset(void)
{
	taskq_shared_t *sh = scheduler_shared();
	uint32_t spins;

	if (!sh->core1_alive)
		return;
	sh->core1_parked = 0U;
	__atomic_store_n(&sh->core1_park_request, 1U, __ATOMIC_RELEASE);
	dsb();
	__asm__ __volatile__("sev" ::: "memory");
	for (spins = 0U; spins < CORE1_PARK_SPINS &&
	     !__atomic_load_n(&sh->core1_parked, __ATOMIC_ACQUIRE); spins++)
		usleep(10);
	if (!__atomic_load_n(&sh->core1_parked, __ATOMIC_ACQUIRE)) {
		uint32_t pc[4];
		unsigned i;

		for (i = 0U; i < 4U; i++) {
			pc[i] = Xil_In32(CORE1_DBGPCSR);
			usleep(50);
		}
		printf("[core2] core 1 did not park before its restart "
		       "(pc samples %08lx %08lx %08lx %08lx)\n",
		       (unsigned long)pc[0], (unsigned long)pc[1],
		       (unsigned long)pc[2], (unsigned long)pc[3]);
		l2_maint_report("core 1 not parked");
	}
}

/*
 * Cold-restart core 1 by re-running the CPU1 reset sequence (XAPP1079), so it
 * re-enters core1_entry from its reset vector. Used by the dual-core scheduler
 * (scheduler_core0_poll) to recover a worker that faulted and parked. 0xFFFFFFF0
 * is re-pointed at core1_entry first in case the OCM word was disturbed.
 */
void core1_halt(void)
{
	uint32_t reg;

	core1_park_for_reset();
	Xil_Out32(XSLCR_UNLOCK_ADDR, XSLCR_UNLOCK_CODE);
	reg = Xil_In32(A9_CPU_RST_CTRL);
	reg |= A9_RST1_MASK;
	Xil_Out32(A9_CPU_RST_CTRL, reg);
	reg |= A9_CLKSTOP1_MASK;
	Xil_Out32(A9_CPU_RST_CTRL, reg);
	Xil_Out32(XSLCR_LOCK_ADDR, XSLCR_LOCK_CODE);
}

void core1_cold_restart(void)
{
	volatile uint32_t *core1_addr = (volatile uint32_t *) 0xFFFFFFF0;
	uint32_t RegVal;
	taskq_shared_t *sh = scheduler_shared();

	*core1_addr = (uint32_t) core1_entry;
	Xil_DCacheFlush();  /* the reset vector write must reach OCM before CPU1 reads it */
	core1_halt();
	/* CPU1 cannot finish any deferred SDK request after this point. */

	/*
	 * CPU1 is now held in reset with its clock stopped, i.e. provably
	 * halted and not concurrently touching any lock. Unconditionally free
	 * the cross-core malloc lock here, before CPU1 is released below, so
	 * the restarted core always finds it free -- whether or not core 1 was
	 * holding it (mid-malloc/free, e.g. inside zlib/LZMA decompress) when
	 * this restart was triggered. This single choke point covers both
	 * restart paths: the fault path (record_fault -> scheduler_core0_poll)
	 * and the quiesce-timeout path (scheduler_quiesce_for_reset).
	 */
	/* One order for every caller: locks, then contexts, then teardown,
	 * while CPU1 is still held in reset. */
	zzapp_recover_halted_core1();


	/*
	 * CPU1 is still halted and the malloc lock is now free. Poison decoder
	 * pointers before reclaiming their pool, then fail requests the halted
	 * worker could not complete.
	 */
	sdk_core1_reclaim_after_halt(&sh->queue);

	/* Halted: the restarted worker must not find the old park request. */
	sh->core1_park_request = 0U;
	sh->core1_parked = 0U;
	dsb();
	/* Core 1 is halted; the module host owns any active graphics abort. */
	zzm_minigl_abort_reset();
	zzapp_services_reclaim_halted_audio();
	/* Core 0 has no fence proof after halting core 1. RasterIX can continue
	 * reading DDR lists, so retain every MiniGL owner before discarding the
	 * module image. */
	zzm_runtime_quarantine_module(ZZM_MODULE_MINIGL);
	/* The module lifetime is quarantined before abandoning a torn fence
	 * publication from the halted producer. */
	sh->minigl_rix_fence_epoch = 0U;
	sh->minigl_rix_fence_sequence = 0U;
	sh->minigl_rix_fence_address = 0U;
	/* The app's GL binding points into the module image; forget it before
	 * zzm_loader_forget_core1_modules poisons that image. */
	zzapp_minigl_forget();
	/* Return launcher surfaces after stopping graphics and unhooking the
	 * module, so app teardown cannot enter its dead stack. */
	zzapp_on_core1_restart();
	/* Its module state died with core 1: reload it on the next acquire. */
	zzm_loader_forget_core1_modules();

	Xil_Out32(XSLCR_UNLOCK_ADDR, XSLCR_UNLOCK_CODE);
	RegVal = Xil_In32(A9_CPU_RST_CTRL);
	RegVal &= ~A9_RST1_MASK;
	Xil_Out32(A9_CPU_RST_CTRL, RegVal);
	RegVal &= ~A9_CLKSTOP1_MASK;
	Xil_Out32(A9_CPU_RST_CTRL, RegVal);
	Xil_Out32(XSLCR_LOCK_ADDR, XSLCR_LOCK_CODE);

	dmb();
	dsb();
	isb();
	asm("sev");
}

/*
 * SCHED_CORE1_TRACE (opt-in, off by default): raw UART1 (STDOUT_BASEADDRESS
 * 0xE0001000) byte output for core-1 bring-up diagnostics. Deliberately uses NO
 * libc, NO malloc, NO MMU and a trivial leaf-function stack frame, so it is
 * valid on core 1 before the MMU/D-cache are up and regardless of any heap/stack
 * corruption. SR @ 0x2C (TXFULL = 0x10), TX FIFO @ 0x30. Define SCHED_CORE1_TRACE
 * to re-enable the staged [c1] R0..R3 markers when diagnosing bring-up; the
 * production boot signal is the single "[sched] core 1 worker online" line.
 */
#ifdef SCHED_CORE1_TRACE
static void c1_trace(const char *s)
{
	volatile uint32_t *sr   = (volatile uint32_t *)(0xE0001000u + 0x2Cu);
	volatile uint32_t *fifo = (volatile uint32_t *)(0xE0001000u + 0x30u);
	while (*s) {
		while (*sr & 0x10u) { }          /* wait while TX FIFO full */
		*fifo = (uint32_t)(unsigned char)*s++;
	}
}
#define C1_TRACE(s) c1_trace(s)
#else
#define C1_TRACE(s) ((void)0)
#endif

/*
 * Core-1 reset entry. The CPU1 reset vector (0xFFFFFFF0) points here. This must
 * be NAKED: on Cortex-A9 reset the stack pointer is UNPREDICTABLE, so any
 * compiler-generated prologue would push registers to a garbage SP and fault
 * before a single instruction of C ran -- which is exactly what killed core 1
 * (no markers at all, even the raw-UART one). We set SP to the reserved core-1
 * stack in asm FIRST, with nothing on the stack yet, then branch into the C
 * body. `b` (not `bl`): core1_loop never returns.
 *
 * Basic asm only (naked functions do not reliably support extended asm); the
 * stack-top constant is single-sourced from memorymap.h via stringification.
 * SDK_CORE1_STACK_TOP must be a valid ARM `mov` immediate for this one insn.
 */
#define CORE1_STR2(x) #x
#define CORE1_STR(x)  CORE1_STR2(x)
__attribute__((naked, used)) void core1_entry(void)
{
	__asm__ volatile(
		"mov	sp, #" CORE1_STR(SDK_CORE1_STACK_TOP) "\n\t"
		"b	core1_loop\n\t");
}

/*
 * Core-1 exception state (VBAR + banked stacks). core1_entry set only the
 * current (Supervisor) SP and bypassed the BSP boot.S, which programs VBAR to
 * _vector_table (boot.S: mcr p15,0,rX,c12,c0,0) and sets up the banked IRQ/FIQ/
 * Abort/Undefined stacks. Two things are therefore missing on core 1:
 *   - VBAR: without it, a core-1 data/prefetch/undefined fault vectors through
 *     inherited reset state instead of _vector_table, so the registered
 *     handlers (arm_exception_handler_*) never run.
 *   - the banked exception stacks: the BSP vectors (asm_vectors.S) save state
 *     with `stmdb sp!` on the *faulting mode's* stack and run the C handler
 *     (record_fault -> printf) in that mode, so a garbage banked SP crashes the
 *     handler itself.
 * Either gap means record_fault() never fails the task / requests a restart, so
 * a faulting offloaded request hangs. Program both before core 1 runs any task.
 * 8 KiB per mode covers the vpushed FP context plus printf.
 */
#define CORE1_EXC_STACK_SZ 0x2000
static uint8_t core1_irq_stack[CORE1_EXC_STACK_SZ]   __attribute__((aligned(8), used));
static uint8_t core1_fiq_stack[CORE1_EXC_STACK_SZ]   __attribute__((aligned(8), used));
static uint8_t core1_abort_stack[CORE1_EXC_STACK_SZ] __attribute__((aligned(8), used));
static uint8_t core1_undef_stack[CORE1_EXC_STACK_SZ] __attribute__((aligned(8), used));

/*
 * Program core 1's private VBAR, then point each exception mode's banked SP at
 * its own stack and return to the entry mode. Naked with PC-relative literals
 * (`ldr ..., =sym`) so no value is carried across a mode switch -- FIQ banks
 * r8-r12, which would corrupt register operands. I+F are masked while switching;
 * the original CPSR is restored at the end. SCTLR.V is left at its reset default
 * (0 = normal vectors, same as the boot core), so VBAR is the vector base.
 */
__attribute__((naked, used)) static void core1_init_exception_state(void)
{
	__asm__ volatile(
		"ldr	r0, =zzapp_core1_vectors\n\t"
		"mcr	p15, 0, r0, c12, c0, 0\n\t"
		"mrs	r0, cpsr\n\t"
		"bic	r1, r0, #0x1f\n\t"
		"orr	r1, r1, #0xc0\n\t"                 /* mask I+F during switches */
		"orr	r2, r1, #0x12\n\t"                 /* IRQ mode  (0x12) */
		"msr	cpsr_c, r2\n\t"
		"ldr	sp, =(core1_irq_stack + "   CORE1_STR(CORE1_EXC_STACK_SZ) ")\n\t"
		"orr	r2, r1, #0x11\n\t"                 /* FIQ mode  (0x11) */
		"msr	cpsr_c, r2\n\t"
		"ldr	sp, =(core1_fiq_stack + "   CORE1_STR(CORE1_EXC_STACK_SZ) ")\n\t"
		"orr	r2, r1, #0x17\n\t"                 /* Abort mode (0x17) */
		"msr	cpsr_c, r2\n\t"
		"ldr	sp, =(core1_abort_stack + " CORE1_STR(CORE1_EXC_STACK_SZ) ")\n\t"
		"orr	r2, r1, #0x1b\n\t"                 /* Undefined  (0x1b) */
		"msr	cpsr_c, r2\n\t"
		"ldr	sp, =(core1_undef_stack + " CORE1_STR(CORE1_EXC_STACK_SZ) ")\n\t"
		"msr	cpsr_c, r0\n\t"                    /* back to entry mode */
		"bx	lr\n\t"
		".ltorg\n\t");
}

/* An app unwind leaves an abort/undefined handler, or the private-timer IRQ
 * handler, without returning through the BSP vector. Re-establish those
 * banked stacks before normal execution resumes, so abandoned exception
 * frames cannot accumulate until the 8 KiB stacks overflow. The caller is
 * done with whichever of these modes it entered from. */
__attribute__((naked, used)) void core1_reset_exception_stacks(void)
{
	__asm__ volatile(
		"mrs	r0, cpsr\n\t"
		"orr	r1, r0, #0xc0\n\t"
		"bic	r1, r1, #0x1f\n\t"
		"orr	r2, r1, #0x17\n\t"
		"msr	cpsr_c, r2\n\t"
		"ldr	sp, =(core1_abort_stack + " CORE1_STR(CORE1_EXC_STACK_SZ) ")\n\t"
		"orr	r2, r1, #0x1b\n\t"
		"msr	cpsr_c, r2\n\t"
		"ldr	sp, =(core1_undef_stack + " CORE1_STR(CORE1_EXC_STACK_SZ) ")\n\t"
		"orr	r2, r1, #0x12\n\t"
		"msr	cpsr_c, r2\n\t"
		"ldr	sp, =(core1_irq_stack + "   CORE1_STR(CORE1_EXC_STACK_SZ) ")\n\t"
		"msr	cpsr_c, r0\n\t"
		"bx	lr\n\t"
		".ltorg\n\t");
}
/* The worker is a privileged system thread in SYS mode. Its exception frame
 * can therefore use the same SYS banked SP/LR layout as app frames. SVC keeps
 * a separate stack for API exceptions and voluntary context switches. */
__attribute__((naked, noreturn, used)) static void core1_enter_system_thread(void)
{
	__asm__ volatile(
		"cps	#0x13\n\t"
		"ldr	sp, =" CORE1_STR(SDK_CORE1_SVC_STACK_TOP) "\n\t"
		"cps	#0x1f\n\t"
		"mov	sp, #" CORE1_STR(SDK_CORE1_SYSTEM_STACK_TOP) "\n\t"
		"b	scheduler_core1_worker\n\t"
		".ltorg\n\t");
}

#if ZZAPP_PERF_COUNTERS || ZZAPP_SVC_PROBES
/* PMCCNTR is sampled only by privileged core-1 SVC code, except in the
 * explicitly instrumented probe firmware. */
static void core1_enable_pmu_cycles(void)
{
	uint32_t pmcr;

	__asm__ __volatile__("mrc p15, 0, %0, c9, c12, 0" : "=r"(pmcr));
	pmcr |= 0x07U;
	pmcr &= ~0x08U;
	__asm__ __volatile__("mcr p15, 0, %0, c9, c12, 0" : : "r"(pmcr));
	/* PMCR.E only enables the PMU globally; PMCNTENSET bit 31 enables
	 * PMCCNTR itself in both counter and probes-only firmware. */
	__asm__ __volatile__("mcr p15, 0, %0, c9, c12, 1" : :
			     "r"(0x80000000U));
#if ZZAPP_PERF_COUNTERS
	/* Counter 0/1 measure core-1 instruction/data TLB refills. */
	__asm__ __volatile__("mcr p15, 0, %0, c9, c12, 5" : : "r"(0U));
	__asm__ __volatile__("isb" ::: "memory");
	__asm__ __volatile__("mcr p15, 0, %0, c9, c13, 1" : : "r"(0x02U));
	__asm__ __volatile__("mcr p15, 0, %0, c9, c12, 5" : : "r"(1U));
	__asm__ __volatile__("isb" ::: "memory");
	__asm__ __volatile__("mcr p15, 0, %0, c9, c13, 1" : : "r"(0x05U));
	__asm__ __volatile__("mcr p15, 0, %0, c9, c12, 1" : : "r"(0x03U));
#endif
#if ZZAPP_SVC_PROBES
	__asm__ __volatile__("mcr p15, 0, %0, c9, c14, 0" : : "r"(1U));
#endif
}
#endif



#pragma GCC push_options
#pragma GCC optimize ("O1")
// core1_loop is executed on core1 (vs core0), entered via core1_entry
void core1_loop() {
	C1_TRACE("[c1] R0 entry (stub set SP)\r\n");  /* proof: CPU1 reached the C body */
	asm("mov	r0, r0");
	asm("mrc	p15, 0, r1, c1, c0, 2");
	/* read cp access control register (CACR) into r1 */
	asm("orr	r1, r1, #(0xf << 20)");
	/* enable full access for p10 & p11 */
	asm("mcr	p15, 0, r1, c1, c0, 2");
	/* write back into CACR */

	// enable FPU
	asm("fmrx	r1, FPEXC");
	/* read the exception register */
	asm("orr	r1,r1, #0x40000000");
	/* set VFP enable bit, leave the others in orig state */
	asm("fmxr	FPEXC, r1");
	/* write back the exception register */

	// enable flow prediction
	asm("mrc	p15,0,r0,c1,c0,0");
	/* flow prediction enable */
	asm("orr	r0, r0, #(0x01 << 11)");
	/* #0x8000 */
	asm("mcr	p15,0,r0,c1,c0,0");

	asm("mrc	p15,0,r0,c1,c0,1");
	/* read Auxiliary Control Register */
	asm("orr	r0, r0, #(0x1 << 2)");
	/* enable Dside prefetch */
	asm("orr	r0, r0, #(0x1 << 1)");
	/* enable L2 Prefetch hint */
	asm("mcr	p15,0,r0,c1,c0,1");
	/* write Auxiliary Control Register */

	/* Core 1 skips the BSP boot code, so TPIDRURO still holds its unknown
	 * reset value. Point it at core 1's own TLS block before any C code
	 * that uses thread-local variables (libjpeg-turbo) can run. */
	if (cpu_tls_init(1u) != 0)
		C1_TRACE("[c1] TLS image larger than its block\r\n");

	// SP was established by the core1_entry reset stub (SDK_CORE1_STACK_TOP),
	// before any C ran -- do NOT reset it here.

	volatile uint32_t* addr = 0;
	addr[0] = 0xe3e0000f; // mvn	r0, #15  -- loads 0xfffffff0
	addr[1] = 0xe590f000; // ldr	pc, [r0] -- jumps to the address in that address

	C1_TRACE("[c1] R1 loop-entry (mmu off)\r\n");  /* core 1 is executing core1_loop */

	// Bring core 1 up to MMU + D-cache + SMP so the dual-core task scheduler's
	// cross-core LDREX/STREX and SCU coherency work (core 0 marked the
	// task-queue region shareable at boot, before this core started).
	scheduler_coherency_init_core1();
	core1_console_reset_producer();
	C1_TRACE("[c1] R2 coherency-ok (mmu on)\r\n");  /* survived MMU/cache/SMP bring-up */
#if ZZAPP_PERF_COUNTERS || ZZAPP_SVC_PROBES
	core1_enable_pmu_cycles();
#endif

	// Program VBAR + banked exception stacks before running any task, so a
	// data/prefetch/undefined fault vectors to the registered handlers and
	// reaches record_fault() (which fails the task and requests a cold restart)
	// instead of vectoring through stale state or dying on a garbage SP.
	core1_init_exception_state();
	zzapp_debug_core1_reset();
	/* PPI 29 is configured locally on core 1. It remains disabled until an
	 * app runs; core 0 never enables or handles this private timer. */
	zzapp_private_timer_init_core1();
	scheduler_core1_enable_doorbell();
	C1_TRACE("[c1] R2b exc-state-ok\r\n");

#ifdef SCHED_STRESS_TEST
	scheduler_stress_core1();  // Phase 0 two-core coherency torture; never returns
#endif

	// Core 1 runs the dual-core task-scheduler worker and never returns. It
	// executes work offloaded from the OS -- crypto today, with datatypes,
	// audio decode (MP3/Ogg/FLAC) and full app modules to follow -- and, in a
	// later phase, hosted ARM apps, all through the same scheduler. The pre-v2.x
	// REG_ZZ_ARM_RUN trampoline (upload a raw ARM blob and run it on core 1 in
	// an uncached environment) has been removed; the v2 ARM-hosted app platform
	// launches apps through the scheduler instead.
	C1_TRACE("[c1] R3 worker-start\r\n");
	core1_enter_system_thread();
}
#pragma GCC pop_options

/* Store a word at a low physical address. GCC's bounds checks treat a
 * small constant pointer as an offset from NULL, so hide the constant. */
static void store_low_word(uintptr_t address, uint32_t value)
{
	__asm__("" : "+r"(address));
	*(volatile uint32_t *)address = value;
}

void arm_app_init() {
	arm_run_env.api_version = 1;
	arm_run_env.fn_putchar = _putchar;
	arm_run_env.fn_get_event_code = arm_app_get_event_code;
	arm_run_env.fn_get_event_serial = arm_app_get_event_serial;
	arm_run_env.fn_output_event_acked = arm_app_output_event_acked;
	arm_run_env.fn_put_event_code = arm_app_put_event_code;
	arm_run_env.fn_set_output_events_blocking =
			arm_app_set_output_events_blocking;
	arm_run_env.fn_set_output_putchar_to_events =
			arm_app_set_output_putchar_to_events;
	arm_run_env.argc = 0;

	Xil_ExceptionRegisterHandler(XIL_EXCEPTION_ID_RESET,
			(Xil_ExceptionHandler) arm_exception_handler_id_reset, NULL);
	Xil_ExceptionRegisterHandler(XIL_EXCEPTION_ID_DATA_ABORT_INT,
			(Xil_ExceptionHandler) arm_exception_handler_id_data_abort, NULL);
	Xil_ExceptionRegisterHandler(XIL_EXCEPTION_ID_PREFETCH_ABORT_INT,
			(Xil_ExceptionHandler) arm_exception_handler_id_prefetch_abort, NULL);
	Xil_ExceptionRegisterHandler(XIL_EXCEPTION_ID_UNDEFINED_INT,
			(Xil_ExceptionHandler) arm_exception_handler_illinst, NULL);

	printf("[core2] launch...\n");
	volatile uint32_t* core1_addr = (volatile uint32_t*) 0xFFFFFFF0;
	*core1_addr = (uint32_t) core1_entry;
	// Place some machine code in strategic positions that will catch core1 if it crashes
	// FIXME: clean this up and turn into a debug handler / monitor
	store_low_word(0x140, 0xe3e0000f); // catch 1: mvn r0, #15 -- loads 0xfffffff0
	store_low_word(0x144, 0xe590f000); //          ldr pc, [r0] -- jumps to the address in that address
	store_low_word(0x100, 0xe3e0000f); // catch 2: mvn r0, #15
	store_low_word(0x104, 0xe590f000); //          ldr pc, [r0]

	// The reset-vector word and catch stubs live in memory CPU1 reads with its
	// caches off; flush core 0's D-cache so they are visible before we wake it.
	Xil_DCacheFlush();
	dsb();
	asm("sev");
	printf("[core2] now idling.\n");
}

void arm_app_input_event(uint32_t evt) {
	arm_app_input_event_code = evt;
	arm_app_input_event_serial++;
	arm_app_input_event_ack = 0;
}

uint32_t arm_app_output_event() {
	uint32_t data = (arm_app_output_event_serial << 16)
					| arm_app_output_event_code;

	arm_app_output_event_ack = 1;

	return data;
}

void arm_exception_handler_id_reset(void *callback) {
	record_fault(CORE_FAULT_RESET, "id_reset");
}

void arm_exception_handler_id_data_abort(void *callback) {
	uint32_t far, fsr, lr = 0, sp = 0, cpsr = 0;
	(void)callback;
	__asm__ __volatile__("mrc p15, 0, %0, c6, c0, 0" : "=r"(far));
	__asm__ __volatile__("mrc p15, 0, %0, c5, c0, 0" : "=r"(fsr));
	__asm__ __volatile__("mrs %0, spsr" : "=r"(cpsr));
	(void)read_interrupted_lr_sp(&lr, &sp);
	if (!zzapp_fault_wants_restart(DataAbortAddr, DataAbortAddr + 8u, cpsr)) {
		recover_app_fault_locks();
		zzapp_take_app_fault(ZZAPP_FAULT_DATA, DataAbortAddr, sp, lr, far, fsr, cpsr);
		return;
	}
	record_fault(CORE_FAULT_DATA_ABORT, "id_data_abort");
}

void arm_exception_handler_id_prefetch_abort(void *callback) {
	uint32_t far, fsr, lr = 0, sp = 0, cpsr = 0;
	(void)callback;
	__asm__ __volatile__("mrc p15, 0, %0, c6, c0, 2" : "=r"(far));
	__asm__ __volatile__("mrc p15, 0, %0, c5, c0, 1" : "=r"(fsr));
	__asm__ __volatile__("mrs %0, spsr" : "=r"(cpsr));
	(void)read_interrupted_lr_sp(&lr, &sp);
	if (!zzapp_fault_wants_restart(PrefetchAbortAddr, PrefetchAbortAddr + 4u, cpsr)) {
		recover_app_fault_locks();
		zzapp_take_app_fault(ZZAPP_FAULT_PREFETCH, PrefetchAbortAddr, sp, lr, far, fsr, cpsr);
		return;
	}
	record_fault(CORE_FAULT_PREFETCH_ABORT, "id_prefetch_abort");
}

void arm_exception_handler(void *callback) {
	(void)callback;
	record_fault(CORE_FAULT_GENERIC, "generic");
}

void arm_exception_handler_illinst(void *callback) {
	uint32_t lr = 0, sp = 0, cpsr = 0;
	(void)callback;
	__asm__ __volatile__("mrs %0, spsr" : "=r"(cpsr));
	(void)read_interrupted_lr_sp(&lr, &sp);
	if (!zzapp_fault_wants_restart(UndefinedExceptionAddr, UndefinedExceptionAddr + 4u, cpsr)) {
		recover_app_fault_locks();
		zzapp_take_app_fault(ZZAPP_FAULT_UNDEF, UndefinedExceptionAddr, sp, lr, 0, 0, cpsr);
		return;
	}
	record_fault(CORE_FAULT_UNDEF, "illinst");
}
