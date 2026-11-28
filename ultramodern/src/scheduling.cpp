#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "ultramodern/ultramodern.hpp"

// Defined in mesgqueue.cpp: true while the current guest thread is pumping host
// messages from inside a receive (it rechecks the queue immediately after).
namespace ultramodern {
bool in_recv_pump();
}

namespace {
constexpr uint32_t kSchedRecordCount = 8192;
struct SchedRecord {
    std::atomic<uint32_t> next{0};
    char lines[kSchedRecordCount][160];
};
SchedRecord sched_records;
std::mutex sched_records_mutex;
} // namespace

void ultramodern::detail::sched_record(const char* fmt, ...) {
    char buffer[160];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);

    static char last_line[160] = {};
    static uint32_t repeats = 0;

    {
        std::lock_guard lock{sched_records_mutex};
        // Coalesce identical consecutive lines: a stalled run produces thousands
        // of "DROP full" messages, which would otherwise flush the whole window.
        if (std::strcmp(last_line, buffer) == 0) {
            repeats++;
        }
        else {
            if (repeats != 0) {
                const uint32_t slot = sched_records.next.fetch_add(1, std::memory_order_relaxed) % kSchedRecordCount;
                std::snprintf(sched_records.lines[slot], sizeof(sched_records.lines[slot]),
                    "  (previous line repeated %u more times)\n", repeats);
                repeats = 0;
            }
            const uint32_t slot = sched_records.next.fetch_add(1, std::memory_order_relaxed) % kSchedRecordCount;
            std::memcpy(sched_records.lines[slot], buffer, sizeof(buffer));
            std::memcpy(last_line, buffer, sizeof(last_line));
        }
    }
    if (sched_trace_enabled()) {
        std::fputs(buffer, stderr);
    }
}

void scars_dump_running_queue();
void scars_dump_threads();
size_t scars_external_queue_size();

// Event queues registered by the game (index = OS_EVENT_*), so a stall dump can
// show whether a queue is full and whether anyone is even blocked on it.
static uint32_t scars_ev_queues[32] = {};

void scars_note_event_queue(int event_id, uint32_t mq) {
    if (event_id >= 0 && event_id < 32) {
        scars_ev_queues[event_id] = mq;
    }
}

extern "C" uint8_t* scars_rdram_ptr();

static void scars_dump_event_queues() {
    static const char* names[32] = {
        "SW1", "SW2", "CART", "COUNTER", "SP", "SI", "AI", "VI",
        "PI", "DP", "CPU_BREAK", "SP_BREAK", "FAULT", "THREADSTATUS", "PRENMI"
    };
    std::fprintf(stderr, "[stall]   host message queue: %zu pending\n", scars_external_queue_size());
    std::fprintf(stderr, "[stall]   queue table: SP=%08X AI=%08X VI=%08X DP=%08X SI=%08X\n",
        scars_ev_queues[4], scars_ev_queues[6], scars_ev_queues[7], scars_ev_queues[9], scars_ev_queues[5]);
    for (int id = 0; id < 15; id++) {
        const uint32_t addr = scars_ev_queues[id];
        if (addr == 0) {
            continue;
        }
        OSMesgQueue* mq = reinterpret_cast<OSMesgQueue*>(scars_rdram_ptr() + (addr & 0x1FFFFFFF));
        int recv_waiters = 0;
        for (PTR(OSThread) it = mq->blocked_on_recv; it != NULLPTR && recv_waiters < 32; recv_waiters++) {
            it = reinterpret_cast<OSThread*>(scars_rdram_ptr() + (it & 0x1FFFFFFF))->next;
        }
        std::fprintf(stderr, "[stall]   queue %-12s %08X valid=%d/%d recv_waiters=%d [",
            names[id] != nullptr ? names[id] : "?", addr, mq->validCount, mq->msgCount, recv_waiters);
        int guard = 0;
        for (PTR(OSThread) it = mq->blocked_on_recv; it != NULLPTR && guard < 32; guard++) {
            OSThread* w = reinterpret_cast<OSThread*>(scars_rdram_ptr() + (it & 0x1FFFFFFF));
            std::fprintf(stderr, " T%d", (int)w->id);
            it = w->next;
        }
        std::fprintf(stderr, " ]\n");
    }
}

void scars_sched_dump_recent(const char* why) {
    std::lock_guard lock{sched_records_mutex};
    const uint32_t end = sched_records.next.load(std::memory_order_relaxed);
    std::fprintf(stderr, "[stall] dumping last scheduling events (%s)\n", why);
    for (uint32_t i = 0; i < kSchedRecordCount; i++) {
        const uint32_t slot = (end + i) % kSchedRecordCount;
        const char* line = sched_records.lines[slot];
        if (line[0] != '\0') {
            std::fputs("  ", stderr);
            std::fputs(line, stderr);
        }
    }
    scars_dump_running_queue();
    scars_dump_threads();
    scars_dump_event_queues();
    std::fflush(stderr);
}

