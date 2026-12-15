// Copyright 2018-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>
#include <boost/serialization/vector.hpp>
#include <teakra/teakra.h>
#include "audio_core/lle/lle.h"
#include "common/archives.h"
#include "common/assert.h"
#include "common/bit_field.h"
#include "common/swap.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/service/dsp/dsp_dsp.h"

namespace AudioCore {

enum class SegmentType : u8 {
    ProgramA = 0,
    ProgramB = 1,
    Data = 2,
};

class Dsp1 {
public:
    explicit Dsp1(std::span<const u8> raw);

    struct Header {
        std::array<u8, 0x100> signature;
        std::array<u8, 0x4> magic;
        u32_le binary_size;
        u16_le memory_layout;
        INSERT_PADDING_BYTES(3);
        SegmentType special_segment_type;
        u8 num_segments;
        union {
            BitField<0, 1, u8> recv_data_on_start;
            BitField<1, 1, u8> load_special_segment;
        };
        u32_le special_segment_address;
        u32_le special_segment_size;
        u64_le zero;
        struct Segment {
            u32_le offset;
            u32_le address;
            u32_le size;
            INSERT_PADDING_BYTES(3);
            SegmentType memory_type;
            std::array<u8, 0x20> sha256;
        };
        std::array<Segment, 10> segments;
    };
    static_assert(sizeof(Header) == 0x300);

    struct Segment {
        std::vector<u8> data;
        SegmentType memory_type;
        u32 target;
    };

    std::vector<Segment> segments;
    bool recv_data_on_start;
    bool load_special_segment;
    SegmentType special_segment_type;
    u32 special_segment_address;
    u32 special_segment_size;
};

Dsp1::Dsp1(std::span<const u8> raw) {
    Header header;
    std::memcpy(&header, raw.data(), sizeof(header));
    recv_data_on_start = header.recv_data_on_start != 0;
    load_special_segment = header.load_special_segment != 0;
    special_segment_type = header.special_segment_type;
    special_segment_address = header.special_segment_address;
    special_segment_size = header.special_segment_size;
    segments.reserve(header.num_segments);
    for (u32 i = 0; i < header.num_segments; ++i) {
        Segment segment;
        segment.data =
            std::vector<u8>(raw.begin() + header.segments[i].offset,
                            raw.begin() + header.segments[i].offset + header.segments[i].size);
        segment.memory_type = header.segments[i].memory_type;
        segment.target = header.segments[i].address;
        segments.push_back(std::move(segment));
    }
}

struct PipeStatus {
    u16_le waddress;
    u16_le bsize;
    u16_le read_bptr;
    u16_le write_bptr;
    u8 slot_index;
    u8 flags;

    static constexpr u16 WrapBit = 0x8000;
    static constexpr u16 PtrMask = 0x7FFF;

    bool IsFull() const {
        return (read_bptr ^ write_bptr) == WrapBit;
    }

    bool IsEmpty() const {
        return (read_bptr ^ write_bptr) == 0;
    }

    /*
     * IsWrapped: Are read and write pointers not in the same pass.
     * false:  ----[xxxx]----
     * true:   xxxx]----[xxxx (data is wrapping around the end)
     */
    bool IsWrapped() const {
        return (read_bptr ^ write_bptr) >= WrapBit;
    }
};

static_assert(sizeof(PipeStatus) == 10);

enum class PipeDirection : u8 {
    DSPtoCPU = 0,
    CPUtoDSP = 1,
};

static u8 PipeIndexToSlotIndex(u8 pipe_index, PipeDirection direction) {
    return (pipe_index << 1) + static_cast<u8>(direction);
}

struct DspLle::Impl final {
    Impl(Core::Timing& timing, Memory::MemorySystem& memory, bool multithread, bool use_jit)
        : teakra(Teakra::UserConfig{.dsp_memory = memory.GetDspMemory(0), .use_jit = use_jit}),
          core_timing(timing), multithread(multithread) {
        teakra_slice_event = core_timing.RegisterEvent(
            "DSP slice", [this](u64, int late) { TeakraSliceEvent(static_cast<u64>(late)); });
    }

    ~Impl() {
        StopTeakraThread();
    }

