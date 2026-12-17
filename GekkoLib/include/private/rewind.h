#pragma once

#include <deque>
#include <memory>

#include "gekko_types.h"
#include "storage.h"

namespace Gekko {

    class RewindSystem {
    public:
        void Init(u32 state_size, u32 inputs_size);

        void Enable(u32 max_frames);

        bool IsEnabled() const;

        bool NeedsState() const;

        u32 RewindableFrames(Frame current) const;

        bool Rewind(u32 frames, Frame current);

        bool TakeRewind(Frame& frame);

        void Reset();

        StateEntry* SaveState(Frame frame);

        StateEntry* State(Frame frame);

        bool HasPlayed(Frame frame) const;

        Frame NextInputFrame() const;

        void AddInputs(Frame frame, const u8* inputs);

        const u8* Inputs(Frame frame) const;

    private:
        void DropOldestFrame();

    private:
        bool _enabled = false;

        bool _rewind_pending = false;

        u32 _max_frames = 0;

        u32 _state_size = 0;

        u32 _inputs_size = 0;

        Frame _first_frame = 0;

        Frame _rewind_frame = 0;

        std::deque<std::unique_ptr<StateEntry>> _states;

        std::deque<std::unique_ptr<u8[]>> _inputs;

        std::unique_ptr<StateEntry> _spare_state;

        std::unique_ptr<u8[]> _spare_inputs;
    };
}
