/* SPDX-License-Identifier: MIT */
/*
 * The destructor of a thread_local object that a library defines is called
 * when the thread exits. If the library has been dlclose()d before, it has to
 * stay loaded until then: the destructor is code of it. It is unloaded by a
 * later dlclose() of any library, never by the exiting thread, which must not
 * call the library's termination functions either.
 *
 * thread_local_dlclose_test [directory [case]]
 *	The directory has the two copies of thread_local_dlclose_module.cpp,
 *	thread_local_dlclose_a.so and thread_local_dlclose_b.so. The default is
 *	the directory of the program. With the number of a case (from 1), only
 *	that one is run.
 */


#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <image.h>
#include <OS.h>

#include "thread_local_dlclose.h"


static const char* const kModuleNames[2] = {
	"thread_local_dlclose_a.so",
	"thread_local_dlclose_b.so"
};

static char sModulePaths[2][B_PATH_NAME_LENGTH];
static const char* sProgramPath;
static const char* sCurrentCase = "start";
static int sFailures;
static pid_t sMainTeam;
static pthread_key_t sForkKey;


#define CHECK(condition, ...) \
	do { \
		if (!(condition)) { \
			printf("FAIL: %s, line %d: ", sCurrentCase, __LINE__); \
			printf(__VA_ARGS__); \
			printf("\n"); \
			fflush(stdout); \
			sFailures++; \
		} \
	} while (false)


static void
fatal_signal(int signal)
{
	// Only async-signal-safe functions here.
	static const char kCrash[]
		= "FAIL: fatal signal: a destructor in an unloaded library?\n";
	static const char kTimeout[]
		= "FAIL: timeout: thread exit and dlclose() deadlocked?\n";
	if (signal == SIGALRM)
		write(STDOUT_FILENO, kTimeout, sizeof(kTimeout) - 1);
	else
		write(STDOUT_FILENO, kCrash, sizeof(kCrash) - 1);
	write(STDOUT_FILENO, sCurrentCase, strlen(sCurrentCase));
	write(STDOUT_FILENO, "\n", 1);
	_exit(2);
}


static bool
image_loaded(int index)
{
	image_info info;
	int32 cookie = 0;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		const char* name = strrchr(info.name, '/');
		name = name != NULL ? name + 1 : info.name;
		if (strcmp(name, kModuleNames[index]) == 0)
			return true;
	}

	return false;
}


/*!	Any dlclose() unloads the libraries that were only kept for threads that
	have called their destructors meanwhile.
*/
static void
unload_kept_libraries()
{
	void* handle = dlopen("libroot.so", RTLD_NOW);
	if (handle != NULL)
		dlclose(handle);
}


//! A thread_local object of the program whose destructor dlclose()s a library.
struct Closer {
	Closer()
		:
		handle(NULL)
	{
	}

	~Closer()
	{
		if (handle != NULL)
			dlclose(handle);
	}

	void*	handle;
};


static Closer&
closer()
{
	static thread_local Closer sCloser;
	return sCloser;
}


struct Module {
	void*							handle;
	tld_use_function*				use;
	tld_join_on_unload_function*	join_on_unload;
	tld_counters					counters;

	bool Open(int index, int32* sequence = NULL)
	{
		memset(&counters, 0, sizeof(counters));
		counters.sequence = sequence;
		return Reopen(index);
	}

	bool Reopen(int index)
	{
		handle = dlopen(sModulePaths[index], RTLD_NOW | RTLD_LOCAL);
		if (handle == NULL) {
			CHECK(false, "dlopen(%s): %s", sModulePaths[index], dlerror());
			return false;
		}

		use = (tld_use_function*)dlsym(handle, "tld_use");
		join_on_unload = (tld_join_on_unload_function*)dlsym(handle,
			"tld_join_on_unload");
		CHECK(use != NULL && join_on_unload != NULL, "dlsym(): %s", dlerror());
		return use != NULL && join_on_unload != NULL;
	}

	void Close()
	{
		CHECK(dlclose(handle) == 0, "dlclose(): %s", dlerror());
		handle = NULL;
	}
};


