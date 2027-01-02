#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the production TCP shutdown close path across:
  1. net_socket.cpp: socket_shutdown_tcp_connections() (filtering, lock order,
     backlog connected_children, weak-ref refcount=0 skip, >16 batch, OOM
     fallback, NULL-guard safety, refcount balance).
  2. socket.cpp: socket_shutdown_connections() (no lazy load when unloaded,
     consumer refcount pinning under sLock, unlock before calling into stack,
     NULL shutdown_connections guard).
  3. shutdown.cpp: system_shutdown() (sync() runs before TCP teardown, bounded
     200 ms drain and worker timeout when a driver blocks, zero drain when 0
     sockets close).
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = (Path(os.environ['SOURCE_ROOT']) if 'SOURCE_ROOT' in os.environ
        else Path(__file__).resolve().parents[4])

net_socket_src = (
    root / 'src/add-ons/kernel/network/stack/net_socket.cpp').read_text()
socket_src = (root / 'src/system/kernel/fs/socket.cpp').read_text()
shutdown_src = (root / 'src/system/kernel/shutdown.cpp').read_text()


def extract_function(source, start_marker, body_marker=None):
    index = source.index(body_marker or start_marker)
    start = source.rindex(start_marker, 0, index + 1)
    return source[start:source.index('\n}', index) + 2]


def extract_block(source, start_marker, end_marker):
    start = source.index(start_marker)
    end = source.index(end_marker, start)
    end = source.index('\n}', end) + 2
    return source[start:end]


tcp_shutdown_impl = extract_block(
    net_socket_src,
    'static bool\nis_tcp_socket(',
    'socket_shutdown_tcp_connections()')
socket_interface_impl = extract_block(
    socket_src,
    'static net_stack_interface_module_info* sStackInterface',
    'put_stack_interface_module()')
socket_shutdown_impl = extract_function(
    socket_src,
    'size_t\n',
    'socket_shutdown_connections(')
# Avoid nested slice stopping early on helper '\n}': grab up to '}	// namespace'
ns_start = shutdown_src.index('namespace {')
ns_end = shutdown_src.index('}\t// namespace', ns_start) + len('}\t// namespace')
shutdown_ns_impl = shutdown_src[ns_start:ns_end]
system_shutdown_impl = extract_function(
    shutdown_src,
    'status_t\n',
    'system_shutdown(bool reboot)')