    Teakra::Teakra teakra;
    u16 pipe_base_waddr = 0;

    bool semaphore_signaled = false;
    bool data_signaled = false;

    Core::Timing& core_timing;
    Core::TimingEventType* teakra_slice_event;
    std::atomic<bool> loaded = false;

    const bool multithread;
    std::thread teakra_thread;
    Common::Barrier teakra_slice_barrier{2};
    std::atomic<bool> stop_signal = false;
    std::size_t stop_generation = 0;
    std::atomic<bool> state_pause_requested = false;
    std::size_t state_pause_generation = 0;
    std::mutex state_mutex;
    std::condition_variable state_condition;
    bool state_paused = false;
    bool restored_completed_slice = false;

    static constexpr u32 DspDataOffset = 0x40000;
    static constexpr u32 TeakraSlice = 16384;

    // Simulates the delay between the guest application writing commands and the DSP hardware
    // receiving them. Without this delay, the events would arrive too quickly which causes issues
    // inside the DSP firmware. Measured on a real console, and takes about 2650 cycles on average.
    static constexpr u64 HostWriteLatency = 2650;

    // In multi-thread mode the DSP thread runs in steps of at most this many cycles, so that it
    // sees writes queued while it runs.
    static constexpr u64 HostWritePollInterval = 2048;

    struct HostWrite {
        enum class Kind : u8 {
            SetSemaphore,
            SendData,
        };
        u64 arrival_cycle = 0;
        Kind kind = Kind::SetSemaphore;
        u8 index = 0;
        u16 value = 0;
    };
    std::mutex host_mutex;
    std::deque<HostWrite> host_writes;
    std::array<bool, 3> index_data_pending{};
    u64 last_arrival = 0;

    // DSP cycles run since the component was loaded.
    std::atomic<u64> dsp_cycles = 0;
    // The end of the DSP step being run, an uper bound for the DSP's position and for the cycle
    // of anything the step raises.
    std::atomic<u64> step_end = 0;
    // The DSP cycle that matches ARM tick sync_ticks. In single-thread mode a slice runs ahead,
    // so this is the end of the last slice run. In multi-thread mode it is the start of the
    // slice the DSP thread is running.
    u64 sync_cycles = 0;
    s64 sync_ticks = 0;

    void QueueHostWrite(HostWrite::Kind kind, u8 index, u16 value) {
        const s64 elapsed = std::max<s64>(core_timing.GetGlobalTicks() - sync_ticks, 0);
        // The DSP runs at half the ARM clock.
        const u64 arm_cycles = sync_cycles + static_cast<u64>(elapsed) / 2;
        // When the DSP is ahead of the ARM, the latency counts from the end of its current step,
        // so that a write never arrives sooner than that after the DSP's position.
        std::lock_guard lock(host_mutex);
        const u64 arrival =
            std::max(std::max(arm_cycles, step_end.load()) + HostWriteLatency, last_arrival);
        last_arrival = arrival;
        host_writes.push_back({arrival, kind, index, value});
    }

    void ApplyHostWrite(const HostWrite& write) {
        switch (write.kind) {
        case HostWrite::Kind::SetSemaphore:
            teakra.SetSemaphore(write.value);
            break;
        case HostWrite::Kind::SendData: {
            {
                std::lock_guard lock(host_mutex);
                index_data_pending[write.index] = false;
            }
            teakra.SendData(write.index, write.value);
            break;
        }
        }
    }

    void ResetTiming() {
        {
            std::lock_guard lock(host_mutex);
            host_writes.clear();
            index_data_pending = {};
            last_arrival = 0;
        }
        {
            std::lock_guard lock(interrupt_mutex);
            pending_interrupts.clear();
        }
        step_end = 0;
        dsp_cycles = 0;
        sync_cycles = 0;
        sync_ticks = core_timing.GetGlobalTicks();
    }

    // Interrupts for the ARM are delivered on the emulation thread once the ARM has synced past
    // the slice that raised them.
    struct PendingInterrupt {
        enum class Kind : u8 {
            Signal,
            DrainDebugPipe,
        };
        u64 cycle = 0;
        Kind kind = Kind::Signal;
        Service::DSP::InterruptType type = Service::DSP::InterruptType::Zero;
        DspPipe pipe = static_cast<DspPipe>(0);
    };
    std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> interrupt_handler;
    std::mutex interrupt_mutex;
    std::deque<PendingInterrupt> pending_interrupts;

