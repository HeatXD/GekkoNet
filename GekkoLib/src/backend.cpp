#include "backend.h"

#include "log.h"

#include <climits>
#include <cstring>
#include <random>

#include "zpp/zpp_bits.h"

Gekko::MessageSystem::MessageSystem()
{
    _num_players = 0;
	_input_size = 0;
    _state_size = 0;
    _accept_spectator_state = false;
    _last_sent_network_check = 0;
    _disconnect_timeout = NetStats::DISCONNECT_TIMEOUT;

    std::random_device device;
    do {
        _session_magic = (u32)device();
    } while (_session_magic == 0);

    session_events = SessionEventSystem();
}

void Gekko::MessageSystem::Init(
    u8 num_players,
    u32 input_size,
    u32 state_size,
    bool accept_spectator_state)
{
    _num_players = num_players;
	_input_size = input_size;
    _state_size = state_size;
    _accept_spectator_state = accept_spectator_state;

    _net_player_queue.resize(num_players);

}


bool Gekko::InputCache::IsValid(Frame current_ack, Frame current_last_input) const
{
    return !packets.empty()
        && last_acked_frame == current_ack
        && last_input_frame == current_last_input;
}

void Gekko::MessageSystem::NetInputQueue::TrimToAck(Frame min_ack, u32 max_size)
{
    if (inputs.empty()) return;

    // compute target size from ack
    u32 target = (u32)inputs.size();
    if (min_ack != INT_MAX) {
        Frame oldest = last_added_input - (Frame)inputs.size() + 1;
        Frame acked = std::max((Frame)0, min_ack - oldest + 1);
        target = (u32)inputs.size() - std::min((u32)acked, (u32)inputs.size());
    }

    // apply safety cap
    target = std::min(target, max_size);

    while (inputs.size() > target) {
        inputs.pop_front();
    }
}

void Gekko::MessageSystem::AddInput(Frame input_frame, Handle player, u8 input[], bool remote)
{
    auto& input_q = _net_player_queue[player];
	if (input_q.last_added_input + 1 == input_frame) {
        input_q.last_added_input++;
        input_q.inputs.push_back(std::make_unique<u8[]>(_input_size));
        std::memcpy(input_q.inputs.back().get(), input, _input_size);
	}

    // discard acked inputs (local) or just cap the queue (remote)
    Frame min_ack = remote ? (Frame)INT_MAX : GetMinLastAckedFrame(false);
    input_q.TrimToAck(min_ack, _accept_spectator_state ? MAX_SPECTATOR_INPUT_QUEUE_SIZE : MAX_INPUT_QUEUE_SIZE);
}

void Gekko::MessageSystem::AddSpectatorInput(Frame input_frame, u8 input[])
{
    auto& input_q = _net_spectator_queue;
	if (input_q.last_added_input + 1 == input_frame) {
        input_q.last_added_input++;
        const size_t num_players = locals.size() + remotes.size();
        input_q.inputs.push_back(std::make_unique<u8[]>(_input_size * num_players));
        std::memcpy(input_q.inputs.back().get(), input, _input_size * num_players);
	}

    // discard acked inputs and cap the queue
    input_q.TrimToAck(GetMinLastAckedFrame(true), MAX_SPECTATOR_INPUT_QUEUE_SIZE);
}

void Gekko::MessageSystem::SendPendingOutput(GekkoNetAdapter* host)
{
	// A late spectator must load its confirmed state before receiving inputs.
    SendPendingSpectatorStates(host);

	// send per-peer input packets to remotes
	if (!remotes.empty() && !locals.empty()) {
		for (auto& peer : remotes) {
			SendInputsToPeer(peer.get(), host, false);
		}
	}
	// check for disconnects (runs even in spectator sessions with no locals)
	if (!remotes.empty()) {
		HandleTooFarBehindActors(false);
	}

	// send per-peer input packets to spectators
	if (!spectators.empty() && !locals.empty()) {
		for (auto& peer : spectators) {
			SendInputsToPeer(peer.get(), host, true);
		}
	}
	// check for disconnects
	if (!spectators.empty()) {
		HandleTooFarBehindActors(true);
	}

	// notify peers about fresh disconnects
	SendPendingDisconnects();

	// exchange input claims for disconnected players
	SendPendingClaims();

	// drain remaining messages (acks, sync, health, etc.)
	while (!_pending_output.empty()) {
		auto& pkt = _pending_output.front();
        if ((pkt->pkt.header.type == SessionHealth || pkt->pkt.header.type == NetworkHealth) && pkt->addr.GetSize() == 0) {
            // send to remotes
            SendDataToAll(pkt.get(), host);
            // send to spectators
            SendDataToAll(pkt.get(), host, true);
        }
		else {
			SendDataTo(pkt.get(), host);
		}
		_pending_output.pop();
	}
}

void Gekko::MessageSystem::HandleData(GekkoNetAdapter* host, GekkoNetResult** data, u32 length)
{
    for (u32 i = 0; i < length; i++) {
        auto res = data[i];
        auto addr = NetAddress(res->addr.data, res->addr.size);

        _bin_buffer.clear();
        _bin_buffer.insert(_bin_buffer.begin(), (u8*)res->data, (u8*)res->data + res->data_len);

        NetPacket pkt;
        // Cap how much the archive will allocate from a length prefix. Untrusted
        // datagrams can claim a huge size before the bytes are shown to be there,
        // so without this a single packet can force a multi-gigabyte allocation.
        // The default adapter receives into a 64 KiB buffer, so valid packets fit.
        zpp::bits::in in(_bin_buffer, zpp::bits::alloc_limit<65536>{});

        if (failure(in(pkt.header, pkt.body))) {
            Log(GekkoLogWarning, "failed to deserialize packet");
        }
        else {
            ParsePacket(addr, pkt, res->data_len);
        }

        // cleanup :)
        host->free_data(res->addr.data);
        host->free_data(res->data);
        host->free_data(res);
    }
}

void Gekko::MessageSystem::SendSyncRequest(NetAddress* addr)
{
    if (!addr) {
        return;
    }

    _pending_output.push(std::make_unique<NetData>());
	auto& message = _pending_output.back();

	message->addr.Copy(addr);

	message->pkt.header.type = SyncRequest;
	message->pkt.header.magic = 0;

    SyncMsg body = {};
    body.rng_data = _session_magic;

    message->pkt.body = body;
}

