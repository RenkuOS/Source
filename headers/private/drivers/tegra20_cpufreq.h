/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef _TEGRA20_CPUFREQ_H
#define _TEGRA20_CPUFREQ_H


#include <cpufreq.h>


#define TEGRA20_CPUFREQ_MODULE_NAME	CPUFREQ_MODULES_PREFIX "/tegra20_cpufreq/v1"


#define TEGRA20_OSCILLATOR_KHZ		12000


/*!	The output of a PLL in kHz, from its BASE register: oscillator * N / (M *
	2^P), or 0 when it is off.
*/
static inline uint32
tegra20_pll_khz(uint32 base)
{
	if ((base & (1U << 30)) == 0)
		return 0;
	if ((base & (1U << 31)) != 0)
		return TEGRA20_OSCILLATOR_KHZ;
	uint32 m = base & 0x1f;
	uint32 n = (base >> 8) & 0x3ff;
	uint32 p = (base >> 20) & 0x7;
	if (m == 0)
		return 0;
	return (uint64)TEGRA20_OSCILLATOR_KHZ * n / m >> p;
}


/*!	The cpufreq module of the NVIDIA Tegra 2. Besides the hooks the kernel
	calls, it lets a driver (tegra_dvfs) choose an operating point by hand
	and describe the state, for testing and measuring.
*/
typedef struct tegra20_cpufreq_module_info {
	cpufreq_module_info	info;

	/*!	Runs the CPUs at \a mhz, one of the rates of the table, at the
		voltage the table gives this chip for it. */
	status_t			(*set_frequency)(uint32 mhz);
	//!	The rate the CPUs run at, in MHz.
	uint32				(*frequency)(void);
	//!	The operating points and the current one, as text.
	size_t				(*describe)(char* buffer, size_t size);
	/*!	Keeps the CPU supply and clock as they are, while the caller changes
		the core supply. The voltages of the two depend on each other. */
	void				(*lock_supplies)(void);
	void				(*unlock_supplies)(void);
} tegra20_cpufreq_module_info;


#endif	// _TEGRA20_CPUFREQ_H