    void QueueInterrupt(PendingInterrupt::Kind kind,
                        Service::DSP::InterruptType type = Service::DSP::InterruptType::Zero,
                        DspPipe pipe = static_cast<DspPipe>(0)) {
        std::lock_guard lock(interrupt_mutex);
        pending_interrupts.push_back({step_end, kind, type, pipe});
    }

    void DeliverInterrupts() {
        std::vector<PendingInterrupt> interrupts;
        {
            std::lock_guard lock(interrupt_mutex);
            while (!pending_interrupts.empty() && pending_interrupts.front().cycle <= sync_cycles) {
                interrupts.push_back(pending_interrupts.front());
                pending_interrupts.pop_front();
            }
        }
        for (const auto& interrupt : interrupts) {
            if (!loaded) {
                continue;
            }
            switch (interrupt.kind) {
            case PendingInterrupt::Kind::Signal:
                if (interrupt_handler) {
                    interrupt_handler(interrupt.type, interrupt.pipe);
                }
                break;
            case PendingInterrupt::Kind::DrainDebugPipe:
                ReadPipe(0, GetPipeReadableSize(0));
                break;
            }
        }
    }

    void SetSemaphore(u16 value) {
        QueueHostWrite(HostWrite::Kind::SetSemaphore, 0, value);
    }

    void SendData(u8 index, u16 value) {
        {
            std::lock_guard lock(host_mutex);
            index_data_pending[index] = true;
        }
        QueueHostWrite(HostWrite::Kind::SendData, index, value);
    }

    bool SendDataIsEmpty(u8 index) {
        std::lock_guard lock(host_mutex);
        return !index_data_pending[index] && teakra.SendDataIsEmpty(index);
    }

    // Runs the DSP, applying queued host writes when appropriate.
    void RunTeakra(u64 cycles) {
        const u64 end = dsp_cycles + cycles;
        while (true) {
            const u64 now = dsp_cycles;
            u64 next_arrival = std::numeric_limits<u64>::max();
            std::vector<HostWrite> ready;
            {
                std::lock_guard lock(host_mutex);
                while (!host_writes.empty() && host_writes.front().arrival_cycle <= now) {
                    ready.push_back(host_writes.front());
                    host_writes.pop_front();
                }
                if (!host_writes.empty()) {
                    next_arrival = host_writes.front().arrival_cycle;
                }
            }
            for (const auto& write : ready) {
                ApplyHostWrite(write);
            }
            if (now >= end) {
                break;
            }
            u64 step = std::min(end - now, next_arrival - now);
            if (multithread) {
                step = std::min(step, HostWritePollInterval);
            }
            step_end = now + step;
            teakra.Run(static_cast<unsigned>(step));
            dsp_cycles = now + step;
        }
    }

    void TeakraThread(bool completed_slice) {
        while (true) {
            if (!completed_slice)
                RunTeakra(TeakraSlice);
            completed_slice = false;
            teakra_slice_barrier.Sync();
            if (stop_signal) {
                if (stop_generation == teakra_slice_barrier.Generation())
                    break;
            }
            if (state_pause_requested.load(std::memory_order_acquire) &&
                state_pause_generation == teakra_slice_barrier.Generation()) {
                std::unique_lock lock(state_mutex);
                state_paused = true;
                state_condition.notify_all();
                state_condition.wait(lock, [this] { return !state_pause_requested.load(); });
                state_paused = false;
                state_condition.notify_all();
                // Pausing used a barrier without consuming a scheduled DSP slice. Present
                // that completed slice again at the next CPU/DSP synchronization point.
                completed_slice = true;
            }
        }
        stop_signal = false;
    }

    void PauseForState() {
        if (!teakra_thread.joinable())
            return;
        state_pause_generation = teakra_slice_barrier.Generation() + 1;
        state_pause_requested.store(true, std::memory_order_release);
        teakra_slice_barrier.Sync();
        std::unique_lock lock(state_mutex);
        state_condition.wait(lock, [this] { return state_paused; });
    }

