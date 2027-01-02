/*
 * Copyright 2019-2026 Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */
#include <interrupts.h>

#include <arch/smp.h>
#include <boot/kernel_args.h>
#include <device_manager.h>
#include <kscheduler.h>
#include <ksignal.h>
#include <ksyscalls.h>
#include <interrupt_controller.h>
#include <smp.h>
#include <thread.h>
#include <timer.h>
#include <util/AutoLock.h>
#include <util/DoublyLinkedList.h>
#include <util/kernel_cpp.h>
#include <vm/vm.h>
#include <vm/vm_priv.h>
#include <vm/VMAddressSpace.h>
#include "syscall_numbers.h"
#include "VMSAv8TranslationMap.h"
#include <string.h>

#include "arch_int_gicv2.h"
#include "arch_int_gicv3.h"
#include "soc.h"

#define TRACE_ARCH_INT
#ifdef TRACE_ARCH_INT
#	define TRACE(x) dprintf x
#else
#	define TRACE(x) ;
#endif

//#define TRACE_ARCH_INT_IFRAMES

// An iframe stack used in the early boot process when we don't have
// threads yet.
struct iframe_stack gBootFrameStack;


void
arch_int_enable_io_interrupt(int32 irq)
{
	InterruptController *ic = InterruptController::Get();
	if (ic != NULL)
		ic->EnableInterrupt(irq);
}


void
arch_int_disable_io_interrupt(int32 irq)
{
	InterruptController *ic = InterruptController::Get();
	if (ic != NULL)
		ic->DisableInterrupt(irq);
}


int32
arch_int_assign_to_cpu(int32 irq, int32 cpu)
{
	// Not yet supported.
	return 0;
}


static void
print_iframe(const char *event, struct iframe *frame)
{
	if (event)
		dprintf("Exception: %s\n", event);

	dprintf("ELR=%016lx SPSR=%016lx\n",
		frame->elr, frame->spsr);
	dprintf("LR=%016lx  SP  =%016lx\n",
		frame->lr, frame->sp);
}


status_t
arch_int_init(kernel_args *args)
{
	return B_OK;
}


status_t
arch_int_init_post_vm(kernel_args *args)
{
	InterruptController *ic = NULL;
	if (strcmp(args->arch_args.interrupt_controller.kind, INTC_KIND_GICV2) == 0) {
		ic = new(std::nothrow) GICv2InterruptController(
			args->arch_args.interrupt_controller.regs1.start,
			args->arch_args.interrupt_controller.regs2.start);
	}
	if (strcmp(args->arch_args.interrupt_controller.kind, INTC_KIND_GICV3) == 0) {
		ic = new(std::nothrow)
			GICv3InterruptController(args->arch_args.interrupt_controller.regs1.start,
				args->arch_args.interrupt_controller.regs2.start, args->num_cpus);
	}

	if (ic == NULL)
		return B_ERROR;

	return B_OK;
}


status_t
arch_int_init_io(kernel_args* args)
{
	return B_OK;
}


status_t
arch_int_init_post_device_manager(struct kernel_args *args)
{
	return B_ENTRY_NOT_FOUND;
}


// TODO: reuse things from VMSAv8TranslationMap


static int page_bits = 12;

static uint64_t*
TableFromPa(phys_addr_t pa)
{
	return reinterpret_cast<uint64_t*>(KERNEL_PMAP_BASE + pa);
}


/*!	Invalidates this CPU's TLB entry for \a va after fixup_entry() made the
	page writable. A TLB may hold the read-only entry, which generates a
	Permission fault, so without this the access could fault again. Stale
	entries on other CPUs fault there and are invalidated by that CPU's
	fixup_entry() in turn: relaxing permissions needs no broadcast.
*/
static void
flush_local_va(addr_t va)
{
	uint64_t asid = READ_SPECIALREG(TTBR0_EL1) >> 48;
	asm volatile("dsb ishst" ::: "memory"); // Ensure PTE write completed
	asm volatile("tlbi vale1, %0"
		:: "r"(((va >> 12) & kTLBIMask) | (asid << 48)) : "memory");
	asm volatile("dsb nsh" ::: "memory");
	asm volatile("isb" ::: "memory");
}