struct Worker {
	Module*		modules[2];
	int			flags;
	bool		open_self;
	bool		cancel;
	int			close_in_destructor;
		// < 0: closer registered first, > 0: last
	bool		check_fork_child;
	bool		loaded_after_close;
	sem_id		used;
	sem_id		go;
	pthread_t	thread;
	thread_id	id;

	Worker()
		:
		flags(0),
		open_self(false),
		cancel(false),
		close_in_destructor(0),
		check_fork_child(false),
		loaded_after_close(false),
		id(-1)
	{
		modules[0] = modules[1] = NULL;
		used = create_sem(0, "used");
		go = create_sem(0, "go");
	}

	~Worker()
	{
		delete_sem(used);
		delete_sem(go);
	}

	void Run()
	{
		if (open_self) {
			// all of it in this thread
			Module* module = modules[0];
			if (!module->Open(0))
				return;
			module->use(&module->counters, flags);
			module->Close();
			loaded_after_close = image_loaded(0);
			return;
		}

		if (check_fork_child)
			pthread_setspecific(sForkKey, this);
		if (close_in_destructor < 0)
			closer().handle = modules[0]->handle;

		for (int i = 0; i < 2; i++) {
			if (modules[i] != NULL)
				modules[i]->use(&modules[i]->counters, flags);
		}

		if (close_in_destructor > 0)
			closer().handle = modules[0]->handle;

		release_sem(used);

		while (cancel) {
			pthread_testcancel();
			snooze(2000);
		}

		while (acquire_sem(go) == B_INTERRUPTED) {
		}
	}

	static void* PthreadEntry(void* data)
	{
		((Worker*)data)->Run();
		return NULL;
	}

	static status_t ThreadEntry(void* data)
	{
		((Worker*)data)->Run();
		return B_OK;
	}

	//! Returns when the thread has used the modules (or has exited).
	void Start(bool pthread)
	{
		if (pthread) {
			int error = pthread_create(&thread, NULL, &PthreadEntry, this);
			if (error != 0) {
				printf("pthread_create(): %s\n", strerror(error));
				exit(1);
			}
		} else {
			id = spawn_thread(&ThreadEntry, "worker", B_NORMAL_PRIORITY, this);
			if (id < 0 || resume_thread(id) != B_OK) {
				printf("spawn_thread(): %s\n", strerror(id));
				exit(1);
			}
		}

		if (!open_self) {
			while (acquire_sem(used) == B_INTERRUPTED) {
			}
		}
	}

	void Finish()
	{
		release_sem(go);
		Join();
	}

	void Join()
	{
		if (id >= 0) {
			status_t result;
			while (wait_for_thread(id, &result) == B_INTERRUPTED) {
			}
		} else
			pthread_join(thread, NULL);
	}
};


/*!	To be called when the thread that had the last destructor of a
	dlclose()d library pending has exited: it has not unloaded the library
	and has not called its termination functions.
*/
static void
check_kept_after_thread_exit(Module& module, int index)
{
	CHECK(image_loaded(index), "module %d: unloaded by the exiting thread",
		index);
	CHECK(module.counters.static_destroyed == 0,
		"module %d: %d static destructors called by the exiting thread",
		index, (int)module.counters.static_destroyed);
}


static void
check_destroyed_and_unloaded(Module& module, int index, int32 destroyed)
{
	unload_kept_libraries();

	CHECK(module.counters.destroyed == destroyed,
		"module %d: %d destructors called, expected %d", index,
		(int)module.counters.destroyed, (int)destroyed);
	CHECK(module.counters.errors == 0, "module %d: %d errors in destructors",
		index, (int)module.counters.errors);
	CHECK(module.counters.static_destroyed == 1,
		"module %d: %d static destructors called, expected 1", index,
		(int)module.counters.static_destroyed);
	CHECK(!image_loaded(index), "module %d still loaded", index);
}


// #pragma mark - cases


/*!	A thread uses the object, the main thread dlclose()s the library, the
	thread exits.
*/
static void
test_other_thread_closes(int round)
{
	Module module;
	if (!module.Open(0))
		return;

	Worker worker;
	worker.modules[0] = &module;
	worker.Start((round & 1) == 0);

	module.Close();
	CHECK(image_loaded(0), "unloaded while a destructor is pending");
	CHECK(module.counters.static_destroyed == 0,
		"static destructors called while a destructor is pending");

	worker.Finish();
	check_kept_after_thread_exit(module, 0);
	check_destroyed_and_unloaded(module, 0, 1);
}