    void ResumeAfterStateSave() {
        std::unique_lock lock(state_mutex);
        if (!state_paused)
            return;
        state_pause_requested.store(false, std::memory_order_release);
        state_condition.notify_all();
        state_condition.wait(lock, [this] { return !state_paused; });
    }

    void StopTeakraThread() {
        if (teakra_thread.joinable()) {
            stop_generation = teakra_slice_barrier.Generation() + 1;
            stop_signal = true;
            teakra_slice_barrier.Sync();
            teakra_thread.join();
        }
    }

    void RunTeakraSlice() {
        if (multithread) {
            teakra_slice_barrier.Sync();
            sync_cycles += TeakraSlice;
        } else {
            RunTeakra(TeakraSlice);
            sync_cycles = dsp_cycles;
        }
        sync_ticks = core_timing.GetGlobalTicks();
        DeliverInterrupts();
    }

    void TeakraSliceEvent(u64 late) {
        RunTeakraSlice();
        u64 next = TeakraSlice * 2; // DSP runs at clock rate half of the CPU rate
        if (next < late)
            next = 0;
        else
            next -= late;
        core_timing.ScheduleEvent(next, teakra_slice_event, 0);
    }

    u8* GetDspDataPointer(u32 baddr) {
        uint8_t* memory = teakra.GetDspMemory();
        return &memory[DspDataOffset + baddr];
    }

    const u8* GetDspDataPointer(u32 baddr) const {
        const uint8_t* memory = teakra.GetDspMemory();
        return &memory[DspDataOffset + baddr];
    }

    PipeStatus GetPipeStatus(u8 pipe_index, PipeDirection direction) const {
        u8 slot_index = PipeIndexToSlotIndex(pipe_index, direction);
        PipeStatus pipe_status;
        std::memcpy(&pipe_status,
                    GetDspDataPointer(pipe_base_waddr * 2 + slot_index * sizeof(PipeStatus)),
                    sizeof(PipeStatus));
        ASSERT(pipe_status.slot_index == slot_index);
        return pipe_status;
    }

    void UpdatePipeStatus(const PipeStatus& pipe_status) {
        u8 slot_index = pipe_status.slot_index;
        u8* status_address =
            GetDspDataPointer(pipe_base_waddr * 2 + slot_index * sizeof(PipeStatus));
        if (slot_index % 2 == 0) {
            std::memcpy(status_address + 4, &pipe_status.read_bptr, sizeof(u16));
        } else {
            std::memcpy(status_address + 6, &pipe_status.write_bptr, sizeof(u16));
        }
    }

    void WritePipe(u8 pipe_index, std::span<const u8> data) {
        PipeStatus pipe_status = GetPipeStatus(pipe_index, PipeDirection::CPUtoDSP);
        bool need_update = false;
        const u8* buffer_ptr = data.data();
        u16 bsize = static_cast<u16>(data.size());
        while (bsize != 0) {
            ASSERT_MSG(!pipe_status.IsFull(), "Pipe is Full");
            u16 write_bend;
            if (pipe_status.IsWrapped())
                write_bend = pipe_status.read_bptr & PipeStatus::PtrMask;
            else
                write_bend = pipe_status.bsize;
            u16 write_bbegin = pipe_status.write_bptr & PipeStatus::PtrMask;
            ASSERT_MSG(write_bend > write_bbegin,
                       "Pipe is in inconsistent state: end {:04X} <= begin {:04X}, size {:04X}",
                       write_bend, write_bbegin, pipe_status.bsize);
            u16 write_bsize = std::min<u16>(bsize, write_bend - write_bbegin);
            std::memcpy(GetDspDataPointer(pipe_status.waddress * 2 + write_bbegin), buffer_ptr,
                        write_bsize);
            buffer_ptr += write_bsize;
            pipe_status.write_bptr += write_bsize;
            bsize -= write_bsize;
            ASSERT_MSG((pipe_status.write_bptr & PipeStatus::PtrMask) <= pipe_status.bsize,
                       "Pipe is in inconsistent state: write > size");
            if ((pipe_status.write_bptr & PipeStatus::PtrMask) == pipe_status.bsize) {
                pipe_status.write_bptr &= PipeStatus::WrapBit;
                pipe_status.write_bptr ^= PipeStatus::WrapBit;
            }
            need_update = true;
        }
        if (need_update) {
            UpdatePipeStatus(pipe_status);
            while (!SendDataIsEmpty(2))
                RunTeakraSlice();
            SendData(2, pipe_status.slot_index);
        }
    }

