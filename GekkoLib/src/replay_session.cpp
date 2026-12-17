#include "session/replay_session.h"

#include "log.h"

#include <cstring>

Gekko::ReplaySession::ReplaySession()
{
    _started = false;
    _finished = false;
    _desynced = false;
    _checksum_pending = nullptr;
    _recorded_checksum = 0;
    _inputs = nullptr;
    _config = GekkoConfig();
}

void Gekko::ReplaySession::Init(GekkoConfig* config)
{
    // no-op: a replay session is configured by the replay it loads.
}

GekkoGameEvent** Gekko::ReplaySession::UpdateSession(i32* count)
{
    _session_events.Reset();

    _game_events.Clear();

    if (_replay.IsReplaying()) {
        _game_events.Reset();

        if (!_started) {
            _started = true;
            _session_events.AddSessionStartedEvent();
            AddInitialStateLoad();
        }

        // the game handled the save of the previous frame by now.
        VerifyChecksum();

        Frame rewind_frame = GameInput::NULL_FRAME;
        if (_rewind.TakeRewind(rewind_frame)) {
            LoadRewindState(rewind_frame);
        }
        else {
            AdvanceFrame();
        }
    }

    *count = _game_events.Count();
    return _game_events.Data();
}

GekkoSessionEvent** Gekko::ReplaySession::Events(i32* count)
{
    *count = (i32)_session_events.GetRecentEvents().size();
    return _session_events.GetRecentEvents().data();
}

bool Gekko::ReplaySession::LoadReplay(const u8* replay_data, u32 length)
{
    if (!_replay.LoadReplay(replay_data, length)) {
        return false;
    }

    _config = _replay.Config();

    _started = false;
    _finished = false;
    _desynced = false;
    _checksum_pending = nullptr;
    _recorded_checksum = 0;

    try {
        _sync.Init(_config.num_players, _config.input_size);

        _game_events.Init(_config.input_size * _config.num_players);

        _inputs = std::make_unique<u8[]>(_config.input_size * _config.num_players);

        _rewind.Init(_config.state_size, _config.input_size * _config.num_players);

        _checksum_state = StateEntry();
        _checksum_state.state = std::make_unique<u8[]>(_config.state_size);
        _checksum_state.state_len = _config.state_size;
    }
    catch (...) {
        Log(GekkoLogError, "replay does not fit in memory");
        _replay.Reset();
        return false;
    }

    _session_events.Reset();

    return true;
}

void Gekko::ReplaySession::AddInitialStateLoad()
{
    const u8* state = _replay.ReplayState();

    if (!state) {
        return;
    }

    _game_events.AddStateLoadEvent(_sync.GetCurrentFrame() - 1, (u8*)state, _config.state_size);
}

bool Gekko::ReplaySession::AddNextReplayInputs()
{
    if (!_inputs || !_replay.NextReplayInput(_inputs.get())) {
        return false;
    }

    const Frame frame = _sync.GetCurrentFrame();

    for (u8 player = 0; player < _config.num_players; player++) {
        _sync.AddRemoteInput(player, _inputs.get() + (player * _config.input_size), frame);
    }

    return true;
}

const u8* Gekko::ReplaySession::ReplayUserData(u32& length)
{
    return _replay.UserData(length);
}

bool Gekko::ReplaySession::EnableRewind(u32 max_frames)
{
    _rewind.Enable(max_frames);
    return true;
}

bool Gekko::ReplaySession::Rewind(u32 frames)
{
    return _rewind.Rewind(frames, _sync.GetCurrentFrame());
}

u32 Gekko::ReplaySession::RewindableFrames()
{
    return _rewind.RewindableFrames(_sync.GetCurrentFrame());
}

void Gekko::ReplaySession::AdvanceFrame()
{
    const Frame frame = _sync.GetCurrentFrame();

    if (_rewind.HasPlayed(frame)) {
        _game_events.AddAdvanceEvent(frame, _rewind.Inputs(frame));
        _sync.IncrementFrame();
        return;
    }

    if (_rewind.NeedsState()) {
        _game_events.AddStateSaveEvent(frame - 1, _rewind.SaveState(frame - 1));
    }

    if (!AddNextReplayInputs()) {
        if (!_finished) {
            _finished = true;
            _session_events.AddReplayFinishedEvent();
        }
        return;
    }

    if (_game_events.AddAdvanceEvent(_sync, false)) {
        _rewind.AddInputs(frame, _inputs.get());
        AddFrameSave(frame);
        _sync.IncrementFrame();
    }
}

void Gekko::ReplaySession::LoadRewindState(Frame frame)
{
    auto state = _rewind.State(frame);

    _game_events.AddStateLoadEvent(frame, state->state.get(), state->state_len);
    _sync.SetCurrentFrame(frame + 1);
    _finished = false;
}

void Gekko::ReplaySession::AddFrameSave(Frame frame)
{
    const bool verify = !_desynced && _replay.RecordedChecksum(frame, _recorded_checksum);

    StateEntry* state = _rewind.SaveState(frame);
    if (!state && !verify) {
        return;
    }

    if (!state) {
        state = &_checksum_state;
    }

    _game_events.AddStateSaveEvent(frame, state);

    if (verify) {
        _checksum_pending = state;
    }
}

void Gekko::ReplaySession::VerifyChecksum()
{
    if (!_checksum_pending) {
        return;
    }

    const StateEntry* state = _checksum_pending;
    _checksum_pending = nullptr;

    if (state->checksum != _recorded_checksum) {
        // only the first mismatch is reported, every later frame follows from it.
        _desynced = true;
        _session_events.AddReplayDesyncEvent(state->frame, state->checksum, _recorded_checksum);
    }
}
