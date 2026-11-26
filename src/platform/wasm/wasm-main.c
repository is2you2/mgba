/* Copyright (c) 2026 Choi Sung soo
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include <emscripten.h>
#include <emscripten/threading.h>
#include <pthread.h>
#include <mgba/core/core.h>
#include <mgba/core/interface.h>
#include <mgba/core/config.h>
#include <mgba/core/log.h>
#include <mgba/core/lockstep.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/sio.h>
#include <mgba/internal/gba/sio/lockstep.h>
#include <mgba-util/vfs.h>
#include <mgba-util/audio-buffer.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include <limits.h>
#include <math.h>

#define MAX_PLAYERS 4

struct Player {
    struct mCore* core;
    uint32_t* videoBuffers[2];
    int currentBuffer;
    unsigned videoWidth;
    unsigned videoHeight;
    struct GBASIOLockstepDriver lockstepDriver;
    struct mLockstepUser lockstepUser;
    atomic_uint_fast16_t inputState;
    bool newFrameAvailable;
    uint32_t* presentedFrame;
    atomic_uint wakeSequence;
    double framePeriod;
    double nextFrame;
    pthread_mutex_t mutex;
    pthread_t thread;
    atomic_bool active;
    struct mCoreCallbacks callbacks;
};

static struct Player players[MAX_PLAYERS];
static struct GBASIOLockstepCoordinator coordinator;

static void wasm_log(struct mLogger* logger, int category, enum mLogLevel level,
                     const char* format, va_list args) {
    UNUSED(logger);
    if (!(level & (mLOG_FATAL | mLOG_ERROR | mLOG_WARN))) return;
    fprintf(stderr, "%s: ", mLogCategoryName(category));
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
}

static struct mLogger logger = { .log = wasm_log };

static void wakePlayer(struct Player* p) {
    atomic_fetch_add(&p->wakeSequence, 1);
    emscripten_futex_wake(&p->wakeSequence, INT_MAX);
}

static void wasm_lockstep_sleep(struct mLockstepUser* user) {
    UNUSED(user);
}

static void wasm_lockstep_wake(struct mLockstepUser* user) {
    struct Player* p = (struct Player*)((char*)user - offsetof(struct Player, lockstepUser));
    wakePlayer(p);
}

static int wasm_lockstep_requested_id(struct mLockstepUser* user) {
    struct Player* p = (struct Player*)((char*)user - offsetof(struct Player, lockstepUser));
    return p - players;
}

static void wasm_video_frame_ended(void* context) {
    struct Player* p = context;
    double now = emscripten_get_now();
    p->nextFrame += p->framePeriod;
    // Let short OS scheduling stalls catch up without slowing the audio clock.
    // Rebase after longer suspensions to keep catch-up work bounded.
    if (p->nextFrame < now - 4 * p->framePeriod) {
        p->nextFrame = now - 2 * p->framePeriod;
    }

    uint32_t* finishedBuffer = p->videoBuffers[p->currentBuffer];
    for (unsigned j = 0; j < p->videoWidth * p->videoHeight; ++j) {
        finishedBuffer[j] |= 0xFF000000;
    }
    p->currentBuffer = 1 - p->currentBuffer;
    p->core->setVideoBuffer(p->core, (mColor*)p->videoBuffers[p->currentBuffer], p->videoWidth);
    p->newFrameAvailable = true;
}

EMSCRIPTEN_KEEPALIVE
void mgba_grant_frame_tick(int playerIndex) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return;
    wakePlayer(&players[playerIndex]);
}

EMSCRIPTEN_KEEPALIVE
void mgba_run_player(int playerIndex) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return;
    struct Player* p = &players[playerIndex];

    while (atomic_load(&p->active)) {
        unsigned sequence = atomic_load(&p->wakeSequence);
        double waitMs = INFINITY;
        pthread_mutex_lock(&p->mutex);
        if (p->core) {
            bool asleep = false;
            if (p->lockstepDriver.coordinator) {
                MutexLock(&coordinator.mutex);
                asleep = p->lockstepDriver.asleep;
                MutexUnlock(&coordinator.mutex);
            }
            if (!asleep) {
                waitMs = p->nextFrame - emscripten_get_now();
                if (waitMs <= 0) {
                    p->core->clearKeys(p->core, 0x3FF);
                    p->core->addKeys(p->core, atomic_load(&p->inputState));
                    p->core->runLoop(p->core);

                    struct mAudioBuffer* audio = p->core->getAudioBuffer(p->core);
                    size_t available = mAudioBufferAvailable(audio);
                    size_t maxQueued = p->core->audioSampleRate(p->core) / 10;
                    if (available > maxQueued) {
                        mAudioBufferRead(audio, NULL, available - maxQueued);
                    }
                }
            }
        }
        pthread_mutex_unlock(&p->mutex);
        if (waitMs > 0) {
            emscripten_futex_wait(&p->wakeSequence, sequence, waitMs);
        }
    }
}

static void lockPlayers(void) {
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        pthread_mutex_lock(&players[i].mutex);
    }
}

static void unlockPlayers(void) {
    for (int i = MAX_PLAYERS - 1; i >= 0; --i) {
        pthread_mutex_unlock(&players[i].mutex);
    }
}

static void* player_thread_entry(void* arg) {
    int playerIndex = (int)(intptr_t)arg;
    mgba_run_player(playerIndex);
    return NULL;
}

// --- Public API ---

EMSCRIPTEN_KEEPALIVE
int mgba_init(void) {
    static bool initialized = false;
    static int workers = 0;
    if (!initialized) {
        GBASIOLockstepCoordinatorInit(&coordinator);
        mLogSetDefaultLogger(&logger);
        for (int i = 0; i < MAX_PLAYERS; i++) {
            pthread_mutex_init(&players[i].mutex, NULL);
            atomic_init(&players[i].wakeSequence, 0);
            atomic_init(&players[i].active, true);
            atomic_init(&players[i].inputState, 0);
        }
        initialized = true;
    }

    for (; workers < MAX_PLAYERS; ++workers) {
        if (pthread_create(&players[workers].thread, NULL, player_thread_entry, (void*)(intptr_t)workers)) {
            return 0;
        }
    }
    return 1;
}

EMSCRIPTEN_KEEPALIVE
int mgba_load_rom(int playerIndex, uint8_t* buffer, size_t size) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return 0;
    struct Player* p = &players[playerIndex];

    struct VFile* vf = VFileMemChunk(buffer, size);
    if (!vf) return 0;

    struct mCore* core = mCoreFindVF(vf);
    if (!core) {
        vf->close(vf);
        return 0;
    }

    mCoreInitConfig(core, NULL);
    mCoreConfigSetDefaultValue(&core->config, "useBios", "no");
    mCoreConfigSetDefaultValue(&core->config, "skipBios", "yes");
    mCoreConfigSetDefaultValue(&core->config, "audioSync", "yes");
    mCoreConfigSetDefaultValue(&core->config, "fpsTarget", "60");
    mCoreConfigSetDefaultIntValue(&core->config, "volume", 256);
    mCoreConfigSetDefaultValue(&core->config, "mute", "no");

    if (!core->init(core)) {
        mCoreConfigDeinit(&core->config);
        free(core);
        vf->close(vf);
        return 0;
    }
    mCoreLoadConfig(core);
    if (!core->loadROM(core, vf)) {
        // GB and multiboot retain the file on failure. Normal GBA ROM load
        // releases ownership if the mapping fails.
        if (core->platform(core) == mPLATFORM_GBA) {
            struct GBA* gba = core->board;
            if (gba->romVf != vf && gba->mbVf != vf) vf->close(vf);
        }
        mCoreConfigDeinit(&core->config);
        core->deinit(core);
        return 0;
    }

    core->reset(core);
    unsigned width, height;
    core->currentVideoSize(core, &width, &height);
    size_t pixels = width * height;
    uint32_t* first = calloc(pixels, sizeof(*first));
    uint32_t* second = calloc(pixels, sizeof(*second));
    uint32_t* presented = calloc(pixels, sizeof(*presented));
    if (!first || !second || !presented) {
        free(first);
        free(second);
        free(presented);
        mCoreConfigDeinit(&core->config);
        core->deinit(core);
        return 0;
    }

    // Attaching and detaching can also inspect the timing of linked peers.
    lockPlayers();
    if (p->core) {
        if (p->lockstepDriver.coordinator) {
            struct GBA* gba = p->core->board;
            GBASIOSetDriver(&gba->sio, NULL);
            GBASIOLockstepCoordinatorDetach(&coordinator, &p->lockstepDriver);
        }
        mCoreConfigDeinit(&p->core->config);
        p->core->deinit(p->core);
    }

    free(p->videoBuffers[0]);
    free(p->videoBuffers[1]);
    free(p->presentedFrame);
    p->core = core;
    p->videoBuffers[0] = first;
    p->videoBuffers[1] = second;
    p->presentedFrame = presented;
    p->videoWidth = width;
    p->videoHeight = height;
    p->currentBuffer = 0;
    p->newFrameAvailable = false;
    p->framePeriod = 1000.0 * core->frameCycles(core) / core->frequency(core);
    p->nextFrame = emscripten_get_now();
    atomic_store(&p->inputState, 0);
    core->setVideoBuffer(core, (mColor*)first, width);

    p->callbacks.context = p;
    p->callbacks.videoFrameEnded = wasm_video_frame_ended;
    core->addCoreCallbacks(core, &p->callbacks);

    if (core->reloadConfigOption) {
        core->reloadConfigOption(core, "hwaccelVideo", NULL);
    }
    core->setAudioBufferSize(core, 32768);

    if (core->platform(core) == mPLATFORM_GBA) {
        p->lockstepUser.sleep = wasm_lockstep_sleep;
        p->lockstepUser.wake = wasm_lockstep_wake;
        p->lockstepUser.requestedId = wasm_lockstep_requested_id;
        GBASIOLockstepDriverCreate(&p->lockstepDriver, &p->lockstepUser);
        GBASIOLockstepCoordinatorAttach(&coordinator, &p->lockstepDriver);
        struct GBA* gba = core->board;
        GBASIOSetDriver(&gba->sio, &p->lockstepDriver.d);
    }

    unlockPlayers();
    wakePlayer(p);
    return 1;
}

EMSCRIPTEN_KEEPALIVE
void mgba_set_button(int playerIndex, int button, int pressed) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS || button < 0 || button >= 10) return;
    struct Player* p = &players[playerIndex];
    if (pressed) atomic_fetch_or(&p->inputState, 1U << button);
    else atomic_fetch_and(&p->inputState, ~(1U << button));
}

EMSCRIPTEN_KEEPALIVE
int mgba_get_audio_samples(int playerIndex, int16_t* outBuffer, size_t maxSamples) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS || !outBuffer) return 0;
    struct Player* p = &players[playerIndex];
    size_t frames = 0;
    pthread_mutex_lock(&p->mutex);
    if (p->core) {
        struct mAudioBuffer* audio = p->core->getAudioBuffer(p->core);
        frames = mAudioBufferRead(audio, outBuffer, maxSamples / 2);
    }
    pthread_mutex_unlock(&p->mutex);
    return frames * 2;
}

EMSCRIPTEN_KEEPALIVE
int mgba_post_frame(int playerIndex) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return 0;
    struct Player* p = &players[playerIndex];
    int updated = 0;
    pthread_mutex_lock(&p->mutex);
    if (p->newFrameAvailable) {
        memcpy(p->presentedFrame, p->videoBuffers[1 - p->currentBuffer],
               p->videoWidth * p->videoHeight * sizeof(*p->presentedFrame));
        p->newFrameAvailable = false;
        updated = 1;
    }
    pthread_mutex_unlock(&p->mutex);
    return updated;
}

EMSCRIPTEN_KEEPALIVE
uint32_t* mgba_get_video_buffer(int playerIndex) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return NULL;
    struct Player* p = &players[playerIndex];
    return p->presentedFrame;
}

EMSCRIPTEN_KEEPALIVE
unsigned mgba_get_audio_sample_rate(int playerIndex) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return 0;
    struct Player* p = &players[playerIndex];
    pthread_mutex_lock(&p->mutex);
    unsigned rate = p->core ? p->core->audioSampleRate(p->core) : 0;
    pthread_mutex_unlock(&p->mutex);
    return rate;
}

EMSCRIPTEN_KEEPALIVE
unsigned mgba_get_width(int playerIndex) { 
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return 0;
    return players[playerIndex].videoWidth; 
}

EMSCRIPTEN_KEEPALIVE
unsigned mgba_get_height(int playerIndex) { 
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return 0;
    return players[playerIndex].videoHeight; 
}

EMSCRIPTEN_KEEPALIVE
void mgba_set_volume(int playerIndex, int volume) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return;
    struct Player* p = &players[playerIndex];
    pthread_mutex_lock(&p->mutex);
    if (p->core) {
        p->core->opts.volume = volume;
        if (p->core->reloadConfigOption) {
            p->core->reloadConfigOption(p->core, "volume", NULL);
        }
    }
    pthread_mutex_unlock(&p->mutex);
}

EMSCRIPTEN_KEEPALIVE
uint8_t* mgba_get_save_data(int playerIndex, size_t* outSize) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return NULL;
    struct Player* p = &players[playerIndex];
    if (!outSize) return NULL;
    void* sram = NULL;
    pthread_mutex_lock(&p->mutex);
    *outSize = p->core ? p->core->savedataClone(p->core, &sram) : 0;
    pthread_mutex_unlock(&p->mutex);
    return (uint8_t*)sram;
}

EMSCRIPTEN_KEEPALIVE
int mgba_load_save_data(int playerIndex, uint8_t* buffer, size_t size) {
    if (playerIndex < 0 || playerIndex >= MAX_PLAYERS) return 0;
    struct Player* p = &players[playerIndex];
    lockPlayers();
    bool success = p->core && p->core->savedataRestore(p->core, buffer, size, true);
    if (success) {
        p->core->reset(p->core);
        mAudioBufferClear(p->core->getAudioBuffer(p->core));
        p->nextFrame = emscripten_get_now();
    }
    unlockPlayers();
    if (success) wakePlayer(p);
    return success ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE
void mgba_free_buffer(void* ptr) {
    if (ptr) free(ptr);
}
