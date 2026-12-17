#include "rewind.h"

#include <algorithm>
#include <cstring>

#include "log.h"

void Gekko::RewindSystem::Init(u32 state_size, u32 inputs_size)
{
    _state_size = state_size;
    _inputs_size = inputs_size;
    _spare_state.reset();
    _spare_inputs.reset();
    Reset();
}

void Gekko::RewindSystem::Enable(u32 max_frames)
{
    _enabled = true;
    _max_frames = max_frames;
    Reset();
}

bool Gekko::RewindSystem::IsEnabled() const
{
    return _enabled;
}

bool Gekko::RewindSystem::NeedsState() const
{
    return _enabled && _states.empty();
}

u32 Gekko::RewindSystem::RewindableFrames(Frame current) const
{
    if (_states.empty()) {
        return 0;
    }

    const Frame shown = _rewind_pending ? _rewind_frame : current - 1;
    return (u32)std::max(0, shown - _first_frame);
}

bool Gekko::RewindSystem::Rewind(u32 frames, Frame current)
{
    const u32 rewindable = RewindableFrames(current);
    if (frames == 0 || rewindable == 0) {
        return false;
    }

    const Frame shown = _rewind_pending ? _rewind_frame : current - 1;
    _rewind_frame = shown - (Frame)std::min(frames, rewindable);
    _rewind_pending = true;
    return true;
}

bool Gekko::RewindSystem::TakeRewind(Frame& frame)
{
    if (!_rewind_pending) {
        return false;
    }

    _rewind_pending = false;
    frame = _rewind_frame;
    return true;
}

void Gekko::RewindSystem::Reset()
{
    _rewind_pending = false;
    _first_frame = 0;
    _states.clear();
    _inputs.clear();
}

Gekko::StateEntry* Gekko::RewindSystem::SaveState(Frame frame)
{
    if (!_enabled) {
        return nullptr;
    }

    if (_states.empty()) {
        _first_frame = frame;
    }

    GEKKO_ASSERT(frame == _first_frame + (Frame)_states.size());

    auto state = std::move(_spare_state);
    if (!state) {
        state = std::make_unique<StateEntry>();
        state->state = std::make_unique<u8[]>(_state_size);
    }

    state->state_len = _state_size;
    _states.push_back(std::move(state));

    if (_max_frames > 0 && _states.size() > (size_t)_max_frames + 1) {
        DropOldestFrame();
    }

    return _states.back().get();
}

Gekko::StateEntry* Gekko::RewindSystem::State(Frame frame)
{
    const Frame index = frame - _first_frame;
    if (index < 0 || index >= (Frame)_states.size()) {
        return nullptr;
    }

    return _states[index].get();
}

bool Gekko::RewindSystem::HasPlayed(Frame frame) const
{
    return !_states.empty() && frame < _first_frame + (Frame)_states.size();
}

Frame Gekko::RewindSystem::NextInputFrame() const
{
    return _first_frame + 1 + (Frame)_inputs.size();
}

void Gekko::RewindSystem::AddInputs(Frame frame, const u8* inputs)
{
    if (!_enabled || _states.empty() || frame != NextInputFrame()) {
        return;
    }

    auto stored = std::move(_spare_inputs);
    if (!stored) {
        stored = std::make_unique<u8[]>(_inputs_size);
    }

    std::memcpy(stored.get(), inputs, _inputs_size);
    _inputs.push_back(std::move(stored));
}

const u8* Gekko::RewindSystem::Inputs(Frame frame) const
{
    const Frame index = frame - _first_frame - 1;
    if (index < 0 || index >= (Frame)_inputs.size()) {
        return nullptr;
    }

    return _inputs[index].get();
}

void Gekko::RewindSystem::DropOldestFrame()
{
    _spare_state = std::move(_states.front());
    _states.pop_front();

    if (!_inputs.empty()) {
        _spare_inputs = std::move(_inputs.front());
        _inputs.pop_front();
    }

    _first_frame++;
}
