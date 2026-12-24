#include <SDL3/SDL.h>
#include <stdio.h>

#include "../GekkoGame/include/game.h"

#define GEKKONET_STATIC

#include <gekkonet.h>

#include <stdlib.h>
#include <cassert>
#include <vector>

static void handle_frame_time(
    const uint64_t& frame_start,
    uint64_t& frame_time_ns,
    const uint64_t& frame_delay_ns,
    const uint64_t& perf_freq) {
    uint64_t frame_end = SDL_GetPerformanceCounter();
    frame_time_ns = ((frame_end - frame_start) * 1000000000) / perf_freq;
    if (frame_delay_ns > frame_time_ns) {
        SDL_DelayNS(frame_delay_ns - frame_time_ns);
    }
}

static const float SPEEDS[] = { -4.f, -2.f, -1.f, -0.5f, 0.5f, 1.f, 2.f, 4.f };
static const int NUM_SPEEDS = sizeof(SPEEDS) / sizeof(SPEEDS[0]);
static const int NORMAL_SPEED = 5;

static GekkoGame::Input poll_player(int player) {
    GekkoGame::Input inp = {};
    const bool* keys = SDL_GetKeyboardState(NULL);
    switch (player) {
    case 0: // left vertical paddle
        inp.up = keys[SDL_SCANCODE_UP];
        inp.down = keys[SDL_SCANCODE_DOWN];
        break;
    case 1: // right vertical paddle
        inp.up = keys[SDL_SCANCODE_W];
        inp.down = keys[SDL_SCANCODE_S];
        break;
    case 2: // top horizontal paddle
        inp.left = keys[SDL_SCANCODE_J];
        inp.right = keys[SDL_SCANCODE_L];
        break;
    case 3: // bottom horizontal paddle
        inp.left = keys[SDL_SCANCODE_KP_4];
        inp.right = keys[SDL_SCANCODE_KP_6];
        break;
    }
    return inp;
}

