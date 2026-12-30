/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	scheduler_latency_test [seconds [builders [hogs]]]: how late interactive
	threads run while the machine is busy.

	Load:
	- "builders" workers (default: one per CPU) that keep starting fresh
	  threads, each burning 20-400 ms of CPU and exiting, like make -jN
	  starting compilers;
	- "hogs" threads (default 2) that never sleep.
	Probes, which sleep 1-16 ms and then do 0.3 ms of work, like a UI thread
	handling input or drawing a frame:
	- 4 at B_NORMAL_PRIORITY, 1 at B_DISPLAY_PRIORITY.

	Prints, per probe priority, how late the probes woke up (from the time
	they asked to wake until they ran): median, 90th, 99th, 99.9th
	percentile and worst, in microseconds; and the load's throughput (CPU
	seconds of builder and hog work done per second), so that a change can't
	buy latency by starving the load.
*/


#include <OS.h>

#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>


static volatile bool sStop;
static int64 sBuilderWork;		// microseconds of CPU time used, atomically
static int64 sHogWork;


static bigtime_t
cpu_time()
{
	thread_info info;
	get_thread_info(find_thread(NULL), &info);
	return info.user_time + info.kernel_time;
}


static void
burn(bigtime_t duration)
{
	bigtime_t end = system_time() + duration;
	volatile uint64 x = 1;
	while (system_time() < end) {
		for (int i = 0; i < 1000; i++)
			x = x * 6364136223846793005ULL + 1;
	}
}


static uint32
next_random(uint32& state)
{
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state;
}


static status_t
compile_job(void* data)
{
	bigtime_t duration = (bigtime_t)(addr_t)data;
	burn(duration);
	atomic_add64(&sBuilderWork, cpu_time());
	return 0;
}


static status_t
builder(void* data)
{
	uint32 random = 1234567u + (uint32)(addr_t)data * 7919;
	while (!sStop) {
		bigtime_t duration = 20000 + next_random(random) % 380000;
		thread_id job = spawn_thread(compile_job, "compile job",
			B_NORMAL_PRIORITY, (void*)(addr_t)duration);
		resume_thread(job);
		status_t result;
		wait_for_thread(job, &result);
	}
	return 0;
}


static status_t
hog(void*)
{
	while (!sStop)
		burn(10000);
	atomic_add64(&sHogWork, cpu_time());
	return 0;
}


struct Probe {
	int32					priority;
	uint32					seed;
	std::vector<bigtime_t>	latencies;
};


static status_t
probe(void* data)
{
	Probe* probe = (Probe*)data;
	uint32 random = probe->seed;
	probe->latencies.reserve(100000);
	while (!sStop) {
		bigtime_t target = system_time() + 1000
			+ next_random(random) % 15000;
		snooze_until(target, B_SYSTEM_TIMEBASE);
		probe->latencies.push_back(system_time() - target);
		burn(300);
	}
	return 0;
}


static void
report(const char* name, std::vector<bigtime_t>& latencies)
{
	if (latencies.empty())
		return;
	std::sort(latencies.begin(), latencies.end());
	size_t count = latencies.size();
	size_t overFrame = 0, over50 = 0;
	for (size_t i = 0; i < count; i++) {
		overFrame += latencies[i] > 16667;
		over50 += latencies[i] > 50000;
	}
	printf("%-16s %7zu wakeups  median %6lld  p90 %6lld  p99 %7lld  "
		"p99.9 %7lld  worst %8lld us  >16.7ms %zu  >50ms %zu\n", name, count,
		(long long)latencies[count / 2],
		(long long)latencies[count * 90 / 100],
		(long long)latencies[count * 99 / 100],
		(long long)latencies[std::min(count - 1, count * 999 / 1000)],
		(long long)latencies[count - 1], overFrame, over50);
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	system_info info;
	get_system_info(&info);

	int32 seconds = argc > 1 ? atoi(argv[1]) : 60;
	int32 builders = argc > 2 ? atoi(argv[2]) : info.cpu_count;
	int32 hogs = argc > 3 ? atoi(argv[3]) : 2;
	printf("%d CPUs, %d s, %d builders, %d hogs\n", (int)info.cpu_count,
		(int)seconds, (int)builders, (int)hogs);

	std::vector<thread_id> threads;
	for (int32 i = 0; i < builders; i++) {
		threads.push_back(spawn_thread(builder, "builder", B_NORMAL_PRIORITY,
			(void*)(addr_t)i));
	}
	for (int32 i = 0; i < hogs; i++)
		threads.push_back(spawn_thread(hog, "hog", B_NORMAL_PRIORITY, NULL));

	Probe probes[5];
	for (int32 i = 0; i < 5; i++) {
		probes[i].priority = i < 4 ? B_NORMAL_PRIORITY : B_DISPLAY_PRIORITY;
		probes[i].seed = 2463534242u + i * 104729;
		threads.push_back(spawn_thread(probe, "probe", probes[i].priority,
			&probes[i]));
	}
	for (size_t i = 0; i < threads.size(); i++)
		resume_thread(threads[i]);

	bigtime_t start = system_time();
	snooze((bigtime_t)seconds * 1000000);
	sStop = true;
	bigtime_t elapsed = system_time() - start;
	for (size_t i = 0; i < threads.size(); i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
	}

	std::vector<bigtime_t> normal, display;
	for (int32 i = 0; i < 5; i++) {
		std::vector<bigtime_t>& target = i < 4 ? normal : display;
		target.insert(target.end(), probes[i].latencies.begin(),
			probes[i].latencies.end());
	}
	report("normal priority", normal);
	report("display priority", display);
	printf("load throughput: builders %.2f, hogs %.2f CPU-s per s\n",
		(double)sBuilderWork / elapsed, (double)sHogWork / elapsed);
	return 0;
}