//! A thread loads the library, uses the object, dlclose()s it, and exits.
static void
test_same_thread_closes(int round)
{
	Module module;
	Worker worker;
	worker.modules[0] = &module;
	worker.open_self = true;
	worker.Start((round & 1) == 0);
	worker.Join();

	CHECK(worker.loaded_after_close,
		"unloaded while a destructor is pending");
	check_kept_after_thread_exit(module, 0);
	check_destroyed_and_unloaded(module, 0, 1);
}


//! The same with two libraries: both stay, the destructors run in reverse.
static void
test_two_libraries(int round)
{
	int32 sequence = 1;
	Module modules[2];
	if (!modules[0].Open(0, &sequence) || !modules[1].Open(1, &sequence))
		return;

	Worker worker;
	worker.modules[0] = &modules[0];
	worker.modules[1] = &modules[1];
	worker.Start(true);

	modules[round & 1].Close();
	modules[(round & 1) ^ 1].Close();
	CHECK(image_loaded(0) && image_loaded(1),
		"unloaded while a destructor is pending");

	worker.Finish();
	check_kept_after_thread_exit(modules[0], 0);
	check_kept_after_thread_exit(modules[1], 1);
	check_destroyed_and_unloaded(modules[0], 0, 1);
	check_destroyed_and_unloaded(modules[1], 1, 1);
	CHECK(modules[1].counters.order < modules[0].counters.order,
		"destructors not called in reverse order: %d, %d",
		(int)modules[0].counters.order, (int)modules[1].counters.order);
}


//! The destructor creates another thread_local object of the library.
static void
test_destructor_registers_another(int)
{
	Module module;
	if (!module.Open(0))
		return;

	Worker worker;
	worker.modules[0] = &module;
	worker.flags = TLD_NESTED;
	worker.Start(true);

	module.Close();
	worker.Finish();
	check_kept_after_thread_exit(module, 0);

	CHECK(module.counters.inner_destroyed == 1,
		"%d destructors of the object created in a destructor called",
		(int)module.counters.inner_destroyed);
	check_destroyed_and_unloaded(module, 0, 1);
}


//! Several threads: the library goes with the last one.
static void
test_several_threads(int)
{
	static const int kThreadCount = 8;

	Module module;
	if (!module.Open(0))
		return;

	Worker workers[kThreadCount];
	for (int i = 0; i < kThreadCount; i++) {
		workers[i].modules[0] = &module;
		workers[i].Start((i & 1) == 0);
	}

	module.Close();

	for (int i = 0; i < kThreadCount; i++) {
		CHECK(image_loaded(0), "unloaded with %d threads left",
			kThreadCount - i);
		CHECK(module.counters.destroyed == i, "%d destructors called, not %d",
			(int)module.counters.destroyed, i);
		workers[i].Finish();
	}

	check_kept_after_thread_exit(module, 0);
	check_destroyed_and_unloaded(module, 0, kThreadCount);
}


/*!	dlopen() of a library that only stays for a thread: it is the same, still
	initialized one, and the thread's exit does not unload it anymore.
*/
static void
test_reopen(int)
{
	Module module;
	if (!module.Open(0))
		return;

	Worker worker;
	worker.modules[0] = &module;
	worker.Start(true);

	module.Close();
	if (!module.Reopen(0))
		return;
	CHECK(module.counters.static_destroyed == 0,
		"static destructors called before the library was opened again");

	worker.Finish();
	CHECK(module.counters.destroyed == 1, "%d destructors called",
		(int)module.counters.destroyed);
	unload_kept_libraries();
	CHECK(image_loaded(0), "unloaded though it was opened again");
	CHECK(module.counters.static_destroyed == 0,
		"static destructors called though it was opened again");

	module.Close();
	check_destroyed_and_unloaded(module, 0, 1);
}