prelude = r'''
#include <assert.h>
#include <new>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int status_t;
typedef int int32;
typedef unsigned int uint32;
typedef int64_t bigtime_t;
typedef int32 team_id;
typedef int32 sem_id;
typedef int32 thread_id;
typedef int32 (*thread_func)(void*);

#define B_OK 0
#define B_ERROR (-1)
#define B_NO_MEMORY (-2)
#define B_TIMED_OUT (-3)
#define B_BUSY (-4)
#define B_SYSTEM_TEAM 1
#define B_NORMAL_PRIORITY 10
#define B_RELATIVE_TIMEOUT 1

#define AF_INET 1
#define AF_INET6 2
#define AF_UNIX 3
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOCK_RAW 3
#define IPPROTO_TCP 6
#define IPPROTO_UDP 17
#define SHUT_RDWR 2
#define KDEBUG 1
#define NET_STACK_INTERFACE_MODULE_NAME "network/stack/kernel_interface/v1"

struct mutex { const char* name; bool locked; };
struct rw_lock { const char* name; int readers; bool writer; };
#define RW_LOCK_INITIALIZER(name) { name, 0, false }

struct MutexLocker {
    mutex& fLock;
    bool fLocked;
    MutexLocker(mutex& lock) : fLock(lock), fLocked(true) {
        assert(!fLock.locked); fLock.locked = true;
    }
    ~MutexLocker() { Unlock(); }
    void Unlock() {
        if (fLocked) { assert(fLock.locked); fLock.locked = false; fLocked = false; }
    }
};

struct ReadLocker {
    rw_lock& fLock;
    bool fLocked;
    ReadLocker(rw_lock& lock) : fLock(lock), fLocked(true) {
        assert(!fLock.writer); fLock.readers++;
    }
    ~ReadLocker() { Unlock(); }
    void Unlock() {
        if (fLocked) { assert(fLock.readers > 0); fLock.readers--; fLocked = false; }
    }
};

struct WriteLocker {
    rw_lock& fLock;
    bool fLocked;
    WriteLocker(rw_lock& lock) : fLock(lock), fLocked(true) {
        assert(!fLock.writer && fLock.readers == 0); fLock.writer = true;
    }
    ~WriteLocker() { Unlock(); }
    void Unlock() {
        if (fLocked) { assert(fLock.writer); fLock.writer = false; fLocked = false; }
    }
};

static int32 atomic_add(int32* value, int32 delta)
{
    int32 old = *value; *value += delta; assert(*value >= 0); return old;
}
static int32 atomic_get(int32* value) { return *value; }
static void atomic_set(int32* value, int32 newValue) { *value = newValue; }
static int32 atomic_test_and_set(int32* value, int32 newValue, int32 testAgainst)
{
    int32 old = *value;
    if (old == testAgainst)
        *value = newValue;
    return old;
}
static void memory_write_barrier() {}

struct spinlock { bool locked; };
struct InterruptsSpinLocker {
    spinlock& fLock;
    InterruptsSpinLocker(spinlock& lock) : fLock(lock) {
        assert(!fLock.locked); fLock.locked = true;
    }
    ~InterruptsSpinLocker() { assert(fLock.locked); fLock.locked = false; }
};

static bool sFailMalloc = false;
static void* test_malloc(size_t size) { return sFailMalloc ? NULL : ::malloc(size); }
#define malloc test_malloc

template<typename T>
struct SimpleList {
    T* head = NULL;
    T* tail = NULL;
    struct Iterator {
        T* current;
        T* Next() {
            T* item = current;
            if (current != NULL) current = current->next_in_list;
            return item;
        }
    };
    void Add(T* item) {
        item->next_in_list = NULL;
        if (tail == NULL) head = tail = item;
        else { tail->next_in_list = item; tail = item; }
    }
    void Clear() { head = tail = NULL; }
    Iterator GetIterator() { return Iterator{ head }; }
};

struct net_protocol {};
struct net_protocol_module_info { status_t (*shutdown)(net_protocol*, int); };
struct net_socket {
    net_protocol* first_protocol;
    net_protocol_module_info* first_info;
    int family, type, protocol;
};
struct net_socket_private;
typedef SimpleList<net_socket_private> SocketList;
struct net_socket_private : net_socket {
    net_socket_private* next_in_list;
    SocketList connected_children;
    mutex lock;
    uint32 child_count;
    bool is_connected;
    int refcount;
    int shutdown_calls;
    int last_shutdown_dir;
};

static SocketList sSocketList;
static mutex sSocketLock = { "sSocketLock", false };

// Matches real net_socket_private WeakPointer semantics: refcount == 0 cannot be revived.
static bool socket_acquire(net_socket* _socket)
{
    net_socket_private* socket = (net_socket_private*)_socket;
    if (socket->refcount <= 0)
        return false;
    socket->refcount++;
    return true;
}

static bool socket_release(net_socket* _socket)
{
    net_socket_private* socket = (net_socket_private*)_socket;
    assert(socket->refcount > 0);
    socket->refcount--;
    return socket->refcount == 0;
}

struct module_info {};
struct net_stack_interface_module_info {
    module_info info;
    size_t (*shutdown_connections)();
};
static int sModuleLoads = 0, sModuleUnloads = 0;
static status_t get_module(const char*, module_info**) { sModuleLoads++; return B_ERROR; }
static status_t put_module(const char*) { sModuleUnloads++; return B_OK; }

// shutdown.cpp hooks & worker simulation
static bool gKernelShutdown = false;
static spinlock sShutdownHooksLock = { false };
static int32 sShutdownInProgress = 0;
static bigtime_t sNow = 1000000, sSnoozed = 0, sWorkerDelay = 0;
static bool sWorkerTimedOut = false, sSecondSyncTimedOut = false;
static int sSyncCalls = 0, sArchShutdownCalls = 0, sKillTeamCalls = 0;
static int sShutdownHooksCalls = 0, sAbortHooksCalls = 0;
static int sEventOrder = 0, sSocketShutdownOrder = 0, sSyncOrder = 0, sShutdownHooksOrder = 0, sArchShutdownOrder = 0;
static int sLiveSemCount = 0;
static thread_func sPendingFn = NULL;
static void* sPendingArg = NULL;
static bool sWorkerDone = false;

static void run_shutdown_hooks(bool) { sShutdownHooksCalls++; sShutdownHooksOrder = ++sEventOrder; }
static void abort_shutdown_hooks(bool) { sAbortHooksCalls++; }

struct team_info { team_id team; };
static status_t get_next_team_info(int32* cookie, team_info* info) {
    if (*cookie == 0) { *cookie = 1; info->team = B_SYSTEM_TEAM; return B_OK; }
    if (*cookie == 1) { *cookie = 2; info->team = 42; return B_OK; }
    return B_ERROR;
}
static status_t kill_team(team_id team) { assert(team != B_SYSTEM_TEAM); sKillTeamCalls++; return B_OK; }
static sem_id create_sem(int32, const char*) { sLiveSemCount++; sWorkerDone = false; return 1; }
static status_t delete_sem(sem_id) { sLiveSemCount--; assert(sLiveSemCount >= 0); return B_OK; }
static status_t release_sem(sem_id) { sWorkerDone = true; return B_OK; }
static thread_id spawn_kernel_thread(thread_func fn, const char*, int32, void* arg) {
    sPendingFn = fn; sPendingArg = arg; return 100;
}
static status_t resume_thread(thread_id) {
    if (sPendingFn != NULL) {
        thread_func fn = sPendingFn; void* arg = sPendingArg; sPendingFn = NULL;
        fn(arg);
    }
    return B_OK;
}
static status_t acquire_sem_etc(sem_id, int32, uint32, bigtime_t timeout) {
    if (sSecondSyncTimedOut && sSyncCalls >= 2) {
        sNow += timeout;
        return B_TIMED_OUT;
    }
    if (sWorkerTimedOut && sSyncCalls == 1 && sArchShutdownCalls == 0 && sSocketShutdownOrder > 0) {
        sNow += timeout;
        return B_TIMED_OUT;
    }
    sNow += sWorkerDelay;
    return sWorkerDone ? B_OK : B_TIMED_OUT;
}
static bigtime_t system_time() { return sNow; }
static status_t snooze(bigtime_t d) { assert(d > 0); sSnoozed += d; sNow += d; return B_OK; }
static void sync() { sSyncCalls++; sSyncOrder = ++sEventOrder; }
static status_t arch_cpu_shutdown(bool) { sArchShutdownCalls++; sArchShutdownOrder = ++sEventOrder; return B_OK; }
size_t socket_shutdown_connections();
'''

