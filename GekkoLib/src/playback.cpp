#include "playback.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "compression.h"
#include "log.h"

void Gekko::ChecksumQueue::Init(u32 state_size)
{
    _state_size = state_size;
    _scratch.reset();
    _entries.clear();
}

void Gekko::ChecksumQueue::Clear()
{
    _entries.clear();
}

void Gekko::ChecksumQueue::Add(Frame frame, u32 expected, const u32* kept, GameEventSystem& events)
{
    _entries.push_back({ frame, expected, 0, _state_size, kept });

    if (kept) {
        return;
    }

    if (!_scratch) {
        _scratch = std::make_unique<u8[]>(_state_size);
    }

    auto& entry = _entries.back();
    events.AddStateSaveEvent(frame, _scratch.get(), &entry.state_len, &entry.checksum);
}

void Gekko::PlaybackSystem::Init(u32 state_size, u32 inputs_size)
{
    _state_size = state_size;
    _inputs_size = inputs_size;
    _speed = SPEED_SCALE;
    _accumulated = 0;
    _pending.clear();
    _buffers.clear();
    Reset();
}

void Gekko::PlaybackSystem::EnableRewind(u32 max_frames, u32 interval)
{
    _rewind_enabled = true;
    _max_frames = max_frames;
    _interval = std::max(interval, 1u);
    _checkpoint = (u32)std::ceil(std::sqrt((f64)_interval));
    ForgetStates();
}

bool Gekko::PlaybackSystem::NeedsState() const
{
    return _rewind_enabled && !_started;
}

bool Gekko::PlaybackSystem::IsStarted() const
{
    return _started;
}

void Gekko::PlaybackSystem::Start(Frame frame, GameEventSystem& events)
{
    if (!_rewind_enabled) {
        return;
    }

    ForgetStates();
    TrimInputs(frame + 1);
    _started = true;
    _first_frame = frame;
    _last_frame = frame;
    _first_snapshot = frame;

    _snapshots.emplace_back();
    _snapshots.back().frame = frame;
    AddSave(frame, false, events);
}

void Gekko::PlaybackSystem::Reset()
{
    ForgetStates();
    _seek_pending = false;
    _inputs.clear();
    _input_offset = 0;
    _first_input = 0;
}

void Gekko::PlaybackSystem::ForgetStates()
{
    _started = false;
    _block = GameInput::NULL_FRAME;
    _previous_frame = GameInput::NULL_FRAME;
    _snapshots.clear();
    _block_states.clear();
    _previous.clear();
    _loaded.clear();
}

void Gekko::PlaybackSystem::Compact()
{
    for (auto& save : _pending) {
        const u32 length = std::min(save.state_len, _state_size);
        save.state_len = length;

        if (!save.block) {
            StoreSnapshot(save);
        }
        else if (IsInBlock(save.frame)) {
            auto& state = _block_states[save.frame - _block];
            if (state.frame == save.frame) {
                Pack(state, save.buffer.get(), length);
                state.written = true;
            }
        }

        _buffers.push_back(std::move(save.buffer));
    }

    _pending.clear();

    if (_speed >= 0 && _buffers.size() > 1) {
        _buffers.resize(1);
    }
}

void Gekko::PlaybackSystem::SetSpeed(f32 speed)
{
    _speed = (i64)std::llround((f64)speed * SPEED_SCALE);
    _accumulated = 0;
}

bool Gekko::PlaybackSystem::IsPlayingForward() const
{
    return !_seek_pending && _speed > 0;
}

void Gekko::PlaybackSystem::Seek(Frame frame)
{
    _seek_frame = frame;
    _seek_pending = true;
}

bool Gekko::PlaybackSystem::Interrupt(Frame target, bool seeking)
{
    if ((u64)_pending.size() * _state_size < MAX_PENDING_BYTES) {
        return false;
    }

    if (seeking) {
        Seek(target);
    }

    return true;
}

Frame Gekko::PlaybackSystem::FirstFrame(Frame shown) const
{
    return _started ? std::min(shown, OldestFrame()) : shown;
}

Frame Gekko::PlaybackSystem::Step(Frame shown, Frame first, Frame last, bool& seeking, bool& blocked)
{
    seeking = _seek_pending;
    blocked = false;

    if (_seek_pending) {
        _seek_pending = false;
        _accumulated = 0;
        return std::clamp(_seek_frame, first, std::max(first, last));
    }

    _accumulated += _speed;
    const i64 steps = _accumulated / SPEED_SCALE;
    _accumulated -= steps * SPEED_SCALE;

    const i64 target = (i64)shown + steps;
    if (target > last) {
        blocked = true;
        _accumulated = 0;
        return std::max(shown, last);
    }

    if (target < first) {
        _accumulated = 0;
        return std::min(shown, first);
    }

    return (Frame)target;
}