void Gekko::MessageSystem::SendSyncResponse(NetAddress* addr, u32 magic)
{
    if (!addr || magic == 0) {
        return;
    }

    _pending_output.push(std::make_unique<NetData>());
    auto& message = _pending_output.back();

	message->addr.Copy(addr);
	message->pkt.header.type = SyncResponse;
	message->pkt.header.magic = magic;

    SyncMsg body = {};
    body.rng_data = _session_magic;

    message->pkt.body = body;
}

void Gekko::MessageSystem::SendDisconnect(NetAddress* addr, u32 magic)
{
    if (!addr || magic == 0) {
        return;
    }

    _pending_output.push(std::make_unique<NetData>());
    auto& message = _pending_output.back();

    message->addr.Copy(addr);
    message->pkt.header.type = Disconnect;
    message->pkt.header.magic = magic;

    DisconnectMsg body = {};
    body.dropped = HasActiveRemote();

    message->pkt.body = body;
}

void Gekko::MessageSystem::SendPendingDisconnects()
{
    const u64 now = TimeSinceEpoch();

    std::vector<std::unique_ptr<Player>>* current = &remotes;
    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &spectators;
        }

        for (auto& actor : *current) {
            if (actor->disconnect_msgs_left == 0 || actor->GetStatus() != Disconnected) {
                continue;
            }

            // without an address or a finished handshake the message cant be delivered.
            if (actor->address.GetSize() == 0 || actor->session_magic == 0) {
                actor->disconnect_msgs_left = 0;
                continue;
            }

            // dont want to spam the network with disconnect packets
            if (actor->last_disconnect_msg_time + NetStats::DISCONNECT_MSG_DELAY > now) {
                continue;
            }

            SendDisconnect(&actor->address, actor->session_magic);
            actor->last_disconnect_msg_time = now;
            actor->disconnect_msgs_left--;
        }
    }

    for (auto iter = _pending_disconnects.begin(); iter != _pending_disconnects.end(); ) {
        auto& pending = *iter;

        if (pending->messages_left == 0 || pending->address.GetSize() == 0 ||
            pending->session_magic == 0) {
            iter = _pending_disconnects.erase(iter);
            continue;
        }

        if (pending->last_message_time + NetStats::DISCONNECT_MSG_DELAY > now) {
            ++iter;
            continue;
        }

        SendDisconnect(&pending->address, pending->session_magic);
        pending->last_message_time = now;
        pending->messages_left--;

        if (pending->messages_left == 0) {
            iter = _pending_disconnects.erase(iter);
        }
        else {
            ++iter;
        }
    }
}

void Gekko::MessageSystem::SendInputAck(Handle player, Frame frame, i8 local_advantage)
{
	auto plyr = GetPlayerByHandle(player);

    if (!plyr) {
        return;
    }

    _pending_output.push(std::make_unique<NetData>());
    auto& message = _pending_output.back();

	message->addr.Copy(&plyr->address);
	message->pkt.header.magic = plyr->session_magic;
	message->pkt.header.type = InputAck;

    InputAckMsg body = {};
	body.ack_frame = frame;
	body.frame_advantage = local_advantage;

    message->pkt.body = body;
}

std::vector<Handle> Gekko::MessageSystem::GetRemoteHandlesForAddress(NetAddress* addr)
{
	auto result = std::vector<Handle>();
	for (auto& player: remotes) {
		if (player->address.Equals(*addr)) {
			result.push_back(player->handle);
		}
	}
	return result;
}

Gekko::Player* Gekko::MessageSystem::GetPlayerByHandle(Handle handle) 
{
    std::vector<std::unique_ptr<Player>>* current = &locals;
    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &remotes;
        }

        for (auto& player : *current) {
            if (player->handle == handle) {
                return player.get();
            }
        }
    }

	return nullptr;
}

Frame Gekko::MessageSystem::GetMinLastAckedFrame(bool spectator) 
{
	Frame min = INT_MAX;
	for (auto& player : spectator ? spectators : remotes) {
		if (player->GetStatus() == Connected) {
			min = std::min(player->stats.last_acked_frame, min);
		}
	}
	return min;
}

Frame Gekko::MessageSystem::GetLastAddedInput(bool spectator)
{
    if (spectator) return _net_spectator_queue.last_added_input;

    Frame result = INT_MAX;
    for (auto& local : locals) {
        result = std::min(_net_player_queue[local->handle].last_added_input, result);
    }

    return result;
}

bool Gekko::MessageSystem::CheckStatusActors()
{
	i32 result = 0;
	u64 now = TimeSinceEpoch();

    std::vector<std::unique_ptr<Player>>* current = &remotes;

    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &spectators;
        }
        for (auto& player : *current) {
            if (player->GetStatus() == Initiating) {
                if (player->stats.last_sent_sync_message + NetStats::SYNC_MSG_DELAY < now) {
                    if (player->sync_num == 0) {
                        SendSyncRequest(&player->address);
                        player->stats.last_sent_sync_message = now;
                    }
                    else if (player->sync_num < NUM_TO_SYNC) {
                        SendSyncResponse(&player->address, player->session_magic);
                        player->stats.last_sent_sync_message = now;
                    }
                    else {
                        player->SetStatus(Connected);
                        session_events.AddPlayerConnectedEvent(player->handle);
                        Log(GekkoLogInfo, "actor %d connected", player->handle);
                        result++;
                    }
                }
                result--;
            }
        }
    }

	return result == 0;
}