bool ultramodern::detail::sched_trace_enabled() {
    static const bool enabled = [] {
        const char* value = getenv("SCARS_SCHED_TRACE");
        return value != nullptr && value[0] != '0';
    }();
    return enabled;
}

void ultramodern::schedule_running_thread(RDRAM_ARG PTR(OSThread) t_) {
    // A delivery can target the thread that is running right now: do_recv()
    // registers as a waiter and then pumps external messages, and the delivery
    // for the message it is already waiting for pops that registration. Queuing
    // the running thread creates a duplicate entry; on its next block that entry
    // is dispatched instead of the thread that has been waiting, which is the
    // black-screen starvation. The current thread is inside do_recv(), which
    // rechecks the queue right after the pump, so no wake-up is needed. Only do
    // this for the receive pump: when the thread is parked in
    // wait_for_external_message() the queued entry *is* the wake-up.
    if (ultramodern::is_game_thread() && t_ == ultramodern::this_thread() && ultramodern::in_recv_pump()) {
        SCARS_SCHED_TRACE("[sched] skip self-wake T%d\n", TO_PTR(OSThread, t_)->id);
        return;
    }
    debug_printf("[Scheduling] Adding thread %d to the running queue\n", TO_PTR(OSThread, t_)->id);
    thread_queue_insert(PASS_RDRAM running_queue, t_);
    TO_PTR(OSThread, t_)->state = OSThreadState::QUEUED;
    SCARS_SCHED_TRACE("[sched] queued T%d pri=%d\n", TO_PTR(OSThread, t_)->id, TO_PTR(OSThread, t_)->priority);
}

void swap_to_thread(RDRAM_ARG OSThread *to) {
    debug_printf("[Scheduling] Thread %d giving execution to thread %d\n", TO_PTR(OSThread, ultramodern::this_thread())->id, to->id);
    // Insert this thread in the running queue.
    ultramodern::thread_queue_insert(PASS_RDRAM ultramodern::running_queue, ultramodern::this_thread());
    TO_PTR(OSThread, ultramodern::this_thread())->state = OSThreadState::QUEUED;
    // Unpause the target thread and wait for this one to be unpaused.
    SCARS_SCHED_TRACE("[sched] T%d -> T%d\n", TO_PTR(OSThread, ultramodern::this_thread())->id, to->id);
    ultramodern::resume_thread_and_wait(PASS_RDRAM to);
}

void ultramodern::check_running_queue(RDRAM_ARG1) {
    // Check if there are any threads in the running queue.
    if (!thread_queue_empty(PASS_RDRAM running_queue)) {
        // Check if the highest priority thread in the queue is higher priority than the current thread.
        OSThread* next_thread = TO_PTR(OSThread, ultramodern::thread_queue_peek(PASS_RDRAM running_queue));
        OSThread* self = TO_PTR(OSThread, ultramodern::this_thread());
        if (next_thread->priority > self->priority) {
            if (ultramodern::thread_queue_pop(PASS_RDRAM running_queue) == NULLPTR) {
                return;
            }
            // Swap to the higher priority thread.
            swap_to_thread(PASS_RDRAM next_thread);
        }
    }
}

// The emulated CPU is idle in this loop, so it must run whatever became runnable,
// not only threads with a higher priority than the idler. check_running_queue()
// only preempts for higher priorities; a lower-priority thread it leaves queued
// would never run, because this loop never blocks in a way that dispatches
// (S.C.A.R.S parks every other thread on a message queue).
static void run_anything_runnable(RDRAM_ARG1) {
    PTR(OSThread) next = ultramodern::thread_queue_pop(PASS_RDRAM ultramodern::running_queue);
    if (next != NULLPTR) {
        swap_to_thread(PASS_RDRAM TO_PTR(OSThread, next));
    }
}

extern "C" void pause_self(RDRAM_ARG1) {
    while (true) {
        // Wait until an external message arrives, then let a runnable thread run.
        ultramodern::wait_for_external_message(PASS_RDRAM1);
        run_anything_runnable(PASS_RDRAM1);
    }
}

extern "C" void yield_self(RDRAM_ARG1) {
    ultramodern::wait_for_external_message(PASS_RDRAM1);
    run_anything_runnable(PASS_RDRAM1);
}

extern "C" void yield_self_1ms(RDRAM_ARG1) {
    ultramodern::wait_for_external_message_timed(PASS_RDRAM1, 1);
    ultramodern::check_running_queue(PASS_RDRAM1);
}
