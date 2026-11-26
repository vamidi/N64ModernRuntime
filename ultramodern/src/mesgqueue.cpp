#include <atomic>
#include <chrono>
#include <bitset>
#include <mutex>
#include <cstdio>
#include <thread>

#include "blockingconcurrentqueue.h"

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"

struct QueuedMessage {
    PTR(OSMesgQueue) mq;
    OSMesg mesg;
    bool jam;
    bool requeue_if_blocked;
};

static moodycamel::BlockingConcurrentQueue<QueuedMessage> external_messages {};

// Guards the guest-visible message-queue structures (validCount/first and the
// blocked_on_recv/send lists). Guest threads are native threads and run
// concurrently: without this, a delivery can slip between a receiver's
// "queue is empty" check and its waiter registration, inserting the message with
// nobody to wake and leaving the receiver asleep forever. Recursive because
// dequeue_external_messages() delivers through do_send().
#define guest_mq_mutex (ultramodern::guest_state_mutex())

// Race probe: guest message-queue structures live in RDRAM and are mutated by
// several native guest threads (a parked thread delivering an external message
// runs concurrently with the thread that swapped to it). If two of them are
// inside the delivery code at once, that is unsynchronised shared mutation.
static std::atomic<int> scars_delivery_depth{0};
static std::atomic<bool> scars_race_reported{false};

namespace {
struct ScarsDeliveryProbe {
    const char* what;
    explicit ScarsDeliveryProbe(const char* what_) : what(what_) {
        if (scars_delivery_depth.fetch_add(1, std::memory_order_acq_rel) != 0) {
            if (!scars_race_reported.exchange(true)) {
                std::fprintf(stderr, "[race] concurrent delivery detected (%s)\n", what);
            }
        }
    }
    ~ScarsDeliveryProbe() { scars_delivery_depth.fetch_sub(1, std::memory_order_acq_rel); }
};
}
// MessageQueueControl documents which sources retry a delivery when the target
// queue is momentarily full (sp/dp/timer/si retry; ai/vi/pi drop). The bitset
// used to start all-zero, so nothing ever retried and a completion could be
// discarded while its queue was full - losing the only wake-up a blocked thread
// was waiting for. Start from the documented defaults.
std::bitset<32> requeue_enabled = [] {
    const ultramodern::MessageQueueControl defaults{};
    std::bitset<32> flags;
    flags.set(static_cast<int>(ultramodern::EventMessageSource::Timer), defaults.requeue_timer);
    flags.set(static_cast<int>(ultramodern::EventMessageSource::Sp), defaults.requeue_sp);
    flags.set(static_cast<int>(ultramodern::EventMessageSource::Si), defaults.requeue_si);
    flags.set(static_cast<int>(ultramodern::EventMessageSource::Ai), defaults.requeue_ai);
    flags.set(static_cast<int>(ultramodern::EventMessageSource::Vi), defaults.requeue_vi);
    flags.set(static_cast<int>(ultramodern::EventMessageSource::Pi), defaults.requeue_pi);
    flags.set(static_cast<int>(ultramodern::EventMessageSource::Dp), defaults.requeue_dp);
    return flags;
}();

void ultramodern::set_message_queue_control(const ultramodern::MessageQueueControl& mqc) {
    requeue_enabled.reset();
    requeue_enabled.set(static_cast<int>(EventMessageSource::Timer), mqc.requeue_timer);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Sp), mqc.requeue_sp);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Si), mqc.requeue_si);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Ai), mqc.requeue_ai);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Vi), mqc.requeue_vi);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Pi), mqc.requeue_pi);
    requeue_enabled.set(static_cast<int>(EventMessageSource::Dp), mqc.requeue_dp);
}

void ultramodern::enqueue_external_message_src(PTR(OSMesgQueue) mq, OSMesg msg, bool jam, EventMessageSource src) {
    external_messages.enqueue({mq, msg, jam, requeue_enabled[static_cast<int>(src)]});
}

void ultramodern::enqueue_external_message(PTR(OSMesgQueue) mq, OSMesg msg, bool jam, bool requeue_if_blocked) {
    SCARS_SCHED_TRACE("[ext] enqueue mq=%08X msg=%08X src=manual\n", (uint32_t)mq, (uint32_t)msg);
    external_messages.enqueue({mq, msg, jam, requeue_if_blocked});
}