static bool
fixup_entry(phys_addr_t ptPa, int level, addr_t va, bool wr, bool user)
{
	int tableBits = page_bits - 3;
	uint64_t tableMask = (1UL << tableBits) - 1;

	int shift = tableBits * (3 - level) + page_bits;
	uint64_t entrySize = 1UL << shift;
	uint64_t entryMask = entrySize - 1;

	int index = (va >> shift) & tableMask;

	uint64_t *pte = &TableFromPa(ptPa)[index];
	uint64_t oldPte = atomic_get64((int64*)pte);

	int type = oldPte & kPteTypeMask;
	uint64_t addr = oldPte & kPteAddrMask;

	if ((level == 3 && type == kPteTypeL3Page) || (level < 3 && type == kPteTypeL12Block)) {
		if (!wr && (oldPte & kAttrAF) == 0) {
			uint64_t newPte = oldPte | kAttrAF;
            if ((uint64_t)atomic_test_and_set64((int64*)pte, newPte, oldPte) != oldPte)
				return true; // If something changed, handle it by taking another fault
			asm("dsb ishst");
			asm("isb");
			return true;
		}
		// An EL0 write to a page without EL0 access is a real fault
		if (wr && user && (oldPte & kAttrAPUserAccess) == 0)
			return false;
		// Another CPU fixed the entry after our fault (set the access flag, or
		// made a dirty-tracked page writable): retry the access. Entries
		// generating Access flag faults are not cached in a TLB, but this
		// CPU's TLB may still hold the read-only one.
		if (!wr)
			return true;
		if ((oldPte & kAttrAF) != 0 && (oldPte & kAttrSWDBM) != 0
				&& (oldPte & kAttrAPReadOnly) == 0) {
			flush_local_va(va);
			return true;
		}
		if ((oldPte & kAttrSWDBM) != 0 && (oldPte & kAttrAPReadOnly) != 0) {
			uint64_t newPte = oldPte & ~kAttrAPReadOnly;
            if ((uint64_t)atomic_test_and_set64((int64*)pte, newPte, oldPte) != oldPte)
				return true;

			flush_local_va(va);
			return true;
		}
	} else if (level < 3 && type == kPteTypeL012Table) {
		return fixup_entry(addr, level + 1, va, wr, user);
	}

	return false;
}


void
after_exception()
{
	Thread* thread = thread_get_current_thread();
	cpu_status state = disable_interrupts();
	if (thread->post_interrupt_callback != NULL) {
		void (*callback)(void*) = thread->post_interrupt_callback;
		void* data = thread->post_interrupt_data;

		thread->post_interrupt_callback = NULL;
		thread->post_interrupt_data = NULL;

		restore_interrupts(state);

		callback(data);
	} else if (thread->cpu->invoke_scheduler) {
		SpinLocker schedulerLocker(thread->scheduler_lock);
		scheduler_reschedule(B_THREAD_READY);
		schedulerLocker.Unlock();
		restore_interrupts(state);
	}
}


class InterruptScope {
public:
	InterruptScope(struct iframe *iframe) {
		fThread = thread_get_current_thread();
		if (fThread) {
			arm64_push_iframe(&fThread->arch_info.iframes, iframe);

			// Every exception from EL0 is a kernel entry, not only syscalls.
			// The destructor does the matching kernel exit. Interrupts are
			// still masked by the exception entry here.
			if ((iframe->spsr & PSR_M_MASK) == PSR_M_EL0t)
				thread_at_kernel_entry(system_time());
		} else
			arm64_push_iframe(&gBootFrameStack, iframe);
	}

	virtual ~InterruptScope() {
		if (fThread == NULL) {
			arm64_pop_iframe(&gBootFrameStack);
			return;
		}

		iframe *frame = fThread->arch_info.iframes.frames[fThread->arch_info.iframes.index - 1];
		bool isUser = (frame->spsr & PSR_M_MASK) == PSR_M_EL0t;
		if (isUser) {
			disable_interrupts();
			atomic_and(&thread_get_current_thread()->flags, ~THREAD_FLAGS_SYSCALL_RESTARTED);
			if ((thread_get_current_thread()->flags
				& (THREAD_FLAGS_SIGNALS_PENDING
				| THREAD_FLAGS_DEBUG_THREAD
				| THREAD_FLAGS_TRAP_FOR_CORE_DUMP)) != 0) {
				enable_interrupts();
				thread_at_kernel_exit();
			} else {
				thread_at_kernel_exit_no_signals();
			}
			if ((THREAD_FLAGS_RESTART_SYSCALL & thread_get_current_thread()->flags) != 0) {
				atomic_and(&thread_get_current_thread()->flags, ~THREAD_FLAGS_RESTART_SYSCALL);
				atomic_or(&thread_get_current_thread()->flags, THREAD_FLAGS_SYSCALL_RESTARTED);

				// Restore old syscall argument and go
				// back an instruction
				frame->x[0] = thread_get_current_thread()->arch_info.old_x0;
				frame->elr -= 4;
			}

			// interrupts stay disabled until the eret
			arm64_sync_user_single_step(fThread);
		}
		arm64_pop_iframe(&fThread->arch_info.iframes);
	}
private:
	Thread* fThread;
};


