#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <vector>

#include "event.h"
#include "gekko_types.h"
#include "input.h"

namespace Gekko {

    class ChecksumQueue {
    public:
        void Init(u32 state_size);

        void Clear();

        void Add(Frame frame, u32 expected, const u32* kept, GameEventSystem& events);

        template<typename Visit>
        void Take(Visit visit)
        {
            for (auto& entry : _entries) {
                visit(entry.frame, entry.kept ? *entry.kept : entry.checksum, entry.expected);
            }
            _entries.clear();
        }

    private:
        struct Entry {
            Frame frame;
            u32 expected;
            u32 checksum;
            u32 state_len;
            const u32* kept;
        };

        std::deque<Entry> _entries;

        std::unique_ptr<u8[]> _scratch;

        u32 _state_size = 0;
    };

    class PlaybackSystem {
    public:
        using InputSource = std::function<const u8*(Frame)>;

        void Init(u32 state_size, u32 inputs_size);

        void EnableRewind(u32 max_frames, u32 interval);

        bool NeedsState() const;

        bool IsStarted() const;

        void Start(Frame frame, GameEventSystem& events);

        void Reset();

        void Compact();

        void SetSpeed(f32 speed);

        bool IsPlayingForward() const;

        void Seek(Frame frame);

        bool Interrupt(Frame target, bool seeking);

        Frame FirstFrame(Frame shown) const;

        Frame Step(Frame shown, Frame first, Frame last, bool& seeking, bool& blocked);

        void AddRewindEvents(Frame frame, GameEventSystem& events, const InputSource& inputs);

        bool HasPlayed(Frame frame) const;

        const u32* PlayNewFrame(Frame frame, Frame target, GameEventSystem& events);

        Frame NextInputFrame() const;

        void AddInputs(Frame frame, const u8* inputs);

        const u8* Inputs(Frame frame) const;

        void TrimInputs(Frame first);

    private:
        static const i64 SPEED_SCALE = 1000;

        static const u32 KEYFRAME_INTERVAL = 8;

        static const u64 MAX_PENDING_BYTES = 64 * 1024 * 1024;

        struct PackedState {
            Frame frame = GameInput::NULL_FRAME;
            bool written = false;
            bool encoded = false;
            bool keyframe = false;
            u32 length = 0;
            std::vector<u8> bytes;
        };

        struct PendingSave {
            Frame frame;
            bool block;
            u32 state_len;
            u32 checksum;
            std::unique_ptr<u8[]> buffer;
        };

        static void Pack(PackedState& packed, const u8* data, u32 length);

        static void Unpack(const PackedState& packed, std::vector<u8>& out);

        Frame OldestFrame() const;

        Frame SnapshotFrame(Frame frame) const;

        const u32* AddSave(Frame frame, bool block, GameEventSystem& events);

        void StoreSnapshot(PendingSave& save);

        PackedState* Snapshot(Frame frame);

        bool IsStored(Frame frame);

        bool IsInBlock(Frame frame) const;

        bool DecodeSnapshot(size_t index, std::vector<u8>& out);

        bool Decode(Frame frame, std::vector<u8>& out);

        void StartBlock(Frame snapshot);

        void DropOldFrames();

        void ForgetStates();

    private:
        bool _rewind_enabled = false;

        bool _started = false;

        bool _seek_pending = false;

        u32 _max_frames = 0;

        u32 _interval = 1;

        u32 _checkpoint = 1;

        u32 _state_size = 0;

        u32 _inputs_size = 0;

        i64 _speed = SPEED_SCALE;

        i64 _accumulated = 0;

        Frame _seek_frame = 0;

        Frame _first_frame = 0;

        Frame _last_frame = 0;

        Frame _first_snapshot = 0;

        Frame _first_input = 0;

        size_t _input_offset = 0;

        Frame _block = 0;

        Frame _previous_frame = GameInput::NULL_FRAME;

        std::deque<PackedState> _snapshots;

        std::vector<PackedState> _block_states;

        std::vector<u8> _inputs;

        std::vector<u8> _previous;

        std::vector<u8> _loaded;

        std::deque<PendingSave> _pending;

        std::vector<std::unique_ptr<u8[]>> _buffers;
    };
}