bool do_send(RDRAM_ARG PTR(OSMesgQueue) mq_, OSMesg msg, bool jam, bool block);


void ultramodern::dequeue_external_messages(uint8_t* rdram) {
    ScarsDeliveryProbe probe{"dequeue_external_messages"};
    QueuedMessage to_send;
    std::vector<QueuedMessage> requeued_messages{};
    while (external_messages.try_dequeue(to_send)) {
        if (!do_send(PASS_RDRAM to_send.mq, to_send.mesg, to_send.jam, false) && to_send.requeue_if_blocked) {
            requeued_messages.push_back(to_send);
        }
    }
    for (QueuedMessage& cur_mesg : requeued_messages) {
        external_messages.enqueue(cur_mesg);
    }
}

// Stall diagnostics: how many host-side messages are waiting to be delivered.
size_t scars_external_queue_size() {
    return external_messages.size_approx();
}

void ultramodern::wait_for_external_message(RDRAM_ARG1) {
    ScarsDeliveryProbe probe{"wait_for_external_message"};
    QueuedMessage to_send;
    external_messages.wait_dequeue(to_send);
    if (!do_send(PASS_RDRAM to_send.mq, to_send.mesg, to_send.jam, false) && to_send.requeue_if_blocked) {
        external_messages.enqueue(to_send);
    }
}

void ultramodern::wait_for_external_message_timed(RDRAM_ARG u32 millis) {
    QueuedMessage to_send;
    if (external_messages.wait_dequeue_timed(to_send, std::chrono::milliseconds{millis})) {
        if (!do_send(PASS_RDRAM to_send.mq, to_send.mesg, to_send.jam, false) && to_send.requeue_if_blocked) {
            external_messages.enqueue(to_send);
        }
    }
}

extern "C" void osCreateMesgQueue(RDRAM_ARG PTR(OSMesgQueue) mq_, PTR(OSMesg) msg, s32 count) {
    OSMesgQueue *mq = TO_PTR(OSMesgQueue, mq_);
    mq->blocked_on_recv = NULLPTR;
    mq->blocked_on_send = NULLPTR;
    mq->msgCount = count;
    mq->msg = msg;
    mq->validCount = 0;
    mq->first = 0;
}

s32 MQ_GET_COUNT(OSMesgQueue *mq) {
    return mq->validCount;
}

s32 MQ_IS_EMPTY(OSMesgQueue *mq) {
    return mq->validCount == 0;
}

s32 MQ_IS_FULL(OSMesgQueue* mq) {
    return MQ_GET_COUNT(mq) >= mq->msgCount;
}

