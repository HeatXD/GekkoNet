#pragma once

#include <memory>

#include "gekkonet.h"
#include "gekko_types.h"
#include "session.h"
#include "event.h"
#include "replay.h"
#include "playback.h"
#include "sync.h"

namespace Gekko {

    class ReplaySession : public GekkoSession {
    public:
        ReplaySession();

        void Init(GekkoConfig* config) override;

        GekkoGameEvent** UpdateSession(i32* count) override;

        GekkoSessionEvent** Events(i32* count) override;

        bool LoadReplay(const u8* replay_data, u32 length) override;

        const u8* ReplayUserData(u32& length) override;

        bool EnableRewind(u32 max_frames, u32 interval) override;

        bool SetPlaybackSpeed(f32 speed) override;

        bool Seek(Frame frame) override;

        bool PlaybackPosition(Frame& frame, Frame& first, Frame& last) override;

    private:
        void AddInitialStateLoad();

        bool AddNextReplayInputs();

        void Play();

        void PlayFrame(Frame frame, Frame target, bool seeking);

        void AddFrameSave(Frame frame, Frame target);

        void VerifyChecksum();

    private:
        bool _started;

        bool _finished;

        bool _desynced;

        ChecksumQueue _checksums;

        GekkoConfig _config;

        SyncSystem _sync;

        GameEventSystem _game_events;

        SessionEventSystem _session_events;

        ReplaySystem _replay;

        PlaybackSystem _playback;

        std::unique_ptr<u8[]> _inputs;
    };
}