/*!	The thread exits while another one is in dlclose(), with the loader lock
	held: the termination function of library b waits for it. That must not
	deadlock.
*/
static void
test_terminator_waits_for_thread(int)
{
	Module modules[2];
	if (!modules[0].Open(0) || !modules[1].Open(1))
		return;

	Worker worker;
	worker.modules[0] = &modules[0];
	worker.Start(false);

	modules[0].Close();
	CHECK(image_loaded(0), "unloaded while a destructor is pending");

	// The static destructor of b releases the thread and waits for it.
	modules[1].join_on_unload(worker.id, worker.go);
	modules[1].Close();
	CHECK(!image_loaded(1), "module 1 still loaded");
	CHECK(modules[0].counters.destroyed == 1, "%d destructors called",
		(int)modules[0].counters.destroyed);

	check_destroyed_and_unloaded(modules[0], 0, 1);
}


/*!	The library's own static destructor waits for a thread of the library
	that had the last destructor pending. It is called by a later dlclose(),
	not by that thread, which could only wait for itself.
*/
static void
test_static_destructor_joins_last_thread(int)
{
	Module module;
	if (!module.Open(0))
		return;

	Worker worker;
	worker.modules[0] = &module;
	worker.Start(false);

	module.join_on_unload(worker.id, worker.go);
	module.Close();
	CHECK(image_loaded(0), "unloaded while a destructor is pending");

	worker.Finish();
	CHECK(module.counters.destroyed == 1, "%d destructors called",
		(int)module.counters.destroyed);
	check_kept_after_thread_exit(module, 0);
	check_destroyed_and_unloaded(module, 0, 1);
}


/*!	The thread is cancelled. The loader must still work afterwards: the
	library's static destructor has a cancellation point, which a cancelled
	thread would not return from.
*/
static void
test_cancelled_thread(int)
{
	Module module;
	if (!module.Open(0))
		return;

	Worker worker;
	worker.modules[0] = &module;
	worker.cancel = true;
	worker.Start(true);

	module.Close();
	CHECK(image_loaded(0), "unloaded while a destructor is pending");

	pthread_cancel(worker.thread);
	worker.Join();
	check_kept_after_thread_exit(module, 0);
	check_destroyed_and_unloaded(module, 0, 1);

	if (module.Open(1))
		module.Close();
}


/*!	A destructor that ends with pthread_exit(): the destructors after it are
	still called, and nothing keeps the libraries afterwards.
*/
static void
test_destructor_calls_pthread_exit(int)
{
	Module modules[2];
	if (!modules[0].Open(0) || !modules[1].Open(1))
		return;

	Worker worker;
	worker.modules[0] = &modules[1];
	worker.modules[1] = &modules[0];
	worker.flags = TLD_NESTED | TLD_PTHREAD_EXIT;
	worker.Start(true);

	modules[0].Close();
	modules[1].Close();
	worker.Finish();

	for (int i = 0; i < 2; i++)
		check_kept_after_thread_exit(modules[i], i);

	for (int i = 0; i < 2; i++) {
		CHECK(modules[i].counters.inner_destroyed == 1,
			"module %d: %d destructors of the object created in a destructor",
			i, (int)modules[i].counters.inner_destroyed);
		check_destroyed_and_unloaded(modules[i], i, 1);
	}
}


//! Called in the thread that forked in a destructor, after its destructors.
static void
check_fork_child(void*)
{
	if (getpid() == sMainTeam)
		return;

	// The child: the other thread's destructor is not pending here, so the
	// library goes. A broken list of destructors would be walked now.
	unload_kept_libraries();
	_exit(image_loaded(0) ? 7 : 0);
}


/*!	A destructor forks while another thread has one pending. In the child the
	destructor returns and the thread exits.
*/
static void
test_fork_in_destructor(int)
{
	Module module;
	if (!module.Open(0))
		return;

	Worker other;
	other.modules[0] = &module;
	other.Start(true);

	Worker worker;
	worker.modules[0] = &module;
	worker.flags = TLD_FORK | TLD_NESTED;
	worker.check_fork_child = true;
	worker.Start(true);

	module.Close();
	module.counters.fork_status = -1;
	fflush(stdout);
	worker.Finish();
	CHECK(module.counters.fork_status == 0, "child: status %#x",
		(int)module.counters.fork_status);
	CHECK(image_loaded(0), "unloaded while a destructor is pending");

	other.Finish();
	check_kept_after_thread_exit(module, 0);
	check_destroyed_and_unloaded(module, 0, 2);
}