bool do_send(RDRAM_ARG PTR(OSMesgQueue) mq_, OSMesg msg, bool jam, bool block) {
    OSMesgQueue* mq = TO_PTR(OSMesgQueue, mq_);

    // Insert the message and wake one receiver. Must be called with the lock held
    // so that a receiver cannot observe "empty" and then register a waiter after
    // this point (it would sleep with a message already in the queue).
    const auto send_locked = [&]() {
        if (jam) {
            // Jams insert at the head of the message queue's buffer.
            mq->first = (mq->first + mq->msgCount - 1) % mq->msgCount;
            TO_PTR(OSMesg, mq->msg)[mq->first] = msg;
            mq->validCount++;
        }
        else {
            // Sends insert at the tail of the message queue's buffer.
            s32 last = (mq->first + mq->validCount) % mq->msgCount;
            TO_PTR(OSMesg, mq->msg)[last] = msg;
            mq->validCount++;
        }

        // If any threads were blocked on receiving from this message queue, pop the first one and schedule it.
        PTR(PTR(OSThread)) blocked_queue = GET_MEMBER(OSMesgQueue, mq_, blocked_on_recv);
        int woke = -1;
        if (!ultramodern::thread_queue_empty(PASS_RDRAM blocked_queue)) {
            PTR(OSThread) waiter = ultramodern::thread_queue_pop(PASS_RDRAM blocked_queue);
            if (waiter != NULLPTR) {
                woke = TO_PTR(OSThread, waiter)->id;
                ultramodern::schedule_running_thread(PASS_RDRAM waiter);
            }
        }
        SCARS_SCHED_TRACE("[mq] deliver mq=%08X msg=%08X count=%d woke=%d\n",
            (uint32_t)mq_, (uint32_t)msg, MQ_GET_COUNT(mq), woke);
        return true;
    };

    if (!block) {
        std::lock_guard<std::recursive_mutex> lock{guest_mq_mutex};
        // If non-blocking, fail if the queue is full.
        if (MQ_IS_FULL(mq)) {
            static std::atomic<uint64_t> drop_total{0};
            const uint64_t drops = drop_total.fetch_add(1, std::memory_order_relaxed) + 1;
            static std::atomic<int64_t> last_summary_ms{0};
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            int64_t previous = last_summary_ms.load(std::memory_order_relaxed);
            if (now_ms - previous >= 1000 &&
                last_summary_ms.compare_exchange_strong(previous, now_ms)) {
                SCARS_SCHED_TRACE("[mq] drops total=%llu last-mq=%08X count=%d\n",
                    (unsigned long long)drops, (uint32_t)mq_, MQ_GET_COUNT(mq));
            }
            return false;
        }
        return send_locked();
    }

    // Blocking send: wait for room, but never hold the lock across a wait.
    for (;;) {
        {
            std::lock_guard<std::recursive_mutex> lock{guest_mq_mutex};
            if (!MQ_IS_FULL(mq)) {
                return send_locked();
            }
            SCARS_SCHED_TRACE("[mq] T%d park-send mq=%08X count=%d\n",
                TO_PTR(OSThread, ultramodern::this_thread())->id, (uint32_t)mq_, MQ_GET_COUNT(mq));
            ultramodern::thread_queue_insert(PASS_RDRAM GET_MEMBER(OSMesgQueue, mq_, blocked_on_send),
                ultramodern::this_thread());
        }
        ultramodern::dequeue_external_messages(rdram);
        ultramodern::run_next_thread_and_wait(PASS_RDRAM1);
        {
            // Space may have appeared (the receiver pops us) or we were woken for
            // something else; never leave the registration behind (see do_recv).
            std::lock_guard<std::recursive_mutex> lock{guest_mq_mutex};
            ultramodern::thread_queue_remove(PASS_RDRAM GET_MEMBER(OSMesgQueue, mq_, blocked_on_send),
                ultramodern::this_thread());
        }
    }
}

bool do_recv(RDRAM_ARG PTR(OSMesgQueue) mq_, PTR(OSMesg) msg_, bool block) {
    OSMesgQueue* mq = TO_PTR(OSMesgQueue, mq_);
    if (!block) {
        std::lock_guard<std::recursive_mutex> lock{guest_mq_mutex};
        // If non-blocking, fail if the queue is empty
        if (MQ_IS_EMPTY(mq)) {
            return false;
        }
    } else {
        // Register first, then re-check: a delivery that happens after the
        // registration always sees the waiter and wakes it, and a delivery that
        // happened before is visible in the re-check. The two sides share the
        // lock, so there is no window in which both are false.
        bool have_message = false;
        for (;;) {
            {
                std::lock_guard<std::recursive_mutex> lock{guest_mq_mutex};
                if (!MQ_IS_EMPTY(mq)) {
                    have_message = true;
                }
                else {
                    SCARS_SCHED_TRACE("[mq] T%d park-recv mq=%08X count=%d\n",
                        TO_PTR(OSThread, ultramodern::this_thread())->id, (uint32_t)mq_, MQ_GET_COUNT(mq));
                    ultramodern::thread_queue_insert(PASS_RDRAM GET_MEMBER(OSMesgQueue, mq_, blocked_on_recv),
                        ultramodern::this_thread());
                }
            }
            if (have_message) {
                break;
            }

            // Deliver anything already queued by host threads (VI/AI/SP/...).
            ultramodern::dequeue_external_messages(rdram);

            {
                std::lock_guard<std::recursive_mutex> lock{guest_mq_mutex};
                have_message = !MQ_IS_EMPTY(mq);
            }
            if (have_message) {
                break;
            }

            ultramodern::run_next_thread_and_wait(PASS_RDRAM1);
        }

        // Always drop the registration, whatever ended the wait. The delivery
        // path pops the waiter it wakes, but a thread can also be resumed by a
        // dispatch that had nothing to do with this queue (another message, the
        // idle loop, a priority swap). Leaving it registered leaves a stale
        // entry that a later delivery will "wake" instead of the real waiter,
        // which then sleeps forever - the observed deadlock, where every queue
        // is full of undelivered completions while its consumer is parked.
        {
            std::lock_guard<std::recursive_mutex> lock{guest_mq_mutex};
            ultramodern::thread_queue_remove(PASS_RDRAM GET_MEMBER(OSMesgQueue, mq_, blocked_on_recv),
                ultramodern::this_thread());
        }
    }

    std::lock_guard<std::recursive_mutex> lock{guest_mq_mutex};
    if (msg_ != NULLPTR) {
        *TO_PTR(OSMesg, msg_) = TO_PTR(OSMesg, mq->msg)[mq->first];
    }

    SCARS_SCHED_TRACE("[mq] recv mq=%08X count=%d(->%d) by T%d\n", (uint32_t)mq_,
        MQ_GET_COUNT(mq), MQ_GET_COUNT(mq) - 1, TO_PTR(OSThread, ultramodern::this_thread())->id);
    mq->first = (mq->first + 1) % mq->msgCount;
    mq->validCount--;

    // If any threads were blocked on sending to this message queue, pop the first one and schedule it.
    PTR(PTR(OSThread)) blocked_queue = GET_MEMBER(OSMesgQueue, mq_, blocked_on_send);
    if (!ultramodern::thread_queue_empty(PASS_RDRAM blocked_queue)) {
        PTR(OSThread) waiter = ultramodern::thread_queue_pop(PASS_RDRAM blocked_queue);
        if (waiter != NULLPTR) {
            ultramodern::schedule_running_thread(PASS_RDRAM waiter);
        }
    }

    return true;
}