extern "C" void
do_sync_handler(iframe * frame)
{
#ifdef TRACE_ARCH_INT_IFRAMES
	print_iframe("Sync abort", frame);
#endif

	InterruptScope scope(frame);
	debug_exception_type exceptionType = B_GENERAL_PROTECTION_FAULT;
	uint32 signalNumber = SIGILL;
	int32 signalCode = ILL_ILLOPC;
	uint64 signalAddress = 0;

	bool isUser = (frame->spsr & PSR_M_MASK) == PSR_M_EL0t;
	bool isExec = false;
	switch (ESR_ELx_EXCEPTION(frame->esr)) {
		case EXCP_PC_ALIGN:
			exceptionType = B_ALIGNMENT_EXCEPTION;
			signalNumber = SIGBUS;
			signalCode = BUS_ADRALN;
			signalAddress = frame->elr;
			break;
		case EXCP_INSN_ABORT_L:
		case EXCP_INSN_ABORT:
			isExec = true;
		case EXCP_DATA_ABORT_L:
		case EXCP_DATA_ABORT:
		{
			bool write = (frame->esr & ISS_DATA_WnR) != 0;
			bool known = false;

			int initialLevel = VMSAv8TranslationMap::CalcStartLevel(48, 12);
			phys_addr_t ptPa;
			bool addrType = (frame->far & (1UL << 63)) != 0;
			if (addrType)
				ptPa = READ_SPECIALREG(TTBR1_EL1);
			else
				ptPa = READ_SPECIALREG(TTBR0_EL1);
			ptPa &= kTtbrBasePhysAddrMask;

			switch (frame->esr & ISS_DATA_DFSC_MASK) {
				case ISS_DATA_DFSC_TF_L0:
				case ISS_DATA_DFSC_TF_L1:
				case ISS_DATA_DFSC_TF_L2:
				case ISS_DATA_DFSC_TF_L3:
					known = true;
					// WnR is set for every fault of a cache maintenance
					// instruction (CM). Mapping the page only needs read
					// access; if the instruction needs write access (DC IVAC
					// on a page whose dirty state is tracked in software),
					// the retry takes a permission fault, handled as a write.
					if ((frame->esr & ISS_DATA_CM) != 0)
						write = false;
				break;

				case ISS_DATA_DFSC_AFF_L1:
				case ISS_DATA_DFSC_AFF_L2:
				case ISS_DATA_DFSC_AFF_L3:
					known = true;
					if (fixup_entry(ptPa, initialLevel, frame->far, false, isUser))
						return;
				break;

				case ISS_DATA_DFSC_PF_L1:
				case ISS_DATA_DFSC_PF_L2:
				case ISS_DATA_DFSC_PF_L3:
					known = true;
					if (write && fixup_entry(ptPa, initialLevel, frame->far, true, isUser))
						return;
				break;
			}

			if (!known)
				break;

			if (debug_debugger_running()) {
				Thread* thread = thread_get_current_thread();
				if (thread != NULL) {
					cpu_ent* cpu = &gCPU[smp_get_current_cpu()];
					if (cpu->fault_handler != 0) {
						debug_set_page_fault_info(frame->far, frame->elr,
							write ? DEBUG_PAGE_FAULT_WRITE : 0);
						frame->elr = cpu->fault_handler;
						frame->sp = cpu->fault_handler_stack_pointer;
						return;
					}
				}
			}

			Thread *thread = thread_get_current_thread();
			ASSERT(thread);

			if ((frame->spsr & PSR_I) != 0) {
				// interrupts disabled
				uintptr_t handler = reinterpret_cast<uintptr_t>(thread->fault_handler);
				if (thread->fault_handler != 0) {
					frame->elr = handler;
					return;
				}
			} else if (thread->page_faults_allowed != 0) {
				enable_interrupts();
				addr_t ret = 0;
				vm_page_fault(frame->far, frame->elr, write, isExec, isUser, &ret);
				if (ret != 0)
					frame->elr = ret;
				return;
			}

			panic("unhandled pagefault! FAR=%lx ELR=%lx ESR=%lx",
				frame->far, frame->elr, frame->esr);
			break;
		}

		case EXCP_UNKNOWN:
		case EXCP_ILL_STATE:
		case EXCP_MSR:
			// Undefined/unallocated instruction (e.g. a CPU feature probe
			// like OpenSSL's, which relies on SIGILL), or a trapped system
			// register access.
			exceptionType = B_INVALID_OPCODE_EXCEPTION;
			signalNumber = SIGILL;
			signalCode = ILL_ILLOPC;
			signalAddress = frame->elr;
			break;
		case EXCP_SP_ALIGN:
			exceptionType = B_ALIGNMENT_EXCEPTION;
			signalNumber = SIGBUS;
			signalCode = BUS_ADRALN;
			signalAddress = frame->sp;
			break;
		case EXCP_TRAP_FP:
			exceptionType = B_FLOATING_POINT_EXCEPTION;
			signalNumber = SIGFPE;
			signalCode = FPE_FLTINV;
			signalAddress = frame->elr;
			break;

		case EXCP_BRK:
			if (isUser && (atomic_get(&thread_get_current_thread()->team
					->debug_info.flags) & B_TEAM_DEBUG_DEBUGGER_INSTALLED) != 0) {
				// ELR still points at the BRK, as debuggers expect
				enable_interrupts();
				if (user_debug_breakpoint_hit(true) != B_OK) {
					Signal signal(SIGTRAP, TRAP_BRKPT, B_OK,
						thread_get_current_thread()->team->id);
					signal.SetAddress((void*)frame->elr);
					send_signal_to_thread_forced(thread_get_current_thread(),
						signal);
				}
				return;
			}
			exceptionType = B_GENERAL_PROTECTION_FAULT;
			signalNumber = SIGTRAP;
			signalCode = TRAP_BRKPT;
			signalAddress = frame->elr;
			break;

		case EXCP_SOFTSTP_EL0:
			// Every return to EL0 syncs MDSCR_EL1.SS with the thread's flag,
			// so this should not happen without the flag. If it does, it is
			// a stale step: ignore it; MDSCR_EL1 is reset on the way out.
			if ((atomic_get(&thread_get_current_thread()->debug_info.flags)
					& B_THREAD_DEBUG_SINGLE_STEP) != 0) {
				enable_interrupts();
				user_debug_single_stepped();
			}
			return;

		case EXCP_SVC64:
		{
			uint32 syscall = (frame->esr & 0xffff);
			uint32 count = kExtendedSyscallInfos[syscall].parameter_count;

			uint64_t args[20];
			if (count > 20) {
				frame->x[0] = B_ERROR;
				return;
			}

			memset(args, 0, sizeof(args));
			memcpy(args, frame->x, (count < 8 ? count : 8) * 8);

			if (count > 8) {
				if (!IS_USER_ADDRESS(frame->sp)
					|| user_memcpy(&args[8], (void*)frame->sp, (count - 8) * 8) != B_OK) {
					frame->x[0] = B_BAD_ADDRESS;
					return;
				}
			}

			thread_get_current_thread()->arch_info.old_x0 = frame->x[0];

			enable_interrupts();
			syscall_dispatcher(syscall, (void*)args, &frame->x[0]);
			return;
		}

		default:
			// Previously these fell through with signalNumber uninitialized.
			exceptionType = B_GENERAL_PROTECTION_FAULT;
			signalNumber = SIGILL;
			signalCode = ILL_ILLOPC;
			signalAddress = frame->elr;
			break;
	}

	if (isUser) {
		struct sigaction action;
		Thread* thread = thread_get_current_thread();

		enable_interrupts();

		if ((sigaction(signalNumber, NULL, &action) == 0
				&& action.sa_handler != SIG_DFL
				&& action.sa_handler != SIG_IGN)
			|| user_debug_exception_occurred(exceptionType, signalNumber)) {
			Signal signal(signalNumber, signalCode, B_ERROR,
				thread->team->id);
			signal.SetAddress((void*)signalAddress);
			send_signal_to_thread(thread, signal, 0);
		}
	} else {
		panic("unhandled exception! FAR=%lx ELR=%lx ESR=%lx (EC=%lx)",
			frame->far, frame->elr, frame->esr, (frame->esr >> 26) & 0x3f);
	}
}


extern "C" void
do_error_handler(iframe * frame)
{
#ifdef TRACE_ARCH_INT_IFRAMES
	print_iframe("Error", frame);
#endif

	InterruptScope scope(frame);

	panic("unhandled error! FAR=%lx ELR=%lx ESR=%lx", frame->far, frame->elr, frame->esr);
}


extern "C" void
do_irq_handler(iframe * frame)
{
#ifdef TRACE_ARCH_INT_IFRAMES
	print_iframe("IRQ", frame);
#endif

	InterruptScope scope(frame);

	InterruptController *ic = InterruptController::Get();
	if (ic != NULL)
		ic->HandleInterrupt();

	after_exception();
}


extern "C" void
do_fiq_handler(iframe * frame)
{
#ifdef TRACE_ARCH_INT_IFRAMES
	print_iframe("FIQ", frame);
#endif

	InterruptScope scope(frame);

	panic("do_fiq_handler");
}