/*!	A destructor of the thread dlclose()s the library, before or after the
	library's own destructor was called. Before, the library is kept as for
	any other dlclose(); after, that dlclose() unloads it, nothing is pending.
*/
static void
test_destructor_calls_dlclose(int round)
{
	Module module;
	if (!module.Open(0))
		return;

	Worker worker;
	worker.modules[0] = &module;
	worker.close_in_destructor = (round & 1) == 0 ? 1 : -1;
	worker.Start(true);
	worker.Finish();

	if (worker.close_in_destructor > 0) {
		check_kept_after_thread_exit(module, 0);
	} else {
		CHECK(!image_loaded(0) && module.counters.static_destroyed == 1,
			"not unloaded by a dlclose() with no destructor pending");
	}

	check_destroyed_and_unloaded(module, 0, 1);
}


/*!	The same with load_add_on() and unload_add_on(). An add-on that is kept
	cannot be unloaded a second time.
*/
static void
test_add_on(int)
{
	Module module;
	memset(&module.counters, 0, sizeof(module.counters));
	module.handle = NULL;

	image_id image = load_add_on(sModulePaths[0]);
	if (image < 0) {
		CHECK(false, "load_add_on(): %s", strerror(image));
		return;
	}

	status_t status = get_image_symbol(image, "tld_use", B_SYMBOL_TYPE_TEXT,
		(void**)&module.use);
	if (status != B_OK) {
		CHECK(false, "get_image_symbol(): %s", strerror(status));
		return;
	}

	Worker worker;
	worker.modules[0] = &module;
	worker.Start(true);

	status = unload_add_on(image);
	CHECK(status == B_OK, "unload_add_on(): %s", strerror(status));
	CHECK(image_loaded(0), "unloaded while a destructor is pending");
	status = unload_add_on(image);
	CHECK(status == B_BAD_IMAGE_ID, "second unload_add_on(): %s",
		strerror(status));
	CHECK(image_loaded(0), "unloaded by the second unload_add_on()");

	worker.Finish();
	check_kept_after_thread_exit(module, 0);
	check_destroyed_and_unloaded(module, 0, 1);
}


/*!	fork() while another thread has a destructor pending: that thread does not
	exist in the child, so nothing keeps the library there.
*/
static void
test_fork(int)
{
	Module module;
	if (!module.Open(0))
		return;

	Worker worker;
	worker.modules[0] = &module;
	worker.Start(true);

	fflush(stdout);
	pid_t child = fork();
	if (child == 0) {
		dlclose(module.handle);
		bool ok = !image_loaded(0) && module.counters.static_destroyed == 1
			&& module.counters.destroyed == 0;
		exit(ok ? 0 : 1);
	}

	CHECK(child > 0, "fork(): %s", strerror(errno));
	int status = -1;
	if (child > 0) {
		while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
		}
	}
	CHECK(status == 0, "child: library not unloaded, status %#x", status);

	module.Close();
	CHECK(image_loaded(0), "unloaded while a destructor is pending");
	worker.Finish();
	check_kept_after_thread_exit(module, 0);
	check_destroyed_and_unloaded(module, 0, 1);
}


/*!	dlclose() while the only destructor is being called: it is not pending
	anymore, but the thread is still in the library's code.
*/
static void
test_close_while_destructor_runs(int round)
{
	Module module;
	if (!module.Open(0))
		return;

	module.counters.entered = create_sem(0, "destructor entered");
	module.counters.leave = create_sem(0, "leave destructor");

	Worker worker;
	worker.modules[0] = &module;
	worker.flags = TLD_BLOCK;
	worker.Start((round & 1) == 0);

	// the thread exits, and waits in the destructor
	release_sem(worker.go);
	while (acquire_sem(module.counters.entered) == B_INTERRUPTED) {
	}

	module.Close();
	CHECK(image_loaded(0), "unloaded while a destructor is running");
	unload_kept_libraries();
	CHECK(image_loaded(0),
		"unloaded by another dlclose() while a destructor is running");
	CHECK(module.counters.static_destroyed == 0,
		"static destructors called while a destructor is running");
	CHECK(module.counters.destroyed == 0, "destructor did not wait");

	release_sem(module.counters.leave);
	worker.Join();
	CHECK(module.counters.destroyed == 1, "%d destructors called",
		(int)module.counters.destroyed);
	check_kept_after_thread_exit(module, 0);
	check_destroyed_and_unloaded(module, 0, 1);

	delete_sem(module.counters.entered);
	delete_sem(module.counters.leave);
}