bool Gekko::MessageSystem::DisconnectActor(Handle handle)
{
    // disconnecting a local actor means leaving the session, so drop every peer.
    for (auto& local : locals) {
        if (local->handle == handle) {
            if (local->GetStatus() == Disconnected) {
                Log(GekkoLogWarning, "cannot disconnect actor %d, it already left the session", handle);
                return false;
            }

            local->SetStatus(Disconnected);

            std::vector<std::unique_ptr<Player>>* current = &remotes;
            for (u32 i = 0; i < 2; i++)
            {
                if (i == 1) {
                    current = &spectators;
                }

                for (auto& actor : *current) {
                    if (actor->GetStatus() != Disconnected) {
                        MarkActorDisconnected(actor.get(), "the local player left the session");
                    }
                    actor->disconnect_msgs_left = NUM_DISCONNECT_MSGS;
                }
            }
            return true;
        }
    }

    // find the requested remote actor or spectator.
    Player* target = nullptr;

    std::vector<std::unique_ptr<Player>>* current = &remotes;
    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &spectators;
        }

        for (auto& actor : *current) {
            if (actor->handle == handle) {
                target = actor.get();
                break;
            }
        }
    }

    if (!target || target->GetStatus() == Disconnected) {
        Log(GekkoLogWarning, "cannot disconnect actor %d, it is unknown or already disconnected", handle);
        return false;
    }

    // an address is a single connection, so drop every actor that shares it.
    current = &remotes;
    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &spectators;
        }

        for (auto& actor : *current) {
            const bool same_peer = actor.get() == target ||
                (target->address.GetSize() != 0 && actor->address.Equals(target->address));

            if (!same_peer) {
                continue;
            }

            if (actor->GetStatus() != Disconnected) {
                MarkActorDisconnected(actor.get(), "dropped by this session");
            }
            actor->disconnect_msgs_left = NUM_DISCONNECT_MSGS;
            actor->removed = true;
        }
    }

    return true;
}

void Gekko::MessageSystem::SendSessionHealth(Frame frame, u32 checksum)
{
    _pending_output.push(std::make_unique<NetData>());
    auto& message = _pending_output.back();

    // the address and magic is set later so dont worry about it now
    message->pkt.header.type = SessionHealth;

    SessionHealthMsg body = {};
    body.frame = frame;
    body.checksum = checksum;

    message->pkt.body = body;
}

void Gekko::MessageSystem::SendNetworkHealth()
{
    u64 now = TimeSinceEpoch();

    // dont want to spam the network with network health packets
    if (_last_sent_network_check + NetStats::NET_CHECK_DELAY > now) {
        return;
    }

    _pending_output.push(std::make_unique<NetData>());
    auto& message = _pending_output.back();

    // the address and magic is set later so dont worry about it now
    message->pkt.header.type = NetworkHealth;

    NetworkHealthMsg body = {};
    body.send_time = now;
    body.received = false;

    message->pkt.body = body;

    _last_sent_network_check = now;
}

Frame Gekko::MessageSystem::GetLastAddedInputFrom(Handle player)
{
    return _net_player_queue[player].last_added_input;
}

std::deque<std::unique_ptr<u8[]>>& Gekko::MessageSystem::GetNetPlayerQueue(Handle player)
{
    return _net_player_queue[player].inputs;
}

void Gekko::MessageSystem::ReclaimDisconnectedSpectators()
{
    for (auto iter = spectators.begin(); iter != spectators.end(); ) {
        auto& spectator = *iter;
        if (spectator->GetStatus() != Disconnected) {
            ++iter;
            continue;
        }

        if (spectator->disconnect_msgs_left > 0 && spectator->address.GetSize() > 0 &&
            spectator->session_magic != 0) {
            auto pending = std::make_unique<PendingDisconnect>();
            pending->address.Copy(&spectator->address);
            pending->session_magic = spectator->session_magic;
            pending->messages_left = spectator->disconnect_msgs_left;
            pending->last_message_time = spectator->last_disconnect_msg_time;
            _pending_disconnects.push_back(std::move(pending));
        }

        iter = spectators.erase(iter);
    }
}

Frame Gekko::MessageSystem::GetOldestSpectatorInput()
{
    const auto& queue = _net_spectator_queue;
    return queue.last_added_input - (Frame)queue.inputs.size() + 1;
}

void Gekko::MessageSystem::SetSpectatorState(
    Handle spectator,
    Frame frame,
    const u8* state,
    u32 state_size)
{
    if (!state || state_size == 0 || state_size > _state_size) {
        return;
    }

    for (auto& player : spectators) {
        if (player->handle != spectator || player->GetStatus() == Disconnected) {
            continue;
        }

        player->spectator_state.assign(state, state + state_size);
        player->spectator_state_frame = frame;
        player->spectator_state_configured = true;
        player->spectator_state_acked = false;
        player->last_spectator_state_send_time = 0;
        player->stats.last_acked_frame = frame;
        player->input_cache.packets.clear();
        return;
    }
}

bool Gekko::MessageSystem::TakeSpectatorState(Frame& frame, std::vector<u8>& state)
{
    if (!_incoming_spectator_state.ready) {
        return false;
    }

    frame = _incoming_spectator_state.frame;
    state = _incoming_spectator_state.state;
    _incoming_spectator_state.ready = false;
    _incoming_spectator_state.taken = true;
    return true;
}

void Gekko::MessageSystem::SetDisconnectTimeout(u32 timeout)
{
    _disconnect_timeout = timeout;
}

Frame Gekko::MessageSystem::GetDisconnectHoldFrame()
{
    // dont treat the frames just past a disconnect as confirmed right away,
    // a peer may still claim to hold more inputs for the disconnected player.
    Frame frame = INT32_MAX;
    const u64 now = TimeSinceEpoch();

    for (auto& actor : remotes) {
        if (actor->GetStatus() != Disconnected || actor->handle >= _num_players) {
            continue;
        }

        // the hold ends once every peer agreed to our claim or had enough time to.
        if (now - actor->last_claim_raise_time >= NetStats::DISCONNECT_CLAIM_HOLD) {
            continue;
        }

        bool settled = true;
        for (auto& peer : remotes) {
            if (peer->GetStatus() != Connected) {
                continue;
            }
            auto iter = peer->peer_claims.find(actor->handle);
            if (iter == peer->peer_claims.end() || iter->second != actor->disconnect_frame) {
                settled = false;
                break;
            }
        }

        if (!settled) {
            frame = std::min(actor->disconnect_frame, frame);
        }
    }

    return frame;
}

void Gekko::MessageSystem::MarkActorDisconnected(Player* actor, const char* reason)
{
    Log(GekkoLogInfo, "actor %d disconnected, %s", actor->handle, reason);

    session_events.AddPlayerDisconnectedEvent(actor->handle);
    actor->SetStatus(Disconnected);
    actor->sync_num = 0;

    // spectators dont own an input queue so theres no frame to agree on.
    if (actor->handle < _num_players) {
        actor->disconnect_frame = _net_player_queue[actor->handle].last_added_input;
        actor->last_claim_raise_time = TimeSinceEpoch();
    }
}