extern "C" s32 osSendMesg(RDRAM_ARG PTR(OSMesgQueue) mq_, OSMesg msg, s32 flags) {
    OSMesgQueue *mq = TO_PTR(OSMesgQueue, mq_);
    bool jam = false;
    
    // Don't directly send to the message queue if this isn't a game thread to avoid contention.
    if (!ultramodern::is_game_thread()) {
        ultramodern::enqueue_external_message(mq_, msg, jam, false);
        return 0;
    }
    
    // Handle any messages that have been received from an external thread.
    ultramodern::dequeue_external_messages(rdram);

    // Try to send the message.
    bool sent = do_send(PASS_RDRAM mq_, msg, jam, flags == OS_MESG_BLOCK);
    
    // Check the queue to see if this thread should swap execution to another.
    ultramodern::check_running_queue(PASS_RDRAM1);

    return sent ? 0 : -1;
}

extern "C" s32 osJamMesg(RDRAM_ARG PTR(OSMesgQueue) mq_, OSMesg msg, s32 flags) {
    OSMesgQueue *mq = TO_PTR(OSMesgQueue, mq_);
    bool jam = true;
    
    // Don't directly send to the message queue if this isn't a game thread to avoid contention.
    if (!ultramodern::is_game_thread()) {
        ultramodern::enqueue_external_message(mq_, msg, jam, false);
        return 0;
    }
    
    // Handle any messages that have been received from an external thread.
    ultramodern::dequeue_external_messages(rdram);

    // Try to send the message.
    bool sent = do_send(PASS_RDRAM mq_, msg, jam, flags == OS_MESG_BLOCK);
    
    // Check the queue to see if this thread should swap execution to another.
    ultramodern::check_running_queue(PASS_RDRAM1);

    return sent ? 0 : -1;
}

extern "C" s32 osRecvMesg(RDRAM_ARG PTR(OSMesgQueue) mq_, PTR(OSMesg) msg_, s32 flags) {
    OSMesgQueue *mq = TO_PTR(OSMesgQueue, mq_);
    
    assert(ultramodern::is_game_thread() && "RecvMesg not allowed outside of game threads.");
    
    // Handle any messages that have been received from an external thread.
    ultramodern::dequeue_external_messages(rdram);

    // Try to receive a message.
    bool received = do_recv(PASS_RDRAM mq_, msg_, flags == OS_MESG_BLOCK);
    
    // Check the queue to see if this thread should swap execution to another.
    ultramodern::check_running_queue(PASS_RDRAM1);

    return received ? 0 : -1;
}