// #pragma mark - exit() order


struct ExitOrderObject {
	ExitOrderObject(const char* name)
		:
		fName(name)
	{
	}

	~ExitOrderObject()
	{
		printf("%s\n", fName);
		fflush(stdout);
	}

private:
	const char*	fName;
};


static Module sExitModule;


static void
exit_order_first_handler()
{
	printf("first atexit handler\n");
	fflush(stdout);
}


static void
exit_order_second_handler()
{
	printf("second atexit handler, library destructors: %d, errors: %d\n",
		(int)sExitModule.counters.destroyed, (int)sExitModule.counters.errors);
	fflush(stdout);
}


/*!	The child process of test_exit_order(): what happens when the main thread
	returns from main().
*/
static int
exit_order_child(bool close)
{
	atexit(&exit_order_first_handler);
	static ExitOrderObject sStaticObject("static object");
	static thread_local ExitOrderObject sThreadObject("thread_local object");
	(void)sStaticObject;
	(void)sThreadObject;

	if (!sExitModule.Open(0))
		return 1;
	sExitModule.use(&sExitModule.counters, TLD_NESTED);
	if (close) {
		sExitModule.Close();
		if (!image_loaded(0)) {
			printf("unloaded while a destructor is pending\n");
			return 1;
		}
	}

	atexit(&exit_order_second_handler);
	return 0;
}


static void
run_child(const char* mode, const char* expected)
{
	char command[B_PATH_NAME_LENGTH * 2 + 64];
	snprintf(command, sizeof(command), "\"%s\" %s \"%s\" 2>&1", sProgramPath,
		mode, sModulePaths[0]);

	fflush(stdout);
	FILE* pipe = popen(command, "r");
	if (pipe == NULL) {
		CHECK(false, "popen(): %s", strerror(errno));
		return;
	}

	char output[1024];
	size_t length = fread(output, 1, sizeof(output) - 1, pipe);
	output[length] = '\0';
	int status = pclose(pipe);

	CHECK(status == 0, "child exited with status %#x", status);
	CHECK(strcmp(output, expected) == 0, "unexpected output:\n%s", output);
}


/*!	The thread_local objects of the main thread are destroyed before the
	static ones and before any atexit() handler is called, also those of a
	library that has been dlclose()d.
*/
static void
test_exit_order(int round)
{
	run_child((round & 1) == 0 ? "--exit-order" : "--exit-order-closed",
		"thread_local object\n"
		"second atexit handler, library destructors: 1, errors: 0\n"
		"static object\n"
		"first atexit handler\n");
}


static Worker* sExitWorker;


//! A static object whose destructor waits for a thread, as a thread pool does.
struct ExitJoiner {
	~ExitJoiner()
	{
		if (sExitWorker == NULL)
			return;

		sExitWorker->Finish();
		printf("worker joined, library destructors: %d, errors: %d\n",
			(int)sExitModule.counters.destroyed,
			(int)sExitModule.counters.errors);
		fflush(stdout);
	}
};

static ExitJoiner sExitJoiner;


/*!	The child process of test_exit_joins_thread(): the main thread returns
	from main() while a thread has the last destructor of a library that was
	dlclose()d.
*/
static int
exit_join_child()
{
	alarm(60);

	if (!sExitModule.Open(0))
		return 1;

	// exit() destroys the static objects in the reverse order, those of the
	// library first.
	Worker* worker = new Worker;
	worker->modules[0] = &sExitModule;
	worker->flags = TLD_AFTER_STATICS;
	worker->Start(true);
	sExitModule.Close();

	sExitWorker = worker;
	return 0;
}