void Gekko::PlaybackSystem::AddRewindEvents(Frame frame, GameEventSystem& events, const InputSource& inputs)
{
    if (IsStored(frame) && Decode(frame, _loaded)) {
        events.AddStateLoadEvent(frame, _loaded.data(), (u32)_loaded.size());
        return;
    }

    const Frame snapshot = SnapshotFrame(frame);
    if (_block != snapshot || _block_states.empty()) {
        StartBlock(snapshot);
    }

    Frame from = frame - 1;
    while (!IsStored(from)) {
        GEKKO_ASSERT(from > _first_snapshot);
        from--;
    }

    Decode(from, _loaded);
    events.AddStateLoadEvent(from, _loaded.data(), (u32)_loaded.size());

    const Frame step = frame - from <= (Frame)_checkpoint ? 1 : (Frame)_checkpoint;

    for (Frame resimulated = from + 1; resimulated <= frame; resimulated++) {
        const u8* input = inputs(resimulated);
        GEKKO_ASSERT(input);

        events.AddAdvanceEvent(resimulated, input, true);

        if (resimulated == frame || (resimulated - snapshot) % step == 0) {
            _block_states[resimulated - snapshot].frame = resimulated;
            AddSave(resimulated, true, events);
        }
    }
}

bool Gekko::PlaybackSystem::HasPlayed(Frame frame) const
{
    return _started && frame <= _last_frame;
}

const u32* Gekko::PlaybackSystem::PlayNewFrame(Frame frame, Frame target, GameEventSystem& events)
{
    if (!_started) {
        return nullptr;
    }

    GEKKO_ASSERT(frame == _last_frame + 1);

    _last_frame = frame;
    DropOldFrames();

    if (frame != SnapshotFrame(frame)) {
        return nullptr;
    }

    if (_max_frames > 0 && (i64)frame + _interval <= (i64)target - _max_frames) {
        _snapshots.clear();
        _first_snapshot = frame + (Frame)_interval;
        return nullptr;
    }

    if (_snapshots.empty()) {
        _first_snapshot = frame;
    }

    _snapshots.emplace_back();
    _snapshots.back().frame = frame;
    return AddSave(frame, false, events);
}

Frame Gekko::PlaybackSystem::NextInputFrame() const
{
    if (_inputs_size == 0) {
        return _first_input;
    }

    return _first_input + (Frame)((_inputs.size() - _input_offset) / _inputs_size);
}

void Gekko::PlaybackSystem::AddInputs(Frame frame, const u8* inputs)
{
    if (frame != NextInputFrame()) {
        return;
    }

    _inputs.insert(_inputs.end(), inputs, inputs + _inputs_size);
}

const u8* Gekko::PlaybackSystem::Inputs(Frame frame) const
{
    const Frame index = frame - _first_input;
    if (index < 0 || frame >= NextInputFrame()) {
        return nullptr;
    }

    return _inputs.data() + _input_offset + (size_t)index * _inputs_size;
}

void Gekko::PlaybackSystem::TrimInputs(Frame first)
{
    if (first >= NextInputFrame()) {
        _inputs.clear();
        _input_offset = 0;
        _first_input = first;
        return;
    }

    if (first > _first_input) {
        _input_offset += (size_t)(first - _first_input) * _inputs_size;
        _first_input = first;
    }

    if (_input_offset > 0 && _input_offset * 2 >= _inputs.size()) {
        _inputs.erase(_inputs.begin(), _inputs.begin() + _input_offset);
        _input_offset = 0;
    }
}

void Gekko::PlaybackSystem::Pack(PackedState& packed, const u8* data, u32 length)
{
    auto encoded = Compression::RLEEncode(data, length);
    packed.encoded = encoded.size() < length;
    if (packed.encoded) {
        packed.bytes = std::move(encoded);
    }
    else {
        packed.bytes.assign(data, data + length);
    }
    packed.bytes.shrink_to_fit();
    packed.length = length;
}

void Gekko::PlaybackSystem::Unpack(const PackedState& packed, std::vector<u8>& out)
{
    if (packed.encoded) {
        out = Compression::RLEDecode(packed.bytes.data(), (u32)packed.bytes.size());
    }
    else {
        out = packed.bytes;
    }
}

Frame Gekko::PlaybackSystem::OldestFrame() const
{
    if (_max_frames == 0) {
        return _first_snapshot;
    }

    return std::max(_first_snapshot, _last_frame - (Frame)_max_frames);
}

Frame Gekko::PlaybackSystem::SnapshotFrame(Frame frame) const
{
    return _first_frame + (frame - _first_frame) / (Frame)_interval * (Frame)_interval;
}

