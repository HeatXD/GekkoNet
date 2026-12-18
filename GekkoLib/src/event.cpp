#include "event.h"

#include <cstdlib>
#include <cstring>

#include "log.h"

void Gekko::GameEventBuffer::Init(u32 input_size)
{
    _input_size = input_size;
    _index_advance = 0;
    _index_others = 0;
}

void Gekko::GameEventBuffer::Reset()
{
    _index_advance = 0;
    _index_others = 0;

    // clear the inputs
    for (auto& ev : _buffer_advance){
        if (ev->type == GekkoEmptyGameEvent) {
            break;
        }
        // reuse the input buffer rather than destroying it.
        // set event to empty to be used again.
        ev->type = GekkoEmptyGameEvent;
    }

    for (auto& ev : _buffer_others) {
        if (ev->type == GekkoEmptyGameEvent) {
            break;
        }
        // set event to empty to be used again.
        ev->type = GekkoEmptyGameEvent;
    }
}

GekkoGameEvent* Gekko::GameEventBuffer::GetEvent(bool advance)
{
    auto& buff = advance ? _buffer_advance : _buffer_others;
    u16& idx = advance ? _index_advance : _index_others;

    idx++;

    if (buff.size() < idx) {
        buff.push_back(std::make_unique<GekkoGameEvent>());

        if (advance) {
            buff.back()->data.adv.input_len = _input_size;
            // add more input space when needed
            if (_input_memory_buffer.size() < idx) {
                _input_memory_buffer.push_back(std::make_unique<u8[]>(_input_size));
            }
            buff.back()->data.adv.inputs = _input_memory_buffer.back().get();
        }
    }

    GEKKO_ASSERT(idx != 0);

    return buff[idx - 1].get();
}

Gekko::SessionEventBuffer::SessionEventBuffer()
{
    _index = 0;
}

GekkoSessionEvent* Gekko::SessionEventBuffer::GetEvent()
{
    _index++;

    if(_buffer.size() < _index) {
        _buffer.push_back(std::make_unique<GekkoSessionEvent>());
    }

    GEKKO_ASSERT(_index != 0);

    return _buffer[_index - 1].get();
}

void Gekko::SessionEventBuffer::Reset()
{
    _index = 0;

    for (auto& ev : _buffer) {
        if (ev->type == GekkoEmptySessionEvent) {
            break;
        }

        ev->type = GekkoEmptySessionEvent;
    }
}

void Gekko::SessionEventSystem::Reset()
{
    _event_buffer.Reset();
    _events.clear();
}

void Gekko::SessionEventSystem::AddEvent(GekkoSessionEvent* ev)
{
    _events.push_back(ev);
}

std::vector<GekkoSessionEvent*>& Gekko::SessionEventSystem::GetRecentEvents()
{
    return _events;
}

void Gekko::SessionEventSystem::AddPlayerSyncingEvent(Handle handle, u8 sync, u8 max)
{
    auto ev = _event_buffer.GetEvent();
    ev->type = GekkoPlayerSyncing;
    ev->data.syncing.handle = handle;
    ev->data.syncing.current = sync;
    ev->data.syncing.max = max;
    AddEvent(ev);
}

void Gekko::SessionEventSystem::AddPlayerConnectedEvent(Handle handle)
{
    auto ev = _event_buffer.GetEvent();
    ev->type = GekkoPlayerConnected;
    ev->data.connected.handle = handle;
    AddEvent(ev);
}

void Gekko::SessionEventSystem::AddPlayerDisconnectedEvent(Handle handle)
{
    auto ev = _event_buffer.GetEvent();
    ev->type = GekkoPlayerDisconnected;
    ev->data.disconnected.handle = handle;
    AddEvent(ev);
}

void Gekko::SessionEventSystem::AddSessionStartedEvent()
{
    auto ev = _event_buffer.GetEvent();
    ev->type = GekkoSessionStarted;
    AddEvent(ev);
}

void Gekko::SessionEventSystem::AddSpectatorPausedEvent()
{
    auto ev = _event_buffer.GetEvent();
    ev->type = GekkoSpectatorPaused;
    AddEvent(ev);
}

void Gekko::SessionEventSystem::AddSpectatorUnpausedEvent()
{
    auto ev = _event_buffer.GetEvent();
    ev->type = GekkoSpectatorUnpaused;
    AddEvent(ev);
}

void Gekko::SessionEventSystem::AddDesyncDetectedEvent(Frame frame, Handle remote, u32 check_local, u32 check_remote)
{
    auto ev = _event_buffer.GetEvent();
    ev->type = GekkoDesyncDetected;
    ev->data.desynced.frame = frame;
    ev->data.desynced.remote_handle = remote;
    ev->data.desynced.local_checksum = check_local;
    ev->data.desynced.remote_checksum = check_remote;
    AddEvent(ev);
}

void Gekko::SessionEventSystem::AddReplayFinishedEvent()
{
    auto ev = _event_buffer.GetEvent();
    ev->type = GekkoReplayFinished;
    AddEvent(ev);
}