int main(int argc, char* argv[]) {
    using namespace GekkoGame;

    int num_players = 2;
    if (argc >= 2) {
        num_players = atoi(argv[1]);
        if (num_players < 1 || num_players > MAX_PLAYERS) {
            printf("Invalid num_players: %d. Must be 1-%d\n", num_players, MAX_PLAYERS);
            return 1;
        }
    }
    printf("Local Couch session with %d player(s)\n", num_players);
    printf("Controls: P0 Up/Down | P1 W/S | P2 J/L | P3 Numpad4/Numpad6 | F1/F2 delay | F3/F4 runahead\n");
    printf("Replays: F5 start/stop recording | F6 play/stop the recording\n");
    printf("Playback: Space pause | Up/Down speed | Left/Right 1s | ,/. one frame | Home/End start/end\n");

    SDL_Init(SDL_INIT_VIDEO);
    SDL_Window* window = SDL_CreateWindow("SDL3 GekkoNet Local Session", FIELD_SIZE, FIELD_SIZE, 0);
    SDL_Renderer* renderer = SDL_CreateRenderer(window, NULL);
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    const uint64_t frame_delay_ns = (1000000000 / TARGET_FPS);
    const uint64_t performance_frequency = SDL_GetPerformanceFrequency();
    uint64_t frame_start = 0, frame_time_ns = 0;

    GekkoSession* session = nullptr;

    gekko_create(&session, GekkoGameSession);

    GekkoConfig config{};

    config.input_size = sizeof(Input);
    config.state_size = sizeof(Gamestate::State);
    config.max_spectators = 0;
    // local play is lockstep: no prediction window, no rollback.
    config.max_input_prediction_window = 0;
    config.limited_saving = true;
    config.desync_detection = false;
    config.num_players = num_players;

    gekko_start(session, &config);
    // no net adapter and no remote actors: this is a purely local session.

    unsigned char current_runahead = 4;
    gekko_set_runahead(session, current_runahead);

    unsigned char current_delay = 2;
    for (int i = 0; i < num_players; i++) {
        gekko_add_actor(session, GekkoLocalPlayer, nullptr);
        gekko_set_local_delay(session, i, current_delay);
    }

    Gamestate gs = {};
    gs.Init(num_players);

    GekkoSession* replay = nullptr;
    std::vector<unsigned char> replay_data;
    bool recording = false;
    Gamestate::State live_state = {};
    Timeline timeline = {};
    int speed = NORMAL_SPEED;
    bool paused = false;

    bool running = true;
    while (running) {
        frame_start = SDL_GetPerformanceCounter();

        gekko_network_poll(replay ? replay : session);

        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) {
                running = false;
            }
            if (event.type == SDL_EVENT_KEY_DOWN && replay) {
                switch (event.key.key) {
                case SDLK_SPACE:
                    paused = !paused;
                    gekko_set_playback_speed(replay, paused ? 0.f : SPEEDS[speed]);
                    break;
                case SDLK_UP:
                case SDLK_DOWN:
                    speed = SDL_clamp(speed + (event.key.key == SDLK_UP ? 1 : -1), 0, NUM_SPEEDS - 1);
                    paused = false;
                    gekko_set_playback_speed(replay, SPEEDS[speed]);
                    break;
                case SDLK_LEFT:
                    gekko_seek(replay, timeline.frame - TARGET_FPS);
                    break;
                case SDLK_RIGHT:
                    gekko_seek(replay, timeline.frame + TARGET_FPS);
                    break;
                case SDLK_COMMA:
                case SDLK_PERIOD:
                    paused = true;
                    gekko_set_playback_speed(replay, 0.f);
                    gekko_seek(replay, timeline.frame + (event.key.key == SDLK_PERIOD ? 1 : -1));
                    break;
                case SDLK_HOME:
                    gekko_seek(replay, timeline.first);
                    break;
                case SDLK_END:
                    gekko_seek(replay, timeline.last);
                    break;
                }
            }
            if (event.type == SDL_EVENT_KEY_DOWN) {
                switch (event.key.key) {
                case SDLK_F1:
                    if (current_delay > 0) {
                        current_delay--;
                        for (int i = 0; i < num_players; i++) {
                            gekko_set_local_delay(session, i, current_delay);
                        }
                        printf("delay: %d\n", current_delay);
                    }
                    break;
                case SDLK_F2:
                    if (current_delay < 15) {
                        current_delay++;
                        for (int i = 0; i < num_players; i++) {
                            gekko_set_local_delay(session, i, current_delay);
                        }
                        printf("delay: %d\n", current_delay);
                    }
                    break;
                case SDLK_F3:
                    if (current_runahead > 0) {
                        current_runahead--;
                        gekko_set_runahead(session, current_runahead);
                        printf("runahead: %d\n", current_runahead);
                    }
                    break;
                case SDLK_F4:
                    if (current_runahead < 15) {
                        current_runahead++;
                        gekko_set_runahead(session, current_runahead);
                        printf("runahead: %d\n", current_runahead);
                    }
                    break;
                case SDLK_F5:
                    if (replay) {
                        break;
                    }
                    if (!recording) {
                        recording = gekko_start_recording(session, true, false);
                        if (recording) {
                            // verify every frame on playback and remember who played.
                            gekko_record_checksums(session, 1);
                            gekko_set_replay_user_data(session, &num_players, sizeof(num_players));
                            printf("recording started\n");
                        }
                    }
                    else {
                        unsigned int length = 0;
                        const unsigned char* data = gekko_stop_recording(session, &length);
                        recording = false;
                        if (data && length > 0) {
                            replay_data.assign(data, data + length);
                            printf("recorded %u bytes, press F6 to watch it\n", length);
                        }
                    }
                    break;
                case SDLK_F6:
                    if (replay) {
                        gekko_destroy(&replay);
                        gs.state = live_state;
                        printf("replay stopped\n");
                        break;
                    }
                    if (recording || replay_data.empty()) {
                        break;
                    }
                    gekko_create(&replay, GekkoReplaySession);
                    if (gekko_load_replay(replay, replay_data.data(), (unsigned int)replay_data.size())) {
                        live_state = gs.state;
                        gekko_enable_rewind(replay, 0, TARGET_FPS / 2);
                        gekko_playback_position(replay, &timeline.frame, &timeline.first, &timeline.last);
                        speed = NORMAL_SPEED;
                        paused = false;
                        unsigned int user_len = 0;
                        const unsigned char* user = gekko_replay_user_data(replay, &user_len);
                        int recorded_players = 0;
                        if (user && user_len == sizeof(recorded_players)) {
                            memcpy(&recorded_players, user, sizeof(recorded_players));
                        }
                        printf("playing replay of %d player(s)\n", recorded_players);
                    }
                    else {
                        gekko_destroy(&replay);
                    }
                    break;
                }
            }
        }

        if (!replay) {
            for (int i = 0; i < num_players; i++) {
                Input local_input = poll_player(i);
                gekko_add_local_input(session, i, &local_input);
            }
        }

        int count = 0;
        GekkoGameEvent** updates = gekko_update_session(replay ? replay : session, &count);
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
                int event_players = event->data.adv.input_len / sizeof(Input);
                if (event_players > MAX_PLAYERS) {
                    event_players = MAX_PLAYERS;
                }
                for (int j = 0; j < event_players; j++) {
                    inputs[j] = ((Input*)(event->data.adv.inputs))[j];
                }
                gs.Update(inputs);
                break;
            }
        }

        if (replay) {
            int session_count = 0;
            GekkoSessionEvent** session_events = gekko_session_events(replay, &session_count);
            for (int i = 0; i < session_count; i++) {
                if (session_events[i]->type == GekkoReplayDesync) {
                    printf("replay desynced at frame %d: checksum %u, recorded %u\n",
                        session_events[i]->data.replay_desynced.frame,
                        session_events[i]->data.replay_desynced.checksum,
                        session_events[i]->data.replay_desynced.recorded_checksum);
                }
                if (session_events[i]->type == GekkoReplayFinished) {
                    printf("replay finished, rewind it or press F6 to go back\n");
                }
            }
            gekko_playback_position(replay, &timeline.frame, &timeline.first, &timeline.last);
        }

        gs.Draw(renderer, replay ? &timeline : nullptr);

        char title[128];
        if (replay) {
            snprintf(title, sizeof(title), "replay | frame: %d/%d | speed: %.1fx%s",
                timeline.frame, timeline.last, SPEEDS[speed], paused ? " | paused" : "");
        }
        else {
            snprintf(title, sizeof(title), "local couch session | players: %d | delay: %d | runahead: %d%s",
                num_players, current_delay, current_runahead, recording ? " | recording" : "");
        }
        SDL_SetWindowTitle(window, title);

        handle_frame_time(frame_start, frame_time_ns, frame_delay_ns, performance_frequency);
    }

    gekko_destroy(&replay);
    gekko_destroy(&session);

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();

    return 0;
}