void Gekko::MessageSystem::SendPendingClaims()
{
    const u64 now = TimeSinceEpoch();

    for (auto& actor : remotes) {
        if (actor->GetStatus() != Disconnected || actor->handle >= _num_players) {
            continue;
        }

        // stop claiming once the exchange had plenty of time to settle.
        if (now - actor->last_claim_raise_time > NetStats::DISCONNECT_TIMEOUT) {
            continue;
        }

        // dont want to spam the network with claim packets
        if (actor->last_claim_sent_time + NetStats::DISCONNECT_MSG_DELAY > now) {
            continue;
        }

        // find the peers which have not heard or agreed to our current claim yet.
        std::vector<Player*> pending;
        for (auto& peer : remotes) {
            if (peer->GetStatus() != Connected ||
                peer->address.GetSize() == 0 || peer->session_magic == 0) {
                continue;
            }

            auto claimed = peer->peer_claims.find(actor->handle);
            auto sent = peer->peer_claims_sent.find(actor->handle);

            const bool agreed = claimed != peer->peer_claims.end() &&
                claimed->second == actor->disconnect_frame;
            const bool told = sent != peer->peer_claims_sent.end() &&
                sent->second == actor->disconnect_frame;

            if (!agreed || !told) {
                pending.push_back(peer.get());
            }
        }

        if (pending.empty()) {
            continue;
        }

        // build the claim carrying the inputs we hold so any peer can catch up.
        auto& input_q = _net_player_queue[actor->handle];

        DisconnectClaimMsg body = {};
        body.player = actor->handle;
        body.last_frame = input_q.last_added_input;
        body.start_frame = body.last_frame - (Frame)input_q.inputs.size() + 1;

        for (auto& input : input_q.inputs) {
            body.inputs.insert(body.inputs.end(), input.get(), input.get() + _input_size);
        }

        for (auto peer : pending) {
            _pending_output.push(std::make_unique<NetData>());
            auto& message = _pending_output.back();

            message->addr.Copy(&peer->address);
            message->pkt.header.type = DisconnectClaim;
            message->pkt.header.magic = peer->session_magic;
            message->pkt.body = body;

            peer->peer_claims_sent[actor->handle] = body.last_frame;
        }

        actor->last_claim_sent_time = now;
    }
}

void Gekko::MessageSystem::DropRemotes(const char* reason)
{
    for (auto& peer : remotes) {
        if (peer->GetStatus() != Disconnected) {
            MarkActorDisconnected(peer.get(), reason);
        }
    }
}

bool Gekko::MessageSystem::HasActiveRemote()
{
    for (auto& peer : remotes) {
        if (peer->GetStatus() != Disconnected) {
            return true;
        }
    }
    return false;
}

Gekko::MessageSystem::Silence Gekko::MessageSystem::CheckRemoteSilence(u64 now)
{
    const u64 silence = _disconnect_timeout - _disconnect_timeout / 4;
    bool any_timed_out = false;
    bool all_timed_out = true;
    for (auto& peer : remotes) {
        if (peer->GetStatus() != Connected) {
            continue;
        }
        const u64 last = peer->stats.last_received_message;
        if (last == 0 || now - last <= silence) {
            return Silence::None;
        }
        const bool timed_out = now - last > _disconnect_timeout;
        any_timed_out |= timed_out;
        all_timed_out &= timed_out;
    }

    if (!any_timed_out) {
        return Silence::None;
    }
    return all_timed_out ? Silence::Complete : Silence::Partial;
}

void Gekko::MessageSystem::HandleTooFarBehindActors(bool spectator)
{
    // a timeout of 0 means the user handles disconnecting themselves.
    if (_disconnect_timeout == 0) {
        return;
    }

    const u64 now = TimeSinceEpoch();

    const Silence silence = spectator ? Silence::None : CheckRemoteSilence(now);
    if (silence == Silence::Partial) {
        return;
    }

    if (silence == Silence::Complete) {
        for (auto& peer : remotes) {
            if (peer->GetStatus() == Connected) {
                peer->disconnect_msgs_left = NUM_DISCONNECT_MSGS;
            }
        }
        DropRemotes("every remote went silent");
        return;
    }

	for (auto& actor : spectator ? spectators : remotes) {
		if (actor->GetStatus() == Connected) {
            // give the actor a chance to save itself.
            if (actor->stats.last_received_message == 0) {
                actor->stats.last_received_message = now;
                continue;
            }
            // check whether messages are being sent if not disconnect.
            const u64 msg_diff = now - actor->stats.last_received_message;
			if (msg_diff > _disconnect_timeout) {
                MarkActorDisconnected(actor.get(), "timed out");
                // let the actor know it has been dropped in case its still able to receive.
                actor->disconnect_msgs_left = NUM_DISCONNECT_MSGS;
			}
		}
	}
}

u64 Gekko::MessageSystem::TimeSinceEpoch()
{
	using namespace std::chrono;
	return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void Gekko::MessageSystem::SendDataToAll(NetData* pkt, GekkoNetAdapter* host, bool spectators_only)
{
    auto& actors = spectators_only ? spectators : remotes;

    std::vector<u8> body_buffer;
    zpp::bits::out body_out(body_buffer);

    if (failure(body_out(pkt->pkt.body))) {
        Log(GekkoLogError, "failed to serialize packet body");
        return;
    }

    for (auto& actor : actors) {
        _bin_buffer.clear();
        if (actor->address.GetSize() != 0 && actor->GetStatus() != Disconnected) {

            pkt->addr.Copy(&actor->address);
            pkt->pkt.header.magic = actor->session_magic;

            zpp::bits::out out(_bin_buffer);
            if (failure(out(pkt->pkt.header))) {
                Log(GekkoLogError, "failed to serialize packet header");
                continue;
            }

            _bin_buffer.insert(
                _bin_buffer.end(),
                body_buffer.begin(),
                body_buffer.end()
            );

            auto addr = GekkoNetAddress();
            addr.data = actor->address.GetAddress();
            addr.size = actor->address.GetSize();

            host->send_data(&addr, (char*)_bin_buffer.data(), (int)_bin_buffer.size());
            actor->stats.bytes_sent_accum += (u32)_bin_buffer.size();
        }
    }
}

void Gekko::MessageSystem::SendDataTo(NetData* pkt, GekkoNetAdapter* host)
{
    _bin_buffer.clear();

    zpp::bits::out out(_bin_buffer);
    if (failure(out(pkt->pkt.header, pkt->pkt.body))) {
        Log(GekkoLogError, "failed to serialize packet");
        return;
    }

    auto addr = GekkoNetAddress();
    addr.data = pkt->addr.GetAddress();
    addr.size = pkt->addr.GetSize();

    host->send_data(&addr, (char*)_bin_buffer.data(), (int)_bin_buffer.size());

    u32 sent_size = (u32)_bin_buffer.size();
    std::vector<std::unique_ptr<Player>>* current = &remotes;
    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &spectators;
        }

        for (auto& actor : *current) {
            if (actor->address.Equals(pkt->addr)) {
                actor->stats.bytes_sent_accum += sent_size;
            }
        }
    }
}

