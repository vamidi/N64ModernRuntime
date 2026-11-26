#include <cassert>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cinttypes>

#include "rsp.hpp"

static recomp::rsp::callbacks_t rsp_callbacks {};

void recomp::rsp::set_callbacks(const callbacks_t& callbacks) {
    rsp_callbacks = callbacks;
}

uint8_t dmem[0x1000];
uint16_t rspReciprocals[512];
uint16_t rspInverseSquareRoots[512];

// From Ares emulator. For license details, see rsp_vu.h
void recomp::rsp::constants_init() {
    rspReciprocals[0] = u16(~0);
    for (u16 index = 1; index < 512; index++) {
        u64 a = index + 512;
        u64 b = (u64(1) << 34) / a;
        rspReciprocals[index] = u16((b + 1) >> 8);
    }

    for (u16 index = 0; index < 512; index++) {
        u64 a = (index + 512) >> ((index % 2 == 1) ? 1 : 0);
        u64 b = 1 << 17;
        //find the largest b where b < 1.0 / sqrt(a)
        while (a * (b + 1) * (b + 1) < (u64(1) << 44)) b++;
        rspInverseSquareRoots[index] = u16(b >> 1);
    }
}

// Runs a recompiled RSP microcode
bool recomp::rsp::run_task(uint8_t* rdram, const OSTask* task) {
    assert(rsp_callbacks.get_rsp_microcode != nullptr);
    RspUcodeFunc* ucode_func = rsp_callbacks.get_rsp_microcode(task);

    if (ucode_func == nullptr) {
        fprintf(stderr, "No registered RSP ucode for %" PRIu32 " (returned `nullptr`)\n", task->t.type);
        return false;
    }

    // Load the OSTask into DMEM, converting every address to its physical form
    // the way libultra's osSpTaskLoad does. The guest's own task is left alone:
    // games keep writing to it between load and start-go.
    {
        const OSTask_s& t = task->t;
        const auto to_physical = [](int32_t address) -> int32_t {
            return static_cast<int32_t>(static_cast<uint32_t>(address) & 0x1FFFFFFFu);
        };
        const int32_t words[16] = {
            static_cast<int32_t>(t.type), static_cast<int32_t>(t.flags),
            to_physical(t.ucode_boot), static_cast<int32_t>(t.ucode_boot_size),
            to_physical(t.ucode), static_cast<int32_t>(t.ucode_size),
            to_physical(t.ucode_data), static_cast<int32_t>(t.ucode_data_size),
            to_physical(t.dram_stack), static_cast<int32_t>(t.dram_stack_size),
            to_physical(t.output_buff), to_physical(t.output_buff_size),
            to_physical(t.data_ptr), static_cast<int32_t>(t.data_size),
            to_physical(t.yield_data_ptr), static_cast<int32_t>(t.yield_data_size),
        };
        memcpy(&dmem[0xFC0], words, sizeof(words));
    }

    // Load the ucode data into DMEM. The size comes from the task: copying 0xF80
    // bytes regardless would spill into the audio ABI's I/O buffers at 0x360.
    const uint32_t ucode_data_size = task->t.ucode_data_size != 0 ? task->t.ucode_data_size : 0xF80;
    dma_rdram_to_dmem(rdram, 0x0000, task->t.ucode_data, ucode_data_size - 1);

    // The audio ABI starts with a zero command and then DMAs the ACMD list in
    // itself (dispatcher at 0x1064, refill at 0x10D4), so no preload is wanted:
    // feeding it directly made the first dispatch run an uninitialised handler.

    // Run the ucode
    RspExitReason exit_reason = ucode_func(rdram, task->t.ucode);

    // Ensure that the ucode exited correctly
    if (exit_reason != RspExitReason::Broke) {
        fprintf(stderr, "RSP ucode %" PRIu32 " exited unexpectedly. exit_reason: %i\n", task->t.type, static_cast<int>(exit_reason));
        assert(exit_reason == RspExitReason::Broke);
        return false;
    }

    return true;
}