/*!	exit() calls the static destructors with its lock held. One of them waits
	for a thread that has yet to call the last destructor of a library that
	was dlclose()d: the thread must not need that lock, or the loader's.
*/
static void
test_exit_joins_thread(int)
{
	run_child("--exit-join",
		"worker joined, library destructors: 1, errors: 0\n");
}


// #pragma mark -


struct TestCase {
	const char*	name;
	void		(*function)(int round);
	int			rounds;
};

static const TestCase kTestCases[] = {
	{ "other thread closes", &test_other_thread_closes, 200 },
	{ "same thread closes", &test_same_thread_closes, 50 },
	{ "two libraries", &test_two_libraries, 50 },
	{ "destructor registers another", &test_destructor_registers_another,
		50 },
	{ "several threads", &test_several_threads, 20 },
	{ "reopen", &test_reopen, 20 },
	{ "terminator waits for thread", &test_terminator_waits_for_thread, 20 },
	{ "fork", &test_fork, 10 },
	{ "exit order", &test_exit_order, 4 },
	{ "static destructor joins last thread",
		&test_static_destructor_joins_last_thread, 20 },
	{ "cancelled thread", &test_cancelled_thread, 20 },
	{ "destructor calls pthread_exit", &test_destructor_calls_pthread_exit,
		20 },
	{ "fork in destructor", &test_fork_in_destructor, 10 },
	{ "destructor calls dlclose", &test_destructor_calls_dlclose, 20 },
	{ "add-on", &test_add_on, 20 },
	{ "exit joins thread", &test_exit_joins_thread, 4 },
	{ "dlclose while destructor runs", &test_close_while_destructor_runs,
		50 }
};


int
main(int argc, char** argv)
{
	sProgramPath = argv[0];

	if (argc == 3 && strncmp(argv[1], "--exit-", 7) == 0) {
		strlcpy(sModulePaths[0], argv[2], sizeof(sModulePaths[0]));
		if (strcmp(argv[1], "--exit-join") == 0)
			return exit_join_child();
		return exit_order_child(strcmp(argv[1], "--exit-order-closed") == 0);
	}

	sMainTeam = getpid();
	pthread_key_create(&sForkKey, &check_fork_child);

	// the program's path, for test_exit_order(), and its directory
	char directory[B_PATH_NAME_LENGTH];
	image_info info;
	int32 cookie = 0;
	directory[0] = '\0';
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (info.type == B_APP_IMAGE) {
			strlcpy(directory, info.name, sizeof(directory));
			sProgramPath = strdup(info.name);
			break;
		}
	}

	if (argc > 1 && argv[1][0] != '\0') {
		strlcpy(directory, argv[1], sizeof(directory));
	} else {
		char* slash = strrchr(directory, '/');
		if (slash == NULL) {
			printf("cannot tell the program's directory\n");
			return 1;
		}
		*slash = '\0';
	}

	for (int i = 0; i < 2; i++) {
		snprintf(sModulePaths[i], sizeof(sModulePaths[i]), "%s/%s", directory,
			kModuleNames[i]);
	}

	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = &fatal_signal;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGALRM, &action, NULL);

	const int caseCount = sizeof(kTestCases) / sizeof(kTestCases[0]);
	const int onlyCase = argc > 2 ? atoi(argv[2]) : 0;
	for (int i = 0; i < caseCount; i++) {
		if (onlyCase != 0 && onlyCase != i + 1)
			continue;

		const TestCase& testCase = kTestCases[i];
		sCurrentCase = testCase.name;
		int failuresBefore = sFailures;

		alarm(120);
		for (int round = 0; round < testCase.rounds; round++) {
			testCase.function(round);
			if (sFailures - failuresBefore >= 5) {
				// do not repeat the same message 200 times
				break;
			}
		}
		alarm(0);

		printf("%s: %s (%d rounds)\n",
			sFailures == failuresBefore ? "ok" : "FAILED", testCase.name,
			testCase.rounds);
		fflush(stdout);
	}

	if (sFailures != 0) {
		printf("thread_local_dlclose_test: %d failure(s)\n", sFailures);
		return 1;
	}

	printf("thread_local_dlclose_test: PASS\n");
	return 0;
}