harness = r'''
static net_socket_private* sCurrentExpectedParent = NULL;
static status_t mock_tcp_shutdown(net_protocol* protocol, int direction)
{
    assert(!sSocketLock.locked);
    if (sCurrentExpectedParent != NULL) assert(!sCurrentExpectedParent->lock.locked);
    net_socket_private* s = (net_socket_private*)protocol;
    assert(s->refcount >= 1);
    s->shutdown_calls++;
    s->last_shutdown_dir = direction;
    return B_OK;
}
static net_protocol_module_info sMockTcpOps = { mock_tcp_shutdown };
static net_protocol_module_info sMockNullOps = { NULL };

static void init_socket(net_socket_private* s, int fam, int typ, int proto,
    bool conn, int refs = 1, net_protocol_module_info* ops = &sMockTcpOps)
{
    *s = {};
    s->first_protocol = (net_protocol*)s;
    s->first_info = ops;
    s->family = fam; s->type = typ; s->protocol = proto;
    s->lock = { "socket", false };
    s->is_connected = conn;
    s->refcount = refs;
}

static void test_net_socket_and_batching()
{
    sSocketList.Clear(); sFailMalloc = false;
    net_socket_private tcp4, tcp6, udp4, unix_s, listener, child_ok, child_dead, dead_tcp, null_op;
    init_socket(&tcp4, AF_INET, SOCK_STREAM, 0, true);
    init_socket(&tcp6, AF_INET6, SOCK_STREAM, IPPROTO_TCP, true);
    init_socket(&udp4, AF_INET, SOCK_DGRAM, IPPROTO_UDP, true);
    init_socket(&unix_s, AF_UNIX, SOCK_STREAM, 0, true);
    init_socket(&listener, AF_INET, SOCK_STREAM, IPPROTO_TCP, false);
    listener.child_count = 2;
    init_socket(&child_ok, AF_INET, SOCK_STREAM, IPPROTO_TCP, true);
    init_socket(&child_dead, AF_INET, SOCK_STREAM, IPPROTO_TCP, true, 0);
    init_socket(&dead_tcp, AF_INET, SOCK_STREAM, IPPROTO_TCP, true, 0);
    init_socket(&null_op, AF_INET, SOCK_STREAM, IPPROTO_TCP, true, 1, &sMockNullOps);
    listener.connected_children.Add(&child_ok);
    listener.connected_children.Add(&child_dead);
    sCurrentExpectedParent = &listener;
    net_socket_private* all_socks[] = {&tcp4, &tcp6, &udp4, &unix_s, &listener, &dead_tcp, &null_op};
    for (size_t i = 0; i < sizeof(all_socks) / sizeof(all_socks[0]); i++)
        sSocketList.Add(all_socks[i]);

    assert(socket_shutdown_tcp_connections() == 3);
    sCurrentExpectedParent = NULL;
    assert(tcp4.shutdown_calls == 1 && tcp4.last_shutdown_dir == SHUT_RDWR && tcp4.refcount == 1);
    assert(tcp6.shutdown_calls == 1 && tcp6.refcount == 1);
    assert(child_ok.shutdown_calls == 1 && child_ok.refcount == 1);
    assert(udp4.shutdown_calls == 0 && unix_s.shutdown_calls == 0 && listener.shutdown_calls == 0);
    assert(dead_tcp.shutdown_calls == 0 && child_dead.shutdown_calls == 0 && null_op.shutdown_calls == 0);

    // >16 heap batch and OOM fallback to 16-entry stack batch
    sSocketList.Clear();
    net_socket_private* batch = new net_socket_private[25];
    for (int i = 0; i < 25; i++) { init_socket(&batch[i], AF_INET, SOCK_STREAM, IPPROTO_TCP, true); sSocketList.Add(&batch[i]); }
    assert(socket_shutdown_tcp_connections() == 25);
    sFailMalloc = true;
    for (int i = 0; i < 25; i++) { batch[i].shutdown_calls = 0; }
    assert(socket_shutdown_tcp_connections() == 16);

    // Idle listeners / unconnected TCP sockets before connected ones must not starve the OOM 16-slot batch
    sSocketList.Clear();
    net_socket_private idle_listeners[20];
    for (int i = 0; i < 20; i++) {
        init_socket(&idle_listeners[i], AF_INET, SOCK_STREAM, IPPROTO_TCP, false);
        sSocketList.Add(&idle_listeners[i]);
    }
    for (int i = 0; i < 4; i++) {
        batch[i].shutdown_calls = 0;
        sSocketList.Add(&batch[i]);
    }
    assert(socket_shutdown_tcp_connections() == 4);
    sFailMalloc = false;
    delete[] batch;
}

static size_t sMockClosed = 0;
static int sMockCalls = 0;
static size_t mock_stack_shutdown() {
    assert(sLock.readers == 0 && !sLock.writer && sStackInterfaceConsumers >= 1);
    sMockCalls++; sSocketShutdownOrder = ++sEventOrder; return sMockClosed;
}

static void reset_sd() {
    gKernelShutdown = false; sShutdownInProgress = 0; sNow = 1000000; sSnoozed = 0; sWorkerDelay = 0;
    sWorkerTimedOut = false; sSecondSyncTimedOut = false; sSyncCalls = 0; sArchShutdownCalls = 0; sKillTeamCalls = 0;
    sShutdownHooksCalls = 0; sAbortHooksCalls = 0;
    sEventOrder = 0; sSocketShutdownOrder = 0; sSyncOrder = 0; sShutdownHooksOrder = 0; sArchShutdownOrder = 0;
    sMockCalls = 0; sLiveSemCount = 0;
}

static void test_shutdown_order_and_worker()
{
    sStackInterface = NULL; sStackInterfaceConsumers = 0;
    assert(socket_shutdown_connections() == 0 && sModuleLoads == 0);

    net_stack_interface_module_info mod = { {}, mock_stack_shutdown };
    sStackInterface = &mod; sStackInterfaceConsumers = 1;

    // 0 sockets -> no extra snooze and no second sync; sync() strictly before TCP teardown before driver shutdown hooks
    reset_sd(); sMockClosed = 0;
    assert(system_shutdown(false) == B_OK && sLiveSemCount == 0 && sSyncCalls == 1 && sShutdownInProgress == 0);
    assert(sSyncOrder < sSocketShutdownOrder && sSocketShutdownOrder < sShutdownHooksOrder
        && sShutdownHooksOrder < sArchShutdownOrder && sSnoozed == 0);

    // Reboot with closed sockets + 40 ms worker -> kills user teams first, drains remaining 160 ms, no 2nd sync needed
    reset_sd(); sMockClosed = 2; sWorkerDelay = 40000;
    assert(system_shutdown(true) == B_OK && sLiveSemCount == 0 && sSyncCalls == 1 && sShutdownInProgress == 0);
    assert(sKillTeamCalls == 1 && sSyncOrder < sSocketShutdownOrder && sSocketShutdownOrder < sShutdownHooksOrder
        && sShutdownHooksOrder < sArchShutdownOrder && sSnoozed == 160000);

    // Power-off with closed sockets -> 200 ms drain plus bounded second sync() before driver shutdown hooks and arch_cpu_shutdown()
    reset_sd(); sMockClosed = 2; sWorkerDelay = 40000;
    assert(system_shutdown(false) == B_OK && sLiveSemCount == 0 && sSyncCalls == 2 && sShutdownInProgress == 0);
    assert(sKillTeamCalls == 0 && sSocketShutdownOrder < sSyncOrder && sSyncOrder < sShutdownHooksOrder
        && sShutdownHooksOrder < sArchShutdownOrder);

    // Stalled NIC driver hits 200 ms timeout and stalled 2nd sync() hits 200 ms timeout cleanly without hanging power-off
    reset_sd(); sMockClosed = 2; sWorkerTimedOut = true; sSecondSyncTimedOut = true;
    assert(system_shutdown(false) == B_OK && sLiveSemCount == 0 && sArchShutdownCalls == 1 && sSyncCalls == 2 && sSnoozed == 0);
}

int main() {
    (void)&get_stack_interface_module;
    test_net_socket_and_batching();
    test_shutdown_order_and_worker();
    printf("tcp_shutdown_close_test: all assertions passed\n");
    return 0;
}
'''

program = '\n'.join([prelude, tcp_shutdown_impl, socket_interface_impl, socket_shutdown_impl, shutdown_ns_impl, system_shutdown_impl, harness])
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / 'test.cpp'
    exe = Path(tmp) / 'test'
    src.write_text(program)
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