void Gekko::MessageSystem::ParsePacket(NetAddress& addr, NetPacket& pkt, u32 packet_size)
{
    u64 now = TimeSinceEpoch();
    // update receive timers.
    std::vector<std::unique_ptr<Player>>* current = &remotes;
    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &spectators;
        }

        for (auto& player : *current) {
            if (player->address.Equals(addr)) {
                if (player->GetStatus() == Disconnected) {
                    auto body = std::get_if<SyncMsg>(&pkt.body);
                    if (i != 0 || !body || pkt.header.type != SyncRequest) {
                        return;
                    }
                    if (!_accept_spectator_state || player->removed) {
                        SendDisconnect(&addr, body->rng_data);
                        return;
                    }
                    player->SetStatus(Initiating);
                    player->sync_num = 0;
                    player->disconnect_msgs_left = 0;
                }
                player->stats.last_received_message = now;
                player->stats.bytes_received_accum += packet_size;
            }
        }
    }

    // handle packet.
    if (pkt.header.magic != _session_magic) {
        if (pkt.header.type == SyncRequest) {
            OnSyncRequest(addr, pkt);
        }
        else {
            Log(GekkoLogInfo, "dropped packet from an unknown session");
        }
    }
    else {
        switch (pkt.header.type)
        {
        case SyncResponse:
            OnSyncResponse(addr, pkt);
            return;
        case Inputs:
        case SpectatorInputs:
            OnInputs(addr, pkt);
            return;
        case InputAck:
            OnInputAck(addr, pkt);
            return;
        case SessionHealth:
            OnSessionHealth(addr, pkt);
            return;
        case NetworkHealth:
            OnNetworkHealth(addr, pkt);
            return;
        case SpectatorState:
            OnSpectatorState(addr, pkt);
            return;
        case SpectatorStateAck:
            OnSpectatorStateAck(addr, pkt);
            return;
        case Disconnect:
            OnDisconnect(addr, pkt);
            return;
        case DisconnectClaim:
            OnDisconnectClaim(addr, pkt);
            return;
        default:
            Log(GekkoLogWarning, "dropped packet with unknown type %u", (u32)pkt.header.type);
            return;
        }
    }
}

void Gekko::MessageSystem::OnSyncRequest(NetAddress& addr, NetPacket& pkt)
{
    i32 should_send = 0;
    u64 now = TimeSinceEpoch();
    auto body = std::get_if<SyncMsg>(&pkt.body);

    if (!body) {
        return;
    }

    // handle requests and set the peer its session magic for both remotes and spectators
    std::vector<std::unique_ptr<Player>>* current = &remotes;
    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &spectators;
        }

        for (auto& player : *current) {
            if (player->address.Equals(addr)) {
                player->session_magic = body->rng_data;
                if (player->sync_num == 0) {
                    player->stats.last_sent_sync_message = now;
                    should_send++;
                }
            }
        }
    }

    if (should_send > 0) {
	    // send a packet containing the local session magic
	    SendSyncResponse(&addr, body->rng_data);
    }
}

void Gekko::MessageSystem::OnSyncResponse(NetAddress& addr, NetPacket& pkt)
{
    i32 should_send = 0;
    u64 now = TimeSinceEpoch();
    auto body = std::get_if<SyncMsg>(&pkt.body);

    if (!body) {
        return;
    }

    // handle sync responses for both remotes and spectators
    std::vector<std::unique_ptr<Player>>* current = &remotes;
    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &spectators;
        }

        for (auto& player : *current) {
            if (!player->address.Equals(addr)) {
                continue;
            }

            if (player->GetStatus() == Connected) {
                // connected but the remote is still asking ? maybe high packet loss? send a response again
                should_send++;
                continue;
            }

            player->session_magic = body->rng_data;
            if (player->sync_num < NUM_TO_SYNC) {
                player->sync_num++;
                should_send++;
                player->stats.last_sent_sync_message = now;
                session_events.AddPlayerSyncingEvent(
                    player->handle,
                    player->sync_num,
                    NUM_TO_SYNC
                );
                continue;
            }

            player->SetStatus(Connected);
            session_events.AddPlayerConnectedEvent(player->handle);
            Log(GekkoLogInfo, "actor %d connected", player->handle);
        }
    }

    if (should_send > 0) {
    	// send a packet containing the local session magic
    	SendSyncResponse(&addr, body->rng_data);
    }
}

