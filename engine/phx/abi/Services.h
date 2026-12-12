/* PHX runtime ABI: the subsystems' services (docs/engine-kernel.md 7). A subsystem publishes one
 * versioned table under its name (PhxServiceApi::registerService); others — another module, the
 * system monitor, phxctl — find it once and call it. Functions are main-thread unless noted. */
#ifndef PHX_ABI_SERVICES_H
#define PHX_ABI_SERVICES_H

#include "phx/abi/Kernel.h"

/* ---- "phx.graphics" */
#define PHX_GRAPHICS_SERVICE "phx.graphics"
#define PHX_GRAPHICS_SERVICE_VERSION PHX_VERSION(1, 0)
typedef struct PhxFrameStats {
    PhxAbiHeader header;
    double frameMs, cpuMs, gpuMs;  /* the last frame */
    uint64_t frame;                /* frames rendered */
    uint32_t drawCalls, instances;
    uint32_t width, height;
    uint64_t vramBytes, textureBytes, geometryBytes;
    uint32_t texturesPending, meshesPending;
} PhxFrameStats;
typedef struct PhxGraphicsServiceApi {
    PhxAbiHeader header;
    PhxResult(PHX_CALL* frameStats)(PhxFrameStats* out); /* any thread (a snapshot) */
} PhxGraphicsServiceApi;

/* ---- "phx.audio" */
#define PHX_AUDIO_SERVICE "phx.audio"
#define PHX_AUDIO_SERVICE_VERSION PHX_VERSION(1, 0)
typedef struct PhxAudioServiceApi {
    PhxAbiHeader header;
    PhxResult(PHX_CALL* status)(char* buffer, uint64_t capacity, uint64_t* length); /* e.g. "sound 12 playing, 8 audible" */
    uint32_t(PHX_CALL* toggleMute)(void); /* the new state: 1 muted */
} PhxAudioServiceApi;

/* ---- "phx.ui" */
#define PHX_UI_SERVICE "phx.ui"
#define PHX_UI_SERVICE_VERSION PHX_VERSION(1, 0)
typedef struct PhxUiServiceApi {
    PhxAbiHeader header;
    void(PHX_CALL* showMessage)(PhxStringView text); /* a notice on screen */
    void(PHX_CALL* setHudVisible)(uint32_t visible);
} PhxUiServiceApi;

/* ---- "phx.physics" (the simulation's trains) */
#define PHX_PHYSICS_SERVICE "phx.physics"
#define PHX_PHYSICS_SERVICE_VERSION PHX_VERSION(1, 0)
typedef struct PhxTrainState {
    PhxAbiHeader header;
    uint32_t id;          /* 0: the player's train */
    uint32_t cars;
    double front;         /* train coordinate of the front (m) */
    double speed;         /* m/s */
    double acceleration;  /* m/s² */
    int32_t power, brake; /* notches */
    char name[48];
} PhxTrainState;
typedef struct PhxPhysicsServiceApi {
    PhxAbiHeader header;
    uint64_t(PHX_CALL* tick)(void);   /* fixed 60 Hz steps so far */
    uint64_t(PHX_CALL* stateHash)(void);
    uint32_t(PHX_CALL* trainCount)(void);
    PhxResult(PHX_CALL* train)(uint32_t index, PhxTrainState* out);
} PhxPhysicsServiceApi;

/* ---- "phx.network" */
#define PHX_NETWORK_SERVICE "phx.network"
#define PHX_NETWORK_SERVICE_VERSION PHX_VERSION(1, 0)
typedef struct PhxNetworkServiceApi {
    PhxAbiHeader header;
    PhxResult(PHX_CALL* status)(char* buffer, uint64_t capacity, uint64_t* length); /* "offline", or the session */
    uint32_t(PHX_CALL* players)(void);
} PhxNetworkServiceApi;

#endif
