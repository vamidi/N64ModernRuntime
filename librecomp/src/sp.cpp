#include <cstdio>
#include <fstream>
#include <ultramodern/ultramodern.hpp>
#include "recomp.h"

// libultra's osSpTaskLoad converts every address in the OSTask to its physical
// form (osVirtualToPhysical) because the RSP's DMA engine works in physical
// addresses, and it does so on a *private* copy: the caller's OSTask is left
// untouched (games reuse it). StartGo then starts that private copy, which is
// why libultra's osSpTaskStartGo takes no argument.
namespace {
// Extended RDRAM, unused by the runtime (patch data lives at 0x80801000, the mod
// heap starts at 0x81000000).
constexpr int32_t kTaskBufferAddress = 0x80880000;
}

extern "C" void osSpTaskLoad_recomp(uint8_t* rdram, recomp_context* ctx) {
    const OSTask* source = TO_PTR(OSTask, ctx->r4);
    if (source == nullptr) {
        return;
    }
    OSTask* task = TO_PTR(OSTask, kTaskBufferAddress);
    *task = *source;

    const auto to_physical = [](int32_t address) -> int32_t {
        return static_cast<int32_t>(static_cast<uint32_t>(address) & 0x1FFFFFFFu);
    };
    task->t.ucode = to_physical(task->t.ucode);
    task->t.ucode_data = to_physical(task->t.ucode_data);
    task->t.dram_stack = to_physical(task->t.dram_stack);
    task->t.output_buff = to_physical(task->t.output_buff);
    task->t.output_buff_size = to_physical(task->t.output_buff_size);
    task->t.data_ptr = to_physical(task->t.data_ptr);
    task->t.yield_data_ptr = to_physical(task->t.yield_data_ptr);
}

bool dump_frame = false;

extern "C" void osSpTaskStartGo_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void) ctx;
    // libultra starts the private, address-converted copy made by osSpTaskLoad,
    // which is why its osSpTaskStartGo takes no argument.
    OSTask* task = TO_PTR(OSTask, kTaskBufferAddress);
    if (task->t.type == M_GFXTASK) {
        //printf("[sp] Gfx task: %08X\n", (uint32_t)ctx->r4);
    } else if (task->t.type == M_AUDTASK) {
        //printf("[sp] Audio task: %08X\n", (uint32_t)ctx->r4);
    }
    // For debugging
    if (dump_frame) {
        char addr_str[32];
        constexpr size_t ram_size = 0x800000;
        std::unique_ptr<char[]> ram_unswapped = std::make_unique<char[]>(ram_size);
        snprintf(addr_str, sizeof(addr_str) - 1, "%08X", task->t.data_ptr);
        addr_str[sizeof(addr_str) - 1] = '\0';
        std::ofstream dump_file{ "ramdump" + std::string{ addr_str } + ".bin", std::ios::binary};

        for (size_t i = 0; i < ram_size; i++) {
            ram_unswapped[i] = rdram[i ^ 3];
        }

        dump_file.write(ram_unswapped.get(), ram_size);
        dump_frame = false;
    }
    ultramodern::submit_rsp_task(rdram, kTaskBufferAddress);
}

extern "C" void osSpTaskYield_recomp(uint8_t* rdram, recomp_context* ctx) {
    // Ignore yield requests (acts as if the task completed before it received the yield request)
}

extern "C" void osSpTaskYielded_recomp(uint8_t* rdram, recomp_context* ctx) {
    // Task yield requests are ignored, so always return 0 as tasks will never be yielded
    ctx->r2 = 0;
}

extern "C" void __osSpSetPc_recomp(uint8_t* rdram, recomp_context* ctx) {
    assert(false);
}
