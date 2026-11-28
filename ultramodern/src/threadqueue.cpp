#include <cassert>
#include <cstdio>
#include <mutex>

#include "ultramodern/ultramodern.hpp"

static PTR(OSThread) running_queue_impl = NULLPTR;

std::recursive_mutex& ultramodern::guest_state_mutex() {
    static std::recursive_mutex mutex;
    return mutex;
}

namespace {
struct GuestStateLock {
    std::lock_guard<std::recursive_mutex> guard;
    GuestStateLock() : guard(ultramodern::guest_state_mutex()) {}
};
} // namespace
// Captured so the stall dump (which runs on a non-guest thread) can resolve
// guest pointers. Every queue operation already carries it.
static uint8_t* scars_rdram_for_dump = nullptr;

// Stall diagnostics: the running queue holds threads that have been *scheduled*
// but not yet signalled. If it is non-empty and every guest thread is parked,
// nothing can ever dispatch them.
extern "C" uint8_t* scars_rdram_ptr() {
    return scars_rdram_for_dump;
}

void scars_dump_running_queue() {
    std::fprintf(stderr, "[stall]   running queue:");
    if (scars_rdram_for_dump == nullptr) {
        std::fprintf(stderr, " (no rdram yet)\n");
        return;
    }
    int guard = 0;
    for (PTR(OSThread) it = running_queue_impl; it != NULLPTR && guard < 32; guard++) {
        // Guest pointers are 32-bit KSEG addresses; they have to be masked into
        // the RDRAM window before being used as an offset. Adding them raw
        // (0x803xxxxx) reads far outside the allocation and crashes - this was
        // the crash attributed to the game.
        OSThread* t = reinterpret_cast<OSThread*>(scars_rdram_for_dump + (it & 0x1FFFFFFF));
        std::fprintf(stderr, " T%d(pri=%d,state=%d)", t->id, t->priority, (int)t->state);
        it = t->next;
    }
    std::fprintf(stderr, "\n");
}

static PTR(OSThread)* queue_to_ptr(RDRAM_ARG PTR(PTR(OSThread)) queue) {
    if (queue == ultramodern::running_queue) {
        return &running_queue_impl;
    }
    return TO_PTR(PTR(OSThread), queue);
}

// Every guest thread passes through a queue operation, so this is a complete
// registry without touching thread creation: id -> guest pointer.
static PTR(OSThread) scars_thread_registry[32] = {};

static void scars_register_thread(PTR(OSThread) t_) {
    if (t_ == NULLPTR) {
        return;
    }
    OSThread* t = reinterpret_cast<OSThread*>(scars_rdram_for_dump + (t_ & 0x1FFFFFFF));
    const uint32_t id = t->id;
    if (id < 32) {
        scars_thread_registry[id] = t_;
    }
}

void scars_dump_threads() {
    std::fprintf(stderr, "[stall]   threads:");
    for (uint32_t id = 0; id < 32; id++) {
        if (scars_thread_registry[id] == NULLPTR) {
            continue;
        }
        OSThread* t = reinterpret_cast<OSThread*>(scars_rdram_for_dump + (scars_thread_registry[id] & 0x1FFFFFFF));
        const char* state = "?";
        switch ((int)t->state) {
            case 0: state = "STOPPED"; break;
            case 1: state = "RUNNABLE"; break;
            case 2: state = "RUNNING"; break;
            case 4: state = "WAITING"; break;
            case 8: state = "QUEUED"; break;
            default: break;
        }
        std::fprintf(stderr, " T%d(pri=%d,%s)", (int)id, (int)t->priority, state);
    }
    std::fprintf(stderr, "\n");
}

void ultramodern::thread_queue_insert(RDRAM_ARG PTR(PTR(OSThread)) queue_, PTR(OSThread) toadd_) {
    GuestStateLock lock;
    scars_rdram_for_dump = rdram;
    scars_register_thread(toadd_);
    PTR(OSThread)* cur = queue_to_ptr(PASS_RDRAM queue_);
    OSThread* toadd = TO_PTR(OSThread, toadd_); 
    debug_printf("[Thread Queue] Inserting thread %d into queue 0x%08X\n", toadd->id, (uintptr_t)queue_);

    // Inserting a thread that is already queued would make it run twice later.
    // do_recv() re-registers on each wake-up, so this has to be idempotent.
    for (PTR(OSThread) it = *cur; it != NULLPTR; it = TO_PTR(OSThread, it)->next) {
        if (it == toadd_) {
            return;
        }
    }
    while (*cur && TO_PTR(OSThread, *cur)->priority > toadd->priority) {
        cur = &TO_PTR(OSThread, *cur)->next;
    }
    toadd->next = (*cur);
    toadd->queue = queue_;
    *cur = toadd_;

    debug_printf("  Contains:");
    cur = queue_to_ptr(PASS_RDRAM queue_);
    while (*cur) {
        debug_printf("%d (%d) ", TO_PTR(OSThread, *cur)->id, TO_PTR(OSThread, *cur)->priority);
        cur = &TO_PTR(OSThread, *cur)->next;
    }
    debug_printf("\n");
}

PTR(OSThread) ultramodern::thread_queue_pop(RDRAM_ARG PTR(PTR(OSThread)) queue_) {
    GuestStateLock lock;
    PTR(OSThread)* queue = queue_to_ptr(PASS_RDRAM queue_);
    PTR(OSThread) ret = *queue;
    // Popping an empty queue has to be a no-op: callers poll it (the idle loop
    // runs whatever became runnable, which may legitimately be nothing).
    if (ret == NULLPTR) {
        return NULLPTR;
    }
    *queue = TO_PTR(OSThread, ret)->next;
    TO_PTR(OSThread, ret)->queue = NULLPTR;
    debug_printf("[Thread Queue] Popped thread %d from queue 0x%08X\n", TO_PTR(OSThread, ret)->id, (uintptr_t)queue_);
    return ret;
}

bool ultramodern::thread_queue_remove(RDRAM_ARG PTR(PTR(OSThread)) queue_, PTR(OSThread) t_) {
    GuestStateLock lock;
    // The old implementation re-resolved the head on every iteration instead of
    // advancing through the links, so it could only ever remove the head and
    // spun forever on any list whose head had a successor. A blocked thread that
    // could not be removed stayed registered on a queue it was no longer waiting
    // for; a later delivery then "woke" that stale entry and left the real
    // waiter asleep (the observed deadlock).
    PTR(OSThread)* cur = queue_to_ptr(PASS_RDRAM queue_);
    while (*cur != NULLPTR) {
        if (*cur == t_) {
            *cur = TO_PTR(OSThread, *cur)->next;
            TO_PTR(OSThread, t_)->queue = NULLPTR;
            return true;
        }
        cur = &TO_PTR(OSThread, *cur)->next;
    }

    return false;
}

bool ultramodern::thread_queue_empty(RDRAM_ARG PTR(PTR(OSThread)) queue_) {
    GuestStateLock lock;
    PTR(OSThread)* queue = queue_to_ptr(PASS_RDRAM queue_);
    return *queue == NULLPTR;
}

PTR(OSThread) ultramodern::thread_queue_peek(RDRAM_ARG PTR(PTR(OSThread)) queue_) {
    GuestStateLock lock;
    PTR(OSThread)* queue = queue_to_ptr(PASS_RDRAM queue_);
    return *queue;
}