    std::vector<u8> ReadPipe(u8 pipe_index, u16 bsize) {
        PipeStatus pipe_status = GetPipeStatus(pipe_index, PipeDirection::DSPtoCPU);
        bool need_update = false;
        std::vector<u8> data(bsize);
        u8* buffer_ptr = data.data();
        while (bsize != 0) {
            ASSERT_MSG(!pipe_status.IsEmpty(), "Pipe is empty");
            u16 read_bend;
            if (pipe_status.IsWrapped()) {
                read_bend = pipe_status.bsize;
            } else {
                read_bend = pipe_status.write_bptr & PipeStatus::PtrMask;
            }
            u16 read_bbegin = pipe_status.read_bptr & PipeStatus::PtrMask;
            ASSERT(read_bend > read_bbegin);
            u16 read_bsize = std::min<u16>(bsize, read_bend - read_bbegin);
            std::memcpy(buffer_ptr, GetDspDataPointer(pipe_status.waddress * 2 + read_bbegin),
                        read_bsize);
            buffer_ptr += read_bsize;
            pipe_status.read_bptr += read_bsize;
            bsize -= read_bsize;
            ASSERT_MSG((pipe_status.read_bptr & PipeStatus::PtrMask) <= pipe_status.bsize,
                       "Pipe is in inconsistent state: read > size");
            if ((pipe_status.read_bptr & PipeStatus::PtrMask) == pipe_status.bsize) {
                pipe_status.read_bptr &= PipeStatus::WrapBit;
                pipe_status.read_bptr ^= PipeStatus::WrapBit;
            }
            need_update = true;
        }
        if (need_update) {
            UpdatePipeStatus(pipe_status);
            while (!SendDataIsEmpty(2))
                RunTeakraSlice();
            SendData(2, pipe_status.slot_index);
        }
        return data;
    }
    u16 GetPipeReadableSize(u8 pipe_index) const {
        PipeStatus pipe_status = GetPipeStatus(pipe_index, PipeDirection::DSPtoCPU);
        u16 size = pipe_status.write_bptr - pipe_status.read_bptr;
        if (pipe_status.IsWrapped()) {
            size += pipe_status.bsize;
        }
        return size & PipeStatus::PtrMask;
    }

    void LoadComponent(std::span<const u8> buffer, std::span<const u8> special_segment) {
        if (loaded) {
            LOG_ERROR(Audio_DSP, "Component already loaded!");
            return;
        }

        teakra.Reset();
        ResetTiming();

        Dsp1 dsp(buffer);
        auto dsp_memory = teakra.GetDspMemory();
        u8* program = dsp_memory;
        u8* data = dsp_memory + DspDataOffset;
        for (const auto& segment : dsp.segments) {
            if (segment.memory_type == SegmentType::ProgramA ||
                segment.memory_type == SegmentType::ProgramB) {
                std::memcpy(program + segment.target * 2, segment.data.data(), segment.data.size());
            } else if (segment.memory_type == SegmentType::Data) {
                std::memcpy(data + segment.target * 2, segment.data.data(), segment.data.size());
            }
        }

        if (dsp.load_special_segment) {
            LoadSpecialSegment(dsp, special_segment);
        }

        core_timing.ScheduleEvent(TeakraSlice, teakra_slice_event, 0);

        if (multithread) {
            teakra_thread = std::thread(&Impl::TeakraThread, this, false);
        }

        // Wait for initialization
        if (dsp.recv_data_on_start) {
            for (u8 i = 0; i < 3; ++i) {
                do {
                    while (!teakra.RecvDataIsReady(i))
                        RunTeakraSlice();
                } while (teakra.RecvData(i) != 1);
            }
        }

        // Get pipe base address
        while (!teakra.RecvDataIsReady(2))
            RunTeakraSlice();
        pipe_base_waddr = teakra.RecvData(2);

        loaded = true;

        // Firmware can publish its pipe base before registering the pipe handlers. Finish
        // that DSP slice before returning, as the single-threaded path already does.
        if (multithread) {
            RunTeakraSlice();
        }
    }

