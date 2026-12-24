#include <SDL3/SDL.h>
#include <stdio.h>

#include "../GekkoGame/include/game.h"

#define GEKKONET_STATIC

#include <gekkonet.h>

#include <stdlib.h>
#include <string>
#include <cassert>
#include <vector>
#include <sstream>

static const float SPEEDS[] = { -4.f, -2.f, -1.f, -0.5f, 0.5f, 1.f, 2.f, 4.f };
static const int NUM_SPEEDS = sizeof(SPEEDS) / sizeof(SPEEDS[0]);
static const int NORMAL_SPEED = 5;

static void handle_frame_time(
    const uint64_t& frame_start,
    uint64_t& frame_time_ns,
    const uint64_t& frame_delay_ns,
    const uint64_t& perf_freq,
    const float frames_ahead) {
    uint64_t frame_end = SDL_GetPerformanceCounter();
    frame_time_ns = ((frame_end - frame_start) * 1000000000) / perf_freq;
    if (frame_delay_ns > frame_time_ns) {
        uint64_t delay_ns = frames_ahead > .5f ? frame_delay_ns * 1.016 : frame_delay_ns;
        delay_ns -= frame_time_ns;
        SDL_DelayNS(delay_ns);
    }
}

int main(int argc, char* argv[]) {
    using namespace GekkoGame;

    if (argc < 4) {
        printf("Usage:\n");
        printf("  Host:     %s -h <local_port> <initial_spectator_port> [<late_port> <delay_seconds> ...]\n", argv[0]);
        printf("  Spectate: %s -s <local_port> <host_port>\n", argv[0]);
        return 1;
    }

    std::string mode = argv[1];
    bool is_spectator = (mode == "-s");

    if (mode != "-h" && mode != "-s") {
        printf("Invalid mode. Use '-h' for host or '-s' for spectate\n");
        return 1;
    }

    if ((is_spectator && argc != 4) || (!is_spectator && (argc - 4) % 2 != 0)) {
        printf("Invalid arguments for %s mode\n", is_spectator ? "spectator" : "host");
        return 1;
    }

    int local_port = atoi(argv[2]);
    int remote_port = atoi(argv[3]);

    if (local_port <= 0 || local_port > 65535 || remote_port <= 0 || remote_port > 65535) {
        printf("Invalid port numbers. Must be between 1-65535\n");
        return 1;
    }

    struct SpectatorTarget {
        std::string address;
        int delay;
        uint64_t add_time;
        bool pending;
    };

    std::vector<SpectatorTarget> spectator_targets;
    if (!is_spectator) {
        spectator_targets.push_back({
            "127.0.0.1:" + std::to_string(remote_port),
            0,
            0,
            false
        });

        for (int i = 4; i < argc; i += 2) {
            const int port = atoi(argv[i]);
            const int delay = atoi(argv[i + 1]);
            if (port <= 0 || port > 65535 || delay <= 0) {
                printf("Late spectator ports must be valid and delays must be greater than zero\n");
                return 1;
            }

            spectator_targets.push_back({
                "127.0.0.1:" + std::to_string(port),
                delay,
                0,
                true
            });
        }

        if (spectator_targets.size() > 255) {
            printf("Too many spectator slots\n");
            return 1;
        }
    }

    const int NUM_PLAYERS = 2;

    if (is_spectator) {
        printf("Spectator mode - Local port: %d, Host port: %d\n", local_port, remote_port);
        printf("Playback: Space pause | Up/Down speed | Left/Right 1s | ,/. one frame | Home oldest | End live\n");
    }
    else {
        printf("Host mode - Local port: %d, Spectator slots: %zu\n",
            local_port, spectator_targets.size());
    }

    // window init
    SDL_Init(SDL_INIT_VIDEO);
    SDL_Window* window = SDL_CreateWindow("SDL3 GekkoNet Pong Example", FIELD_SIZE, FIELD_SIZE, 0);
    SDL_Renderer* renderer = SDL_CreateRenderer(window, NULL);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    // timing
    const uint64_t frame_delay_ns = (1000000000 / TARGET_FPS); // ns/frame
    const uint64_t performance_frequency = SDL_GetPerformanceFrequency();
    uint64_t frame_start = 0, frame_time_ns = 0;

    // gekkonet setup
    GekkoSession* session = nullptr;

    gekko_create(&session, is_spectator ? GekkoSessionType::GekkoSpectateSession : GekkoSessionType::GekkoGameSession);

    GekkoConfig config{};

    config.desync_detection = true;
    config.input_size = sizeof(Input);
    config.state_size = sizeof(Gamestate::State);
    config.max_spectators = is_spectator ? 0 : (unsigned char)spectator_targets.size();
    config.max_input_prediction_window = 10;
    config.spectator_delay = 300;
    config.num_players = NUM_PLAYERS;

    gekko_start(session, &config);
    gekko_net_adapter_set(session, gekko_default_adapter(local_port));

    int stats_handle = -1;
    if (!is_spectator) {
        // add local players
        for (int i = 0; i < NUM_PLAYERS; i++) {
            gekko_add_actor(session, GekkoLocalPlayer, nullptr);
            gekko_set_local_delay(session, i, 1);
        }

        const uint64_t now = SDL_GetTicks();
        for (auto& target : spectator_targets) {
            if (target.delay == 0) {
                GekkoNetAddress address = { (void*)target.address.c_str(), (unsigned int)target.address.size() };
                stats_handle = gekko_add_actor(session, GekkoSpectator, &address);
                printf("Added initial spectator at %s\n", target.address.c_str());
            }
            else {
                target.add_time = now + (uint64_t)target.delay * 1000;
                printf("Spectator at %s will be added in %d seconds...\n",
                    target.address.c_str(), target.delay);
            }
        }
    } else {
        // add host as remote player
        std::string host_address = "127.0.0.1:" + std::to_string(remote_port);
        GekkoNetAddress address = { (void*)host_address.c_str(), (unsigned int)host_address.size() };
        stats_handle = gekko_add_actor(session, GekkoRemotePlayer, &address);
        gekko_enable_rewind(session, TARGET_FPS * 120, TARGET_FPS / 2);
    }

    // setup game
    Gamestate gs = {};
    gs.Init(NUM_PLAYERS);

    Timeline timeline = {};
    int speed = NORMAL_SPEED;
    bool paused = false;
    bool live = true;

    bool running = true;
    while (running) {
        frame_start = SDL_GetPerformanceCounter();

        for (auto& target : spectator_targets) {
            if (!target.pending || SDL_GetTicks() < target.add_time) {
                continue;
            }

            target.pending = false;
            GekkoNetAddress address = { (void*)target.address.c_str(), (unsigned int)target.address.size() };
            const int handle = gekko_add_actor(session, GekkoSpectator, &address);
            if (handle >= 0) {
                if (stats_handle < 0) {
                    stats_handle = handle;
                }
                printf("Adding late spectator at %s to the active session...\n", target.address.c_str());
            }
            else {
                printf("Failed to add late spectator at %s\n", target.address.c_str());
            }
        }

        gekko_network_poll(session);

        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) {
                running = false;
            }
            if (event.type == SDL_EVENT_KEY_DOWN && is_spectator) {
                switch (event.key.key) {
                case SDLK_SPACE:
                    paused = !paused;
                    gekko_set_playback_speed(session, paused ? 0.f : SPEEDS[speed]);
                    live = false;
                    break;
                case SDLK_UP:
                case SDLK_DOWN:
                    speed = SDL_clamp(speed + (event.key.key == SDLK_UP ? 1 : -1), 0, NUM_SPEEDS - 1);
                    paused = false;
                    gekko_set_playback_speed(session, SPEEDS[speed]);
                    live = false;
                    break;
                case SDLK_LEFT:
                    gekko_seek(session, timeline.frame - TARGET_FPS);
                    live = false;
                    break;
                case SDLK_RIGHT:
                    gekko_seek(session, timeline.frame + TARGET_FPS);
                    live = false;
                    break;
                case SDLK_COMMA:
                case SDLK_PERIOD:
                    paused = true;
                    gekko_set_playback_speed(session, 0.f);
                    gekko_seek(session, timeline.frame + (event.key.key == SDLK_PERIOD ? 1 : -1));
                    live = false;
                    break;
                case SDLK_HOME:
                    gekko_seek(session, timeline.first);
                    live = false;
                    break;
                case SDLK_END:
                    speed = NORMAL_SPEED;
                    paused = false;
                    live = true;
                    gekko_set_playback_speed(session, SPEEDS[speed]);
                    gekko_seek(session, timeline.last - (int)config.spectator_delay);
                    break;
                }
            }
        }

        if (!is_spectator) {
            auto local_input = gs.PollInput();
            for (int i = 0; i < NUM_PLAYERS; i++) {
                gekko_add_local_input(session, i, &local_input);
            }
        }

        int count = 0;
        GekkoSessionEvent** events = gekko_session_events(session, &count);
        for (int i = 0; i < count; i++) {
            GekkoSessionEvent* event = events[i];
            switch (event->type) {
            case GekkoDesyncDetected: {
                auto desync = event->data.desynced;
                printf(
                    "DESYNC!!! f:%d, rh:%d, lc:%u, rc:%u\n", desync.frame, desync.remote_handle,
                    desync.local_checksum, desync.remote_checksum
                );
                assert(false);
                break;
            }
            case GekkoPlayerConnected: {
                auto connect = event->data.connected;
                printf("Player %i connected\n", connect.handle);
                break;
            }
            case GekkoPlayerDisconnected: {
                auto disconnect = event->data.disconnected;
                printf("Player %i disconnected\n", disconnect.handle);
                break;
            }
            case GekkoPlayerSyncing: {
                auto sync = event->data.syncing;
                printf("Player %i is connecting %d/%d\n", sync.handle, sync.current, sync.max);
                break;
            }

            case GekkoSpectatorPaused:
                printf("Spectator paused, waiting for more inputs...\n");
                break;

            case GekkoSpectatorUnpaused:
                printf("Spectator unpaused, resuming playback.\n");
                break;
            }
        }

        count = 0;
        GekkoGameEvent** updates = gekko_update_session(session, &count);
        for (int i = 0; i < count; i++) {
            GekkoGameEvent* event = updates[i];
            switch (event->type) {
            case GekkoSaveEvent:
                *event->data.save.state_len = sizeof(Gamestate::State);
                *event->data.save.checksum = SDL_crc32(0, &gs.state, sizeof(Gamestate::State));
                memcpy(event->data.save.state, &gs.state, sizeof(Gamestate::State));
                break;

            case GekkoLoadEvent:
                memcpy(&gs.state, event->data.load.state, sizeof(Gamestate::State));
                break;

            case GekkoAdvanceEvent:
                Input inputs[MAX_PLAYERS] = {};
                for (int j = 0; j < NUM_PLAYERS; j++) {
                    inputs[j] = ((Input*)(event->data.adv.inputs))[j];
                }
                if (!event->data.adv.rolling_back) {
                    printf("f%d,", event->data.adv.frame);
                    for (int j = 0; j < NUM_PLAYERS; j++) {
                        printf(" p%d %d%d%d%d", j, inputs[j].left, inputs[j].right, inputs[j].up, inputs[j].down);
                    }
                    printf("\n");
                }
                gs.Update(inputs);
                break;
            }
        }

        if (is_spectator) {
            gekko_playback_position(session, &timeline.frame, &timeline.first, &timeline.last);
        }

        gs.Draw(renderer, is_spectator ? &timeline : nullptr);

        if (stats_handle >= 0) {
            GekkoNetworkStats netstats = {};
            gekko_network_stats(session, stats_handle, &netstats);
            char title[256];
            snprintf(title, sizeof(title),
                "Pong %s%s | P: %ums PA: %.1fms J: %.1fms | S: %.2f R: %.2f KB/s",
                is_spectator ? "Spec" : "Host",
                !is_spectator ? "" : paused ? " (paused)" : live ? " (live)" : " (playback)",
                netstats.last_ping, netstats.avg_ping, netstats.jitter,
                netstats.kb_sent, netstats.kb_received);
            SDL_SetWindowTitle(window, title);
        }

        // a spectator that fell behind its delay runs unpaced until it caught up.
        const bool catching_up = is_spectator && live &&
            gekko_spectator_buffered_frames(session) > (int)config.spectator_delay + 8;
        if (!catching_up) {
            handle_frame_time(
                frame_start,
                frame_time_ns,
                frame_delay_ns,
                performance_frequency,
                gekko_frames_ahead(session)
            );
        }
    }

    gekko_default_adapter_destroy();
    gekko_destroy(&session);

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();

    return 0;
}
