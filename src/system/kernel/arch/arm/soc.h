#ifndef ARCH_ARM_SOC_H
#define ARCH_ARM_SOC_H

class InterruptController;

#include <smp.h>

// ------------------------------------------------------ InterruptController

class InterruptController {
public:
	virtual ~InterruptController() = default;

	virtual void EnableInterrupt(int32 irq) = 0;
	virtual void DisableInterrupt(int32 irq) = 0;
	virtual void SetEdgeTriggered(int32 irq, bool edge) {}

	virtual void HandleInterrupt() = 0;

	virtual void SendMulticastIci(CPUSet& cpuSet) {
		panic("SendMulticastIci unimplemented");
	}

	virtual void SendBroadcastIci() {
		panic("SendBroadcastIci unimplemented");
	}

	virtual void SendUnicastIci(int32 target_cpu) {
		CPUSet cpuSet;
		cpuSet.SetBit(target_cpu);
		SendMulticastIci(cpuSet);
	}

	virtual status_t PerCpuInit() {
		return B_OK;
	}

	// Routes an interrupt to a CPU, returns the CPU it now goes to.
	virtual int32 AssignToCpu(int32 irq, int32 cpu) {
		return 0;
	}

	static InterruptController* Get() {
		return sInstance;
	}

protected:
	InterruptController()
	{
		if (sInstance) {
			panic("Multiple InterruptController objects created; that is currently unsupported!");
		}
		sInstance = this;
	}

	static InterruptController *sInstance;
};


// ------------------------------------------------------ HardwareTimer

class HardwareTimer {
public:
	virtual void SetTimeout(bigtime_t timeout) = 0;
	virtual bigtime_t Time() = 0;
	virtual void Clear() = 0;

	// called on each CPU but the boot one, whose timer the constructor sets up
	virtual status_t PerCpuInit() {
		return B_OK;
	}

	static HardwareTimer* Get() {
		return sInstance;
	}

protected:
	HardwareTimer()
	{
		if (sInstance) {
			panic("Multiple HardwareTimer objects created; that is currently unsupported!");
		}
		sInstance = this;
	}

	static HardwareTimer *sInstance;
};

#endif // ARCH_ARM_SOC_H
