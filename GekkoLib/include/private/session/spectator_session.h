#pragma once

#include "gekkonet.h"
#include "gekko_types.h"
#include "session.h"
#include "backend.h"
#include "event.h"
#include "replay.h"
#include "playback.h"
#include "sync.h"

#include <vector>

namespace Gekko {

	class SpectatorSession : public GekkoSession {
    public:
        SpectatorSession();

        void Init(GekkoConfig* config) override;

        void SetNetAdapter(GekkoNetAdapter* adapter) override;

        i32 AddActor(GekkoPlayerType type, GekkoNetAddress* addr) override;

        bool DisconnectActor(i32 actor) override;

        void SetDisconnectTimeout(u32 timeout) override;

        GekkoGameEvent** UpdateSession(i32* count) override;

        GekkoSessionEvent** Events(i32* count) override;

        i32 SpectatorBufferedFrames() override;

        void NetworkStats(i32 player, GekkoNetworkStats* stats) override;

        void NetworkPoll() override;

        bool StartRecording(bool save_initial_state, bool disable_compression) override;

        const u8* StopRecording(u32& length) override;

        const u8* PeekRecording(u32& length) override;

        bool RecordChecksums(u32 interval) override;

        bool SetReplayUserData(const u8* data, u32 length) override;

        bool EnableRewind(u32 max_frames, u32 interval) override;

        bool SetPlaybackSpeed(f32 speed) override;

        bool Seek(Frame frame) override;

        bool PlaybackPosition(Frame& frame, Frame& first, Frame& last) override;

	private:
        // room for a spectator that fell behind (a minute at 60 fps).
        static const u32 CATCH_UP_FRAMES = 3600;

        u32 InputBufferSize() const;

		void Poll();

		bool AllActorsValid();

		void HandleReceivedInputs();

        bool ShouldDelaySpectator();

        void UpdateRecording();

        void FlushRecording();

        void RecordInputs();

        void RecordPendingChecksums();

        void StoreReceivedInputs();

        void Play();

        bool PlayFrame(Frame frame, Frame target, bool seeking);

        void AddFrameSave(Frame frame, Frame target);

	private:
		bool _started;

        bool _delay_spectator;

		Frame _last_saved_frame;

		GekkoConfig _config;

		SyncSystem _sync;

        GekkoNetAdapter* _host;

		MessageSystem _msg;

        GameEventSystem _game_events;

        ReplaySystem _replay;

        PlaybackSystem _playback;

        bool _spectator_state_pending;

        Frame _spectator_state_frame;

        std::vector<u8> _spectator_state;

        // a spectator does not save on its own, it saves the frames a recording checksums.
        ChecksumQueue _checksums;
	};
}
