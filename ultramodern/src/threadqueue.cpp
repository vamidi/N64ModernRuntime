#include <cassert>
#include <cstdio>

#include "ultramodern/ultramodern.hpp"

static PTR(OSThread) running_queue_impl = NULLPTR;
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
    int guard = 0;
    for (PTR(OSThread) it = running_queue_impl; it != NULLPTR && guard < 32; guard++) {
        OSThread* t = reinterpret_cast<OSThread*>(scars_rdram_for_dump + it);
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

void ultramodern::thread_queue_insert(RDRAM_ARG PTR(PTR(OSThread)) queue_, PTR(OSThread) toadd_) {
    scars_rdram_for_dump = rdram;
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
    debug_printf("[Thread Queue] Removing thread %d from queue 0x%08X\n", TO_PTR(OSThread, t_)->id, (uintptr_t)queue_);

    PTR(PTR(OSThread)) cur = queue_;
    while (cur != NULLPTR) {
        PTR(OSThread)* cur_ptr = queue_to_ptr(PASS_RDRAM queue_);
        if (*cur_ptr == t_) {
            *cur_ptr = TO_PTR(OSThread, *cur_ptr)->next;
            return true;
        }
        cur = TO_PTR(OSThread, *cur_ptr)->next;
    }

    return false;
}

bool ultramodern::thread_queue_empty(RDRAM_ARG PTR(PTR(OSThread)) queue_) {
    PTR(OSThread)* queue = queue_to_ptr(PASS_RDRAM queue_);
    return *queue == NULLPTR;
}

PTR(OSThread) ultramodern::thread_queue_peek(RDRAM_ARG PTR(PTR(OSThread)) queue_) {
    PTR(OSThread)* queue = queue_to_ptr(PASS_RDRAM queue_);
    return *queue;
}