    void LoadSpecialSegment(const Dsp1& dsp, std::span<const u8> special_segment) {
        const bool is_program = dsp.special_segment_type == SegmentType::ProgramA ||
                                dsp.special_segment_type == SegmentType::ProgramB;
        const u32 space_words = is_program ? 0x20000 : 0x10000;
        const u32 address = dsp.special_segment_address;
        const u32 size = dsp.special_segment_size;
        if (static_cast<u8>(dsp.special_segment_type) > static_cast<u8>(SegmentType::Data) ||
            address >= space_words || address + size / 2 > space_words ||
            size > special_segment.size()) {
            LOG_ERROR(Audio_DSP, "Invalid special segment type={} address=0x{:X} size=0x{:X}",
                      static_cast<u8>(dsp.special_segment_type), address, size);
            return;
        }
        u8* base = teakra.GetDspMemory() + (is_program ? 0 : DspDataOffset);
        std::memcpy(base + address * 2, special_segment.data(), size);
    }

    void UnloadComponent() {
        if (!loaded) {
            LOG_ERROR(Audio_DSP, "Component not loaded!");
            return;
        }

        loaded = false;

        // Send finalization signal via command/reply register 2
        constexpr u16 FinalizeSignal = 0x8000;
        while (!SendDataIsEmpty(2))
            RunTeakraSlice();

        SendData(2, FinalizeSignal);

        // Wait for completion
        while (!teakra.RecvDataIsReady(2))
            RunTeakraSlice();

        teakra.RecvData(2); // discard the value

        core_timing.UnscheduleEvent(teakra_slice_event, 0);
        StopTeakraThread();
    }
};

u16 DspLle::RecvData(u32 register_number) {
    while (!impl->teakra.RecvDataIsReady(register_number)) {
        impl->RunTeakraSlice();
    }
    return impl->teakra.RecvData(static_cast<u8>(register_number));
}

bool DspLle::RecvDataIsReady(u32 register_number) const {
    return impl->teakra.RecvDataIsReady(register_number);
}

void DspLle::SendData(u32 register_number, u16 value) {
    if (register_number >= 3) {
        LOG_ERROR(Audio_DSP, "Invalid register_number {}", register_number);
        return;
    }
    const u8 index = static_cast<u8>(register_number);
    while (!impl->SendDataIsEmpty(index)) {
        impl->RunTeakraSlice();
    }
    impl->SendData(index, value);
}

bool DspLle::SendDataIsEmpty(u32 register_number) const {
    if (register_number >= 3) {
        LOG_ERROR(Audio_DSP, "Invalid register_number {}", register_number);
        return true;
    }
    return impl->SendDataIsEmpty(static_cast<u8>(register_number));
}

void DspLle::SetSemaphore(u16 semaphore_value) {
    impl->SetSemaphore(semaphore_value);
}

std::vector<u8> DspLle::PipeRead(DspPipe pipe_number, std::size_t length) {
    return impl->ReadPipe(static_cast<u8>(pipe_number), static_cast<u16>(length));
}

std::size_t DspLle::GetPipeReadableSize(DspPipe pipe_number) const {
    return impl->GetPipeReadableSize(static_cast<u8>(pipe_number));
}

void DspLle::PipeWrite(DspPipe pipe_number, std::span<const u8> buffer) {
    impl->WritePipe(static_cast<u8>(pipe_number), buffer);
}

void DspLle::SetInterruptHandler(
    std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> handler) {
    impl->interrupt_handler = std::move(handler);
    auto Signal = [this](Service::DSP::InterruptType type, DspPipe pipe) {
        impl->QueueInterrupt(Impl::PendingInterrupt::Kind::Signal, type, pipe);
    };

    impl->teakra.SetRecvDataHandler(0, [this, Signal]() {
        if (!impl->loaded) {
            return;
        }
        Signal(Service::DSP::InterruptType::Zero, static_cast<DspPipe>(0));
    });
    impl->teakra.SetRecvDataHandler(1, [this, Signal]() {
        if (!impl->loaded) {
            return;
        }
        Signal(Service::DSP::InterruptType::One, static_cast<DspPipe>(0));
    });

    auto ProcessPipeEvent = [this, Signal](bool event_from_data) {
        if (!impl->loaded)
            return;

        auto& teakra = impl->teakra;
        if (event_from_data) {
            impl->data_signaled = true;
        } else {
            if ((teakra.GetSemaphore() & 0x8000) == 0)
                return;
            // The dsp module clears the bit every time it handles the interrupt.
            teakra.ClearSemaphore(0x8000);
            impl->semaphore_signaled = true;
        }
        if (impl->semaphore_signaled && impl->data_signaled) {
            impl->semaphore_signaled = impl->data_signaled = false;
            u16 slot = teakra.RecvData(2);
            u16 side = slot % 2;
            u16 pipe = slot / 2;
            ASSERT(pipe < 16);
            if (side != static_cast<u16>(PipeDirection::DSPtoCPU))
                return;
            if (pipe == 0) {
                // pipe 0 is for debug. 3DS automatically drains this pipe and discards the data
                impl->QueueInterrupt(Impl::PendingInterrupt::Kind::DrainDebugPipe);
            } else {
                Signal(Service::DSP::InterruptType::Pipe, static_cast<DspPipe>(pipe));
            }
        }
    };

    impl->teakra.SetRecvDataHandler(2, [ProcessPipeEvent]() { ProcessPipeEvent(true); });
    impl->teakra.SetSemaphoreHandler([ProcessPipeEvent]() { ProcessPipeEvent(false); });
}

void DspLle::LoadComponent(std::span<const u8> buffer, std::span<const u8, 0x214> filters) {
    impl->LoadComponent(buffer, filters);
}

void DspLle::UnloadComponent() {
    impl->UnloadComponent();
}

DspLle::DspLle(Core::System& system, bool multithread, bool use_jit)
    : DspLle(system, system.Memory(), system.CoreTiming(), multithread, use_jit) {}

DspLle::DspLle(Core::System& system, Memory::MemorySystem& memory, Core::Timing& timing,
               bool multithread, bool use_jit)
    : DspInterface(system), system(system),
      impl(std::make_unique<Impl>(timing, memory, multithread, use_jit)) {
    if (use_jit && !IsJitSupported()) {
        LOG_WARNING(Audio_DSP, "The DSP JIT is not supported on this host, using the interpreter");
    }
    Teakra::AHBMCallback ahbm;
    ahbm.read8 = [&memory](u32 address) -> u8 {
        return *memory.GetFCRAMPointer(address - Memory::FCRAM_PADDR);
    };
    ahbm.write8 = [&memory](u32 address, u8 value) {
        *memory.GetFCRAMPointer(address - Memory::FCRAM_PADDR) = value;
    };
    ahbm.read16 = [&memory](u32 address) -> u16 {
        u16 value;
        std::memcpy(&value, memory.GetFCRAMPointer(address - Memory::FCRAM_PADDR), sizeof(u16));
        return value;
    };
    ahbm.write16 = [&memory](u32 address, u16 value) {
        std::memcpy(memory.GetFCRAMPointer(address - Memory::FCRAM_PADDR), &value, sizeof(u16));
    };
    ahbm.read32 = [&memory](u32 address) -> u32 {
        u32 value;
        std::memcpy(&value, memory.GetFCRAMPointer(address - Memory::FCRAM_PADDR), sizeof(u32));
        return value;
    };
    ahbm.write32 = [&memory](u32 address, u32 value) {
        std::memcpy(memory.GetFCRAMPointer(address - Memory::FCRAM_PADDR), &value, sizeof(u32));
    };
    impl->teakra.SetAHBMCallback(ahbm);
    impl->teakra.SetAudioCallback(
        [this](std::array<s16, 2> sample) { OutputSample(std::move(sample)); });
}
DspLle::~DspLle() = default;

bool DspLle::IsMultithreaded() const {
    return impl->multithread;
}

void DspLle::PauseForState() {
    impl->PauseForState();
}

void DspLle::ResumeAfterStateSave() {
    impl->ResumeAfterStateSave();
}

void DspLle::ResumeAfterStateLoad() {
    if (impl->multithread && impl->loaded) {
        impl->teakra_thread =
            std::thread(&Impl::TeakraThread, impl.get(), impl->restored_completed_slice);
    }
}

template <class Archive>
void DspLle::serialize(Archive& ar, const unsigned int) {
    u32 version = 2;
    ar & version;
    if (version != 2)
        throw std::runtime_error("Unsupported LLE audio state version");
    bool loaded = impl->loaded;
    bool completed_slice = impl->multithread && loaded;
    ar & loaded;
    ar & completed_slice;
    ar & impl->pipe_base_waddr;
    ar & impl->semaphore_signaled;
    ar & impl->data_signaled;

    u64 dsp_cycles = impl->dsp_cycles.load();
    u64 step_end = impl->step_end.load();
    ar & dsp_cycles;
    ar & step_end;
    ar & impl->sync_cycles;
    ar & impl->sync_ticks;
    ar & impl->last_arrival;
    for (auto& pending : impl->index_data_pending) {
        ar & pending;
    }

    u32 host_write_count = static_cast<u32>(impl->host_writes.size());
    ar & host_write_count;
    if constexpr (Archive::is_loading::value) {
        impl->host_writes.clear();
        for (u32 i = 0; i < host_write_count; ++i) {
            Impl::HostWrite w;
            u8 kind = 0;
            ar & w.arrival_cycle;
            ar & kind;
            ar & w.index;
            ar & w.value;
            w.kind = static_cast<Impl::HostWrite::Kind>(kind);
            if (w.kind == Impl::HostWrite::Kind::SendData &&
                w.index >= impl->index_data_pending.size()) {
                throw std::runtime_error("Invalid LLE host write index");
            }
            impl->host_writes.push_back(w);
        }
    } else {
        for (const auto& w : impl->host_writes) {
            u64 arrival_cycle = w.arrival_cycle;
            u8 kind = static_cast<u8>(w.kind);
            u8 index = w.index;
            u16 value = w.value;
            ar & arrival_cycle;
            ar & kind;
            ar & index;
            ar & value;
        }
    }

    u32 pending_interrupt_count = static_cast<u32>(impl->pending_interrupts.size());
    ar & pending_interrupt_count;
    if constexpr (Archive::is_loading::value) {
        impl->pending_interrupts.clear();
        for (u32 i = 0; i < pending_interrupt_count; ++i) {
            Impl::PendingInterrupt p;
            u8 kind = 0;
            u32 type = 0;
            u32 pipe = 0;
            ar & p.cycle;
            ar & kind;
            ar & type;
            ar & pipe;
            p.kind = static_cast<Impl::PendingInterrupt::Kind>(kind);
            p.type = static_cast<Service::DSP::InterruptType>(type);
            p.pipe = static_cast<DspPipe>(pipe);
            impl->pending_interrupts.push_back(p);
        }
    } else {
        for (const auto& p : impl->pending_interrupts) {
            u64 cycle = p.cycle;
            u8 kind = static_cast<u8>(p.kind);
            u32 type = static_cast<u32>(p.type);
            u32 pipe = static_cast<u32>(p.pipe);
            ar & cycle;
            ar & kind;
            ar & type;
            ar & pipe;
        }
    }

    std::vector<u8> state;
    if constexpr (Archive::is_saving::value)
        state = impl->teakra.SaveState();
    ar & state;
    if constexpr (Archive::is_loading::value) {
        if (completed_slice != (impl->multithread && loaded))
            throw std::runtime_error("LLE audio state thread mode mismatch");
        impl->dsp_cycles.store(dsp_cycles);
        impl->step_end.store(step_end);
        impl->teakra.LoadState(state);
        impl->loaded = loaded;
        impl->restored_completed_slice = completed_slice;
    }
}

SERIALIZE_IMPL(DspLle)

bool DspLle::IsJitSupported() {
    return Teakra::Teakra::IsJitSupported();
}
} // namespace AudioCore