const u32* Gekko::PlaybackSystem::AddSave(Frame frame, bool block, GameEventSystem& events)
{
    std::unique_ptr<u8[]> buffer;
    if (_buffers.empty()) {
        buffer = std::make_unique<u8[]>(_state_size);
    }
    else {
        buffer = std::move(_buffers.back());
        _buffers.pop_back();
    }

    _pending.push_back({ frame, block, _state_size, 0, std::move(buffer) });

    auto& save = _pending.back();
    events.AddStateSaveEvent(frame, save.buffer.get(), &save.state_len, &save.checksum);
    return &save.checksum;
}

void Gekko::PlaybackSystem::StoreSnapshot(PendingSave& save)
{
    PackedState* snapshot = Snapshot(save.frame);
    if (!snapshot || snapshot->written) {
        return;
    }

    const size_t index = (size_t)((save.frame - _first_snapshot) / (Frame)_interval);
    const u8* data = save.buffer.get();

    u32 since_keyframe = 0;
    for (size_t i = index; i > 0 && !_snapshots[i - 1].keyframe; i--) {
        since_keyframe++;
    }

    const bool delta = index > 0 && _previous_frame == _snapshots[index - 1].frame &&
        since_keyframe + 1 < KEYFRAME_INTERVAL;

    if (delta) {
        std::vector<u8> difference(data, data + save.state_len);
        for (size_t i = 0; i < difference.size() && i < _previous.size(); i++) {
            difference[i] ^= _previous[i];
        }
        Pack(*snapshot, difference.data(), save.state_len);
    }
    else {
        Pack(*snapshot, data, save.state_len);
    }

    snapshot->keyframe = !delta;
    snapshot->written = true;
    _previous.assign(data, data + save.state_len);
    _previous_frame = save.frame;
}

Gekko::PlaybackSystem::PackedState* Gekko::PlaybackSystem::Snapshot(Frame frame)
{
    if (frame < _first_snapshot || frame != SnapshotFrame(frame)) {
        return nullptr;
    }

    const size_t index = (size_t)((frame - _first_snapshot) / (Frame)_interval);
    return index < _snapshots.size() ? &_snapshots[index] : nullptr;
}

bool Gekko::PlaybackSystem::IsStored(Frame frame)
{
    const PackedState* snapshot = Snapshot(frame);
    if (snapshot) {
        return snapshot->written;
    }

    if (!IsInBlock(frame)) {
        return false;
    }

    const auto& state = _block_states[frame - _block];
    return state.written && state.frame == frame;
}

bool Gekko::PlaybackSystem::IsInBlock(Frame frame) const
{
    return !_block_states.empty() && _block == SnapshotFrame(frame) && frame != _block;
}

bool Gekko::PlaybackSystem::DecodeSnapshot(size_t index, std::vector<u8>& out)
{
    size_t keyframe = index;
    while (!_snapshots[keyframe].keyframe) {
        if (keyframe == 0) {
            return false;
        }
        keyframe--;
    }

    Unpack(_snapshots[keyframe], out);

    std::vector<u8> difference;
    for (size_t i = keyframe + 1; i <= index; i++) {
        Unpack(_snapshots[i], difference);
        for (size_t b = 0; b < difference.size() && b < out.size(); b++) {
            difference[b] ^= out[b];
        }
        out.swap(difference);
    }

    return true;
}

bool Gekko::PlaybackSystem::Decode(Frame frame, std::vector<u8>& out)
{
    if (Snapshot(frame)) {
        if (frame == _previous_frame) {
            out = _previous;
            return true;
        }
        return DecodeSnapshot((size_t)((frame - _first_snapshot) / (Frame)_interval), out);
    }

    Unpack(_block_states[frame - _block], out);
    return true;
}

void Gekko::PlaybackSystem::StartBlock(Frame snapshot)
{
    _block_states.resize(_interval);

    for (auto& state : _block_states) {
        state = PackedState();
    }

    _block = snapshot;
}

void Gekko::PlaybackSystem::DropOldFrames()
{
    if (_max_frames == 0) {
        return;
    }

    const Frame oldest = _last_frame - (Frame)_max_frames;
    while (_snapshots.size() > 1 && _first_snapshot + (Frame)_interval <= oldest) {
        const bool rekey = _snapshots[0].written && _snapshots[1].written && !_snapshots[1].keyframe;

        std::vector<u8> next;
        if (rekey) {
            DecodeSnapshot(1, next);
        }

        _snapshots.pop_front();
        _first_snapshot += (Frame)_interval;

        if (rekey) {
            Pack(_snapshots.front(), next.data(), (u32)next.size());
            _snapshots.front().keyframe = true;
        }
    }

    TrimInputs(std::min(_first_snapshot, _last_frame) + 1);
}