void Gekko::SessionEventSystem::AddReplayDesyncEvent(Frame frame, u32 checksum, u32 recorded_checksum)
{
    auto ev = _event_buffer.GetEvent();
    ev->type = GekkoReplayDesync;
    ev->data.replay_desynced.frame = frame;
    ev->data.replay_desynced.checksum = checksum;
    ev->data.replay_desynced.recorded_checksum = recorded_checksum;
    AddEvent(ev);
}

void Gekko::GameEventSystem::Init(u32 input_size) {
    _event_buffer.Init(input_size);
    _event_buffer.Reset();
    _current_events.clear();
}

bool Gekko::GameEventSystem::AddAdvanceEvent(SyncSystem& sync, bool rolling_back, bool running_ahead)
{
    Frame frame = GameInput::NULL_FRAME;
    std::unique_ptr<u8[]> inputs;
    if (!sync.GetCurrentInputs(inputs, frame)) {
        return false;
    }

    _current_events.push_back(_event_buffer.GetEvent(true));

    auto event = _current_events.back();

    event->type = GekkoAdvanceEvent;
    event->data.adv.frame = frame;
    event->data.adv.rolling_back = rolling_back;
    event->data.adv.running_ahead = running_ahead;

    if (event->data.adv.inputs) {
        std::memcpy(event->data.adv.inputs, inputs.get(), event->data.adv.input_len);
    }

    return true;
}

void Gekko::GameEventSystem::AddAdvanceEvent(Frame frame, const u8* inputs, bool rolling_back)
{
    _current_events.push_back(_event_buffer.GetEvent(true));

    auto event = _current_events.back();

    event->type = GekkoAdvanceEvent;
    event->data.adv.frame = frame;
    event->data.adv.rolling_back = rolling_back;
    event->data.adv.running_ahead = false;

    std::memcpy(event->data.adv.inputs, inputs, event->data.adv.input_len);
}

void Gekko::GameEventSystem::AddSaveEvent(SyncSystem& sync, StateStorage& storage, Frame* last_saved_frame)
{
    const Frame frame_to_save = sync.GetCurrentFrame();

    AddStateSaveEvent(frame_to_save, storage.GetState(frame_to_save));

    if (last_saved_frame) {
        *last_saved_frame = frame_to_save;
    }
}

void Gekko::GameEventSystem::AddLoadEvent(SyncSystem& sync, StateStorage& storage)
{
    const Frame frame_to_load = sync.GetCurrentFrame();

    auto state = storage.GetState(frame_to_load);

    AddStateLoadEvent(frame_to_load, state->state.get(), state->state_len);
}

void Gekko::GameEventSystem::AddStateSaveEvent(Frame frame, StateEntry* state, bool portable)
{
    state->frame = frame;

    _current_events.push_back(_event_buffer.GetEvent(false));

    auto event = _current_events.back();
    event->type = GekkoSaveEvent;

    event->data.save.frame = frame;
    event->data.save.portable = portable;
    event->data.save.state = state->state.get();
    event->data.save.checksum = &state->checksum;
    event->data.save.state_len = &state->state_len;
}

void Gekko::GameEventSystem::AddStateSaveEvent(Frame frame, u8* state, u32* state_len, u32* checksum)
{
    _current_events.push_back(_event_buffer.GetEvent(false));

    auto event = _current_events.back();
    event->type = GekkoSaveEvent;

    event->data.save.frame = frame;
    event->data.save.portable = false;
    event->data.save.state = state;
    event->data.save.checksum = checksum;
    event->data.save.state_len = state_len;
}

void Gekko::GameEventSystem::AddStateLoadEvent(Frame frame, u8* state, u32 state_len)
{
    _current_events.push_back(_event_buffer.GetEvent(false));

    auto event = _current_events.back();
    event->type = GekkoLoadEvent;

    event->data.load.frame = frame;
    event->data.load.state = state;
    event->data.load.state_len = state_len;
}

void Gekko::GameEventSystem::AddRunaheadSaveEvent(SyncSystem& sync, StateStorage& storage)
{
    AddStateSaveEvent(sync.GetCurrentFrame(), storage.GetRunaheadState());
}

void Gekko::GameEventSystem::AddRunaheadLoadEvent(StateStorage& storage)
{
    auto state = storage.GetRunaheadState();

    AddStateLoadEvent(state->frame, state->state.get(), state->state_len);
}

std::vector<GekkoGameEvent*>& Gekko::GameEventSystem::GetEvents()
{
    return _current_events;
}

void Gekko::GameEventSystem::Reset()
{
    _event_buffer.Reset();
}

void Gekko::GameEventSystem::Clear()
{
    _current_events.clear();
}

i32 Gekko::GameEventSystem::Count()
{
    return (i32)_current_events.size();
}

GekkoGameEvent** Gekko::GameEventSystem::Data()
{
    return _current_events.data();
}
