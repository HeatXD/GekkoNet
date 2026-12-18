#include "session/replay_session.h"

#include "log.h"

#include <algorithm>
#include <cstring>

Gekko::ReplaySession::ReplaySession()
{
    _started = false;
    _finished = false;
    _desynced = false;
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

        _playback.Compact();

        Play();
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

    try {
        _sync.Init(_config.num_players, _config.input_size);

        _game_events.Init(_config.input_size * _config.num_players);

        _inputs = std::make_unique<u8[]>(_config.input_size * _config.num_players);

        _playback.Init(_config.state_size, _config.input_size * _config.num_players);

        _checksums.Init(_config.state_size);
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

bool Gekko::ReplaySession::EnableRewind(u32 max_frames, u32 interval)
{
    _playback.EnableRewind(max_frames, interval);
    return true;
}

bool Gekko::ReplaySession::SetPlaybackSpeed(f32 speed)
{
    _playback.SetSpeed(speed);
    return true;
}

bool Gekko::ReplaySession::Seek(Frame frame)
{
    _playback.Seek(frame);
    return true;
}

bool Gekko::ReplaySession::PlaybackPosition(Frame& frame, Frame& first, Frame& last)
{
    frame = _sync.GetCurrentFrame() - 1;
    first = _playback.FirstFrame(frame);
    last = std::max(frame, _replay.LastReplayFrame());
    return true;
}

void Gekko::ReplaySession::Play()
{
    Frame shown = 0, first = 0, last = 0;
    PlaybackPosition(shown, first, last);

    bool seeking = false, blocked = false;
    const Frame target = _playback.Step(shown, first, last, seeking, blocked);

    if (target < shown) {
        _playback.AddRewindEvents(target, _game_events, [this](Frame played) { return _replay.ReplayInput(played); });
        _sync.SetCurrentFrame(target + 1);
    }

    for (Frame frame = shown + 1; frame <= target; frame++) {
        PlayFrame(frame, target, seeking);
    }

    if (target < last) {
        _finished = false;
    }
    else if (blocked && !_finished) {
        _finished = true;
        _session_events.AddReplayFinishedEvent();
    }
}

void Gekko::ReplaySession::PlayFrame(Frame frame, Frame target, bool seeking)
{
    if (_playback.HasPlayed(frame)) {
        _game_events.AddAdvanceEvent(frame, _replay.ReplayInput(frame), seeking);
        _sync.IncrementFrame();
        return;
    }

    if (_playback.NeedsState()) {
        _playback.Start(frame - 1, _game_events);
    }

    if (!AddNextReplayInputs() || !_game_events.AddAdvanceEvent(_sync, seeking)) {
        return;
    }

    AddFrameSave(frame, target);
    _sync.IncrementFrame();
}

void Gekko::ReplaySession::AddFrameSave(Frame frame, Frame target)
{
    const u32* kept = _playback.PlayNewFrame(frame, target, _game_events);

    u32 expected = 0;
    if (!_desynced && _replay.RecordedChecksum(frame, expected)) {
        _checksums.Add(frame, expected, kept, _game_events);
    }
}

void Gekko::ReplaySession::VerifyChecksum()
{
    _checksums.Take([this](Frame frame, u32 checksum, u32 expected) {
        // only the first mismatch is reported, every later frame follows from it.
        if (!_desynced && checksum != expected) {
            _desynced = true;
            _session_events.AddReplayDesyncEvent(frame, checksum, expected);
        }
    });
}