void Gekko::MessageSystem::OnInputs(NetAddress& addr, NetPacket& pkt)
{
    auto body = std::get_if<InputMsg>(&pkt.body);

    if (!body) {
        return;
    }

    const bool is_spectator = (pkt.header.type == SpectatorInputs);

    // reverse RLE + delta if the sender compressed this packet
    if (body->compressed) {
        if (body->inputs.size() % 2 != 0) {
            Log(GekkoLogWarning, "dropped input packet with a mismatched size");
            return;
        }

        auto decompressed = Compression::RLEDecode(body->inputs.data(), (u32)body->inputs.size());
        const u32 stride = is_spectator ? _input_size * _num_players : _input_size;
        body->inputs = Compression::DeltaDecode(decompressed.data(), (u32)decompressed.size(), stride);
    }

    const Frame start_frame = body->start_frame;
    const u32 input_count = body->input_count;

    if (is_spectator) {
        if ((u64)input_count * _num_players * _input_size > body->inputs.size()) {
            Log(GekkoLogWarning, "dropped input packet with a mismatched size");
            return;
        }

        for (u32 frame_idx = 0; frame_idx < input_count; frame_idx++) {
            const Frame recv_frame = start_frame + frame_idx;
            const u32 frame_offset = frame_idx * _num_players * _input_size;

            for (u32 player = 0; player < _num_players; player++) {
                u8* input = &body->inputs[frame_offset + player * _input_size];
                AddInput(recv_frame, player, input, true);
            }
        }
    } else {
        auto handles = GetRemoteHandlesForAddress(&addr);
        const u32 player_count = (u32)handles.size();

        if ((u64)input_count * player_count * _input_size > body->inputs.size()) {
            Log(GekkoLogWarning, "dropped input packet with a mismatched size");
            return;
        }

        for (u32 i = 0; i < player_count; i++) {
            const u32 player_offset = i * input_count * _input_size;

            for (u32 frame_idx = 0; frame_idx < input_count; frame_idx++) {
                const Frame recv_frame = start_frame + frame_idx;
                u8* input = &body->inputs[player_offset + frame_idx * _input_size];
                AddInput(recv_frame, handles[i], input, true);
            }

            auto player = GetPlayerByHandle(handles[i]);
            if (player) {
                player->stats.last_received_frame = TimeSinceEpoch();
            }
        }
    }
}

void Gekko::MessageSystem::OnInputAck(NetAddress& addr, NetPacket& pkt)
{
    auto body = std::get_if<InputAckMsg>(&pkt.body);

    if (!body) {
        return;
    }

    const Frame ack_frame = body->ack_frame;
    const i8 remote_advantage = (i8)body->frame_advantage;

    for (auto& player : remotes) {
        if (player->address.Equals(addr) && player->stats.last_acked_frame < ack_frame) {
            player->stats.last_acked_frame = ack_frame;
            player->adv_history.SetRemoteAdvantage(remote_advantage);
        }
    }

    for (auto& player : spectators) {
        if (player->address.Equals(addr) && player->stats.last_acked_frame < ack_frame) {
            player->stats.last_acked_frame = ack_frame;
        }
    }
}

void Gekko::MessageSystem::OnSessionHealth(NetAddress& addr, NetPacket& pkt)
{
    auto body = std::get_if<SessionHealthMsg>(&pkt.body);

    if (!body) {
        return;
    }

    const Frame frame = body->frame;
    const u32 checksum = body->checksum;

    for (auto& player : remotes) {
        if (player->address.Equals(addr)) {
            player->SetChecksum(frame, checksum);

            for (auto iter = player->session_health.begin();
                iter != player->session_health.end(); ) {
                if (iter->first < (_net_player_queue[player->handle].last_added_input - 128)) {
                    iter = player->session_health.erase(iter);
                } else {
                    ++iter;
                }
            }
            break;
        }
    }
}

void Gekko::MessageSystem::OnNetworkHealth(NetAddress& addr, NetPacket& pkt)
{
    auto body = std::get_if<NetworkHealthMsg>(&pkt.body);

    if (!body) {
        return;
    }

    // ok if its not a returned packet then update it and send it back to its specifc peer.
    if (!body->received) {
        // find the sender in remotes or spectators
        Player* player = nullptr;
        auto handles = GetRemoteHandlesForAddress(&addr);
        if (!handles.empty()) {
            player = GetPlayerByHandle(handles.at(0));
        }

        // check spectators if not found in remotes
        if (!player) {
            for (auto& spec : spectators) {
                if (spec->address.Equals(addr)) {
                    player = spec.get();
                    break;
                }
            }
        }

        if (!player) {
            return;
        }

        _pending_output.push(std::make_unique<NetData>());
        auto& message = _pending_output.back();

        message->pkt.header.magic = player->session_magic;
        message->pkt.header.type = NetworkHealth;

        NetworkHealthMsg new_body = {};
        new_body.send_time = body->send_time;
        new_body.received = true;

        message->pkt.body = new_body;
        message->addr.Copy(&addr);
        return;
    }

    // else update network stats
    u16 rtt_ms = (u16)(TimeSinceEpoch() - body->send_time);
    std::vector<std::unique_ptr<Player>>* current = &remotes;

    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &spectators;
        }

        for (auto& actor : *current) {
            if (addr.Equals(actor->address)) {
                actor->stats.AddRTT(rtt_ms);
            }
        }
    }
}

void Gekko::MessageSystem::OnSpectatorState(NetAddress& addr, NetPacket& pkt)
{
    auto body = std::get_if<SpectatorStateMsg>(&pkt.body);

    if (!_accept_spectator_state || !body || _state_size == 0 || body->total_size == 0 ||
        body->total_size > _state_size || body->state.empty() ||
        body->offset % SPECTATOR_STATE_CHUNK_SIZE != 0 ||
        body->offset >= body->total_size ||
        body->state.size() > SPECTATOR_STATE_CHUNK_SIZE ||
        body->state.size() > body->total_size - body->offset) {
        return;
    }

    const u32 chunk_count =
        1 + (body->total_size - 1) / SPECTATOR_STATE_CHUNK_SIZE;
    const u32 chunk = body->offset / SPECTATOR_STATE_CHUNK_SIZE;
    const u32 expected_size = std::min(
        SPECTATOR_STATE_CHUNK_SIZE,
        body->total_size - body->offset
    );

    if (chunk >= chunk_count || body->state.size() != expected_size) {
        return;
    }

    auto& incoming = _incoming_spectator_state;
    if (incoming.active && body->frame < incoming.frame) {
        return;
    }

    if (incoming.active && body->frame == incoming.frame &&
        body->total_size != incoming.total_size) {
        return;
    }

    if (!incoming.active || body->frame > incoming.frame) {
        incoming.active = true;
        incoming.ready = false;
        incoming.taken = false;
        incoming.frame = body->frame;
        incoming.total_size = body->total_size;
        incoming.received_chunks = 0;
        incoming.state.resize(body->total_size);
        incoming.chunks.assign(chunk_count, false);
    }

    if (!incoming.chunks[chunk]) {
        std::memcpy(incoming.state.data() + body->offset, body->state.data(), body->state.size());
        incoming.chunks[chunk] = true;
        incoming.received_chunks++;
    }

    if (incoming.received_chunks != incoming.chunks.size()) {
        return;
    }

    if (!incoming.taken) {
        incoming.ready = true;

        // Inputs after the snapshot must be accepted as a new sequential stream.
        for (auto& queue : _net_player_queue) {
            queue.inputs.clear();
            queue.last_added_input = incoming.frame;
        }
    }

    _pending_output.push(std::make_unique<NetData>());
    auto& message = _pending_output.back();
    message->addr.Copy(&addr);
    message->pkt.header.type = SpectatorStateAck;
    message->pkt.header.magic = 0;
    for (auto& player : remotes) {
        if (player->address.Equals(addr)) {
            message->pkt.header.magic = player->session_magic;
            break;
        }
    }

    if (message->pkt.header.magic == 0) {
        _pending_output.pop();
        return;
    }

    SpectatorStateAckMsg ack = {};
    ack.frame = incoming.frame;
    message->pkt.body = ack;
}

