#pragma once

#include <memory>

#include "gekkonet.h"
#include "gekko_types.h"
#include "session.h"
#include "event.h"
#include "replay.h"
#include "rewind.h"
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

        bool EnableRewind(u32 max_frames) override;

        bool Rewind(u32 frames) override;

        u32 RewindableFrames() override;

    private:
        void AddInitialStateLoad();

        bool AddNextReplayInputs();

        void AdvanceFrame();

        void LoadRewindState(Frame frame);

        void AddFrameSave(Frame frame);

        void VerifyChecksum();

    private:
        bool _started;

        bool _finished;

        bool _desynced;

        u32 _recorded_checksum;

        StateEntry _checksum_state;

        StateEntry* _checksum_pending;

        GekkoConfig _config;

        SyncSystem _sync;

        GameEventSystem _game_events;

        SessionEventSystem _session_events;

        ReplaySystem _replay;

        RewindSystem _rewind;

        std::unique_ptr<u8[]> _inputs;
    };
}