void Gekko::MessageSystem::OnSpectatorStateAck(NetAddress& addr, NetPacket& pkt)
{
    auto body = std::get_if<SpectatorStateAckMsg>(&pkt.body);

    if (!body) {
        return;
    }

    for (auto& player : spectators) {
        if (!player->address.Equals(addr) || !player->spectator_state_configured ||
            player->spectator_state_frame != body->frame) {
            continue;
        }

        // The retained input window moved past this state while it was in
        // flight. Keep the peer gated so the game session sends a newer one.
        if (body->frame + 1 < GetOldestSpectatorInput()) {
            return;
        }

        player->spectator_state_acked = true;
        player->stats.last_acked_frame = body->frame;
        player->spectator_state.clear();
        player->input_cache.packets.clear();
        return;
    }
}

void Gekko::MessageSystem::OnDisconnect(NetAddress& addr, NetPacket& pkt)
{
    auto body = std::get_if<DisconnectMsg>(&pkt.body);

    if (!body) {
        return;
    }

    if (body->dropped && !GetRemoteHandlesForAddress(&addr).empty()) {
        DropRemotes("a peer dropped this session");
        return;
    }

    // the peer at this address left the session, so every actor it hosts is gone.
    std::vector<std::unique_ptr<Player>>* current = &remotes;
    for (u32 i = 0; i < 2; i++)
    {
        if (i == 1) {
            current = &spectators;
        }

        for (auto& player : *current) {
            if (player->address.Equals(addr) && player->GetStatus() != Disconnected) {
                MarkActorDisconnected(player.get(), "it left the session");
            }
        }
    }
}

void Gekko::MessageSystem::OnDisconnectClaim(NetAddress& addr, NetPacket& pkt)
{
    auto body = std::get_if<DisconnectClaimMsg>(&pkt.body);

    if (!body || body->player < 0 || body->player >= _num_players) {
        return;
    }

    // the carried inputs must cover the claimed frame range.
    const u64 expected = (u64)((i64)body->last_frame - body->start_frame + 1) * _input_size;
    if (body->last_frame < body->start_frame || body->inputs.size() < expected) {
        return;
    }

    auto plyr = GetPlayerByHandle(body->player);

    // claims about our own actors are handled by the disconnect message instead.
    if (!plyr || plyr->GetType() != GekkoRemotePlayer) {
        return;
    }

    if (plyr->GetStatus() != Disconnected) {
        MarkActorDisconnected(plyr, "a peer reported it gone");
    }

    // remember what the peer claimed so the exchange can settle.
    for (auto& peer : remotes) {
        if (peer->address.Equals(addr)) {
            peer->peer_claims[body->player] = body->last_frame;
        }
    }

    if (body->last_frame <= plyr->disconnect_frame) {
        return;
    }

    // a raise this late may touch frames the session already confirmed,
    // failing the session beats silently drifting apart from the other peers.
    if (TimeSinceEpoch() - plyr->last_claim_raise_time >= NetStats::DISCONNECT_CLAIM_HOLD) {
        DropRemotes("inputs the session agreed on are missing");
        return;
    }

    // the peer holds more inputs than we do, catch up using the carried inputs.
    const Frame next = _net_player_queue[body->player].last_added_input + 1;

    if (next < body->start_frame) {
        // the gap cant be bridged, the local session cant stay in agreement.
        DropRemotes("inputs the session agreed on are missing");
        return;
    }

    for (Frame frame = std::max(next, body->start_frame); frame <= body->last_frame; frame++) {
        u8* input = &body->inputs[(frame - body->start_frame) * _input_size];
        AddInput(frame, body->player, input, true);
    }

    plyr->disconnect_frame = _net_player_queue[body->player].last_added_input;
    plyr->last_claim_raise_time = TimeSinceEpoch();
    // announce the raised claim right away so the exchange settles quickly.
    plyr->last_claim_sent_time = 0;
}

void Gekko::MessageSystem::SendPendingSpectatorStates(GekkoNetAdapter* host)
{
    const u64 now = TimeSinceEpoch();

    for (auto& player : spectators) {
        if (player->GetStatus() != Connected || !player->requires_spectator_state ||
            !player->spectator_state_configured || player->spectator_state_acked ||
            player->spectator_state.empty()) {
            continue;
        }

        if (player->last_spectator_state_send_time + NetStats::INPUT_RETRY_INTERVAL > now) {
            continue;
        }

        const u32 total_size = (u32)player->spectator_state.size();
        for (u32 offset = 0; offset < total_size; offset += SPECTATOR_STATE_CHUNK_SIZE) {
            const u32 chunk_size = std::min(SPECTATOR_STATE_CHUNK_SIZE, total_size - offset);

            SpectatorStateMsg body = {};
            body.frame = player->spectator_state_frame;
            body.total_size = total_size;
            body.offset = offset;
            body.state.insert(
                body.state.end(),
                player->spectator_state.begin() + offset,
                player->spectator_state.begin() + offset + chunk_size
            );

            NetData data;
            data.addr.Copy(&player->address);
            data.pkt.header.type = SpectatorState;
            data.pkt.header.magic = player->session_magic;
            data.pkt.body = std::move(body);
            SendDataTo(&data, host);
        }

        player->last_spectator_state_send_time = now;
    }
}

void Gekko::MessageSystem::SendInputsToPeer(Player* peer, GekkoNetAdapter* host, bool spectator)
{
    if (peer->address.GetSize() == 0 || peer->GetStatus() == Disconnected) {
        return;
    }

    if (spectator && peer->requires_spectator_state && !peer->spectator_state_acked) {
        return;
    }

    const u32 MAX_INPUT_SIZE = 1024;
    const auto packet_type = spectator ? SpectatorInputs : Inputs;
    auto& queue = spectator ? _net_spectator_queue : _net_player_queue[locals[0]->handle];
    const u32 num_players = spectator ? _num_players : (u32)locals.size();
    const u32 inputs_per_packet = MAX_INPUT_SIZE / (_input_size * num_players);
    const u32 q_size = (u32)queue.inputs.size();

    if (q_size == 0) return;

    const Frame queue_oldest_frame = queue.last_added_input - (Frame)q_size + 1;
    const Frame last_input = spectator ? _net_spectator_queue.last_added_input : GetLastAddedInput(false);

    // peer is caught up, nothing to send
    if (peer->stats.last_acked_frame >= last_input) return;

    // check per-peer cache
    if (peer->input_cache.IsValid(peer->stats.last_acked_frame, last_input)) {
        // cache hit: nothing new to send, this is a pure re-send — rate limit it
        const u64 now = TimeSinceEpoch();
        if (peer->last_input_send_time + NetStats::INPUT_RETRY_INTERVAL > now) {
            return;
        }
        for (const auto& cached_msg : peer->input_cache.packets) {
            NetData data;
            data.addr.Copy(&peer->address);
            data.pkt.header.type = packet_type;
            data.pkt.header.magic = peer->session_magic;
            data.pkt.body = cached_msg;

            SendDataTo(&data, host);
        }
        peer->last_input_send_time = now;
        return;
    }

    // cache miss: rebuild packets for this peer
    const Frame peer_start_frame = std::max(peer->stats.last_acked_frame + 1, queue_oldest_frame);
    const u32 peer_start_idx = (u32)(peer_start_frame - queue_oldest_frame);
    const u32 peer_input_count = q_size - peer_start_idx;

    if (peer_input_count == 0) return;

    peer->input_cache.packets.clear();

    const u32 packet_count = (peer_input_count + inputs_per_packet - 1) / inputs_per_packet;

    for (u32 pc = 0; pc < packet_count; pc++) {
        const u32 input_start_idx = peer_start_idx + pc * inputs_per_packet;
        const u32 input_end_idx = std::min(peer_start_idx + peer_input_count, input_start_idx + inputs_per_packet);
        const u32 input_count = input_end_idx - input_start_idx;

        InputMsg msg;
        msg.start_frame = queue_oldest_frame + input_start_idx;

        if (spectator) {
            for (u32 i = input_start_idx; i < input_end_idx; i++) {
                const auto& p_input = queue.inputs.at(i);
                msg.inputs.insert(msg.inputs.end(),
                    p_input.get(),
                    p_input.get() + _input_size * num_players);
            }
        }
        else {
            for (u32 player = 0; player < num_players; player++) {
                const auto& player_queue = _net_player_queue[locals[player]->handle];
                for (u32 i = input_start_idx; i < input_end_idx; i++) {
                    const auto& p_input = player_queue.inputs.at(i);
                    msg.inputs.insert(msg.inputs.end(),
                        p_input.get(),
                        p_input.get() + _input_size);
                }
            }
        }

        // delta + RLE, keep only when it actually reduces size
        const u32 stride = spectator ? _input_size * num_players : _input_size;
        msg.compressed = false;
        auto delta = Compression::DeltaEncode(msg.inputs.data(), (u32)msg.inputs.size(), stride);
        auto compressed = Compression::RLEEncode(delta.data(), (u32)delta.size());
        if (compressed.size() < msg.inputs.size()) {
            msg.inputs = std::move(compressed);
            msg.compressed = true;
        }

        msg.total_size = (u16)msg.inputs.size();
        msg.input_count = input_count;

        // cache and send
        peer->input_cache.packets.push_back(msg);

        NetData data;
        data.addr.Copy(&peer->address);
        data.pkt.header.type = packet_type;
        data.pkt.header.magic = peer->session_magic;
        data.pkt.body = std::move(msg);

        SendDataTo(&data, host);
    }

    peer->last_input_send_time = TimeSinceEpoch();

    // update cache keys
    peer->input_cache.last_acked_frame = peer->stats.last_acked_frame;
    peer->input_cache.last_input_frame = last_input;
}

void Gekko::AdvantageHistory::Init()
{
	_local_frame_adv = 0;
    _remote_frame_adv = 0;
	std::memset(_local, 0, HISTORY_SIZE * sizeof(i8));
	std::memset(_remote, 0, HISTORY_SIZE * sizeof(i8));
}

void Gekko::AdvantageHistory::Update(Frame frame)
{
	const u32 update_frame = std::max(frame, 0);
	_local[update_frame % HISTORY_SIZE] = _local_frame_adv;
	_remote[update_frame % HISTORY_SIZE] = _remote_frame_adv;
}

f32 Gekko::AdvantageHistory::GetAverageAdvantage()
{
	f32 sum_local = 0.f;
	f32 sum_remote = 0.f;

	for (i32 i = 0; i < HISTORY_SIZE; i++) {
		sum_local += _local[i];
		sum_remote += _remote[i];
	}

	f32 avg_local = sum_local / HISTORY_SIZE;
	f32 avg_remote = sum_remote / HISTORY_SIZE;

	// return the frames ahead (halved: each peer corrects its share of the gap)
	return (avg_local - avg_remote) / 2.f;
}

void Gekko::AdvantageHistory::SetLocalAdvantage(i8 adv) {
	_local_frame_adv = adv;
}

void Gekko::AdvantageHistory::SetRemoteAdvantage(i8 adv) {
    _remote_frame_adv = adv;
}

